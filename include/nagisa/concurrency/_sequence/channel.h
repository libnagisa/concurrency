#pragma once

#include "./push_core.h"
#include "./environment.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// 通过 is_backpressure_policy_v 扩展点解析队列实现：既接受核心策略标签，
	// 也能自动接入独立扩展头文件（如 sequence/dynamic_fifo.h）注册的新标签，
	// 或直接使用用户自定义的 Layer 1 队列类型，无需在核心头文件中写任何条件编译。
	template <class Item, class QueuePolicy, bool IsTag = is_backpressure_policy_v<QueuePolicy>>
	struct channel_queue_resolver
	{
		using type = QueuePolicy;
	};

	template <class Item, class QueuePolicy>
	struct channel_queue_resolver<Item, QueuePolicy, true>
	{
		using type = queue_for_t<Item, QueuePolicy>;
	};

	template <class Item, class QueuePolicy>
	using channel_queue_t = typename channel_queue_resolver<Item, QueuePolicy>::type;

	// 异步 push()/pop() 的入队前取消仲裁状态（仅在持有 _cs 时读写）。
	// start() 必须先注册 stop_callback 再加锁入队；若取消回调抢在入队前拿到锁，
	// 节点还不在链表里，不能做 remove()，只能靠本枚举把取消意图接力给 start()：
	//  - idle     ：尚未入队；stop_callback 见此状态改为 cancelled 并退出，由 start() 收尾。
	//  - enqueued ：已挂入 _producers/_poppers；stop_callback 见此状态可直接 O(1) 摘链并发 set_stopped。
	//  - cancelled：入队前已被取消；start() 拿到锁后见此状态直接跳过入队，解锁注销 stop_cb 后发 set_stopped。
	enum class channel_wait_phase : ::std::uint8_t
	{
		idle = 0,
		enqueued,
		cancelled,
	};

	struct channel_cancel_state
	{
		channel_wait_phase _phase{ channel_wait_phase::idle };
	};

	struct channel_no_cancel_state {};

	// 栈上临时延迟构造槽：替代重复的 storage_slot + bool + 局部 cleanup_guard 样板。
	// 用于在锁内先构造待交接的元素/sender，再摘链或抢占消费者，保证构造抛异常时不破坏通道状态。
	template <class T>
	struct scoped_slot
	{
		storage_slot<T> _slot{};
		bool _engaged{ false };

		constexpr scoped_slot() noexcept = default;
		scoped_slot(scoped_slot&&) = delete;
		scoped_slot(scoped_slot const&) = delete;

		constexpr ~scoped_slot() noexcept
		{
			if (_engaged)
				_slot.destroy();
		}

		template <class... Args>
		constexpr auto emplace(Args&&... args)
			noexcept(noexcept(_slot.construct(::std::forward<Args>(args)...))) -> void
		{
			_slot.construct(::std::forward<Args>(args)...);
			_engaged = true;
		}

		[[nodiscard]] constexpr auto move_out() noexcept -> decltype(auto)
		{
			return ::std::move(_slot.get());
		}
	};

	// 侵入式等待节点通过 prev/next 接入 dsal::intrusive_list；pending 在锁内与链表状态严格同步，
	// 使并发 stop_callback 与 close()/pop() 能以 O(1) 无竞争判定“谁赢得了节点所有权”。
	template <class Item>
	struct channel_producer_waiter
	{
		bool pending{ false };
		channel_producer_waiter* prev{ nullptr };
		channel_producer_waiter* next{ nullptr };
		void (*_complete)(channel_producer_waiter*, emit_status) noexcept { nullptr };
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS
		::std::conditional_t<::std::is_void_v<Item>, empty_t, Item*> _item_ptr{};
	};

	// 消费者等待节点：统一用 pop_value_t（optional<Item> 或 bool）承载正常值与 EOF（nullopt / false），
	// 使有值/void 及有无 Errors 四种组合收束为单一模板，且无 Errors 时 _complete_error 零空间占用。
	template <class Item, class ErrorList>
	struct channel_pop_waiter
	{
		using pop_value_t = ::std::conditional_t<::std::is_void_v<Item>, bool, ::std::optional<Item>>;
		using error_variant_t = variant_from_list_t<ErrorList>;
		static constexpr bool has_errors = !::std::is_same_v<ErrorList, type_list<>>;

		bool pending{ false };
		channel_pop_waiter* prev{ nullptr };
		channel_pop_waiter* next{ nullptr };
		void (*_complete)(channel_pop_waiter*, pop_value_t&&) noexcept { nullptr };
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS
		::std::conditional_t<
			has_errors,
			void (*)(channel_pop_waiter*, error_variant_t&&) noexcept,
			empty_t> _complete_error{};
	};

	// push() 与 pop() 共用的完成签名构造器：仅在移动可能抛异常且启用 ExceptionPolicy 时追加异常通道。
	template <class Value, class RcvrEnv, class ErrorList, class ExceptionPolicy, bool MayThrowMove>
	consteval auto make_channel_op_signatures() noexcept
	{
		using base_sigs = ::stdexec::completion_signatures<::stdexec::set_value_t(Value)>;
		using all_errors = ::std::conditional_t<
			MayThrowMove && ExceptionPolicy::enabled,
			concat_unique_list_t<ErrorList, typename ExceptionPolicy::extra_error_list>,
			ErrorList>;
		using with_errors = typename append_unique_sigs_impl<
			base_sigs,
			typename error_sigs_from_list<all_errors>::type>::type;

		using stop_token_t = ::stdexec::stop_token_of_t<RcvrEnv>;
		if constexpr (::stdexec::unstoppable_token<stop_token_t>)
			return with_errors{};
		else
			return append_unique_sigs_t<with_errors, ::stdexec::set_stopped_t()>{};
	}

	// push_op 与 pop_op 共用的可取消等待基类：统一封装 stop_callback 订阅/注销与入队前取消仲裁，
	// 对 unstoppable_token 零空间、零分支开销。
	template <class Derived, class WaiterNode, class Rcvr>
	struct channel_cancelable_op_base : WaiterNode
	{
		using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>;
		static constexpr bool is_unstoppable = ::stdexec::unstoppable_token<stop_token_t>;

		struct stop_cb_fn
		{
			Derived* _op;
			auto operator()() const noexcept -> void
			{
				if (!_op->cancel_wait())
					return;
				_op->reset_stop_cb();
				::stdexec::set_stopped(::std::move(_op->_rcvr));
			}
		};

		using stop_cb_t = ::std::conditional_t<
			is_unstoppable,
			no_stop_callback,
			::stdexec::stop_callback_for_t<stop_token_t, stop_cb_fn>>;
		using stop_slot_t = ::std::conditional_t<is_unstoppable, no_stop_callback, ::std::optional<stop_cb_t>>;
		using cancel_state_t = ::std::conditional_t<is_unstoppable, channel_no_cancel_state, channel_cancel_state>;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS stop_slot_t _stop_cb{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS cancel_state_t _cancel_state{};

		constexpr explicit channel_cancelable_op_base(Rcvr rcvr)
			noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
			: _rcvr{ ::std::move(rcvr) }
		{}

		channel_cancelable_op_base(channel_cancelable_op_base&&) = delete;
		channel_cancelable_op_base(channel_cancelable_op_base const&) = delete;
		auto operator=(channel_cancelable_op_base&&) -> channel_cancelable_op_base& = delete;
		auto operator=(channel_cancelable_op_base const&) -> channel_cancelable_op_base& = delete;

		// 返回 false 表示调用前 token 已经停止（已当场发送 set_stopped）；返回 true 表示已完成订阅。
		[[nodiscard]] auto check_and_arm_stop() noexcept -> bool
		{
			if constexpr (!is_unstoppable)
			{
				auto tok = ::stdexec::get_stop_token(::stdexec::get_env(_rcvr));
				if (tok.stop_requested())
				{
					::stdexec::set_stopped(::std::move(_rcvr));
					return false;
				}
				_stop_cb.emplace(::std::move(tok), stop_cb_fn{ static_cast<Derived*>(this) });
			}
			return true;
		}

		auto reset_stop_cb() noexcept -> void
		{
			if constexpr (!is_unstoppable)
				_stop_cb.reset();
		}

		[[nodiscard]] auto is_cancelled_locked() const noexcept -> bool
		{
			if constexpr (is_unstoppable)
				return false;
			else
				return _cancel_state._phase == channel_wait_phase::cancelled;
		}

		auto enqueue_locked(auto& list) noexcept -> void
		{
			this->pending = true;
			list.push_back(static_cast<WaiterNode*>(this));
			if constexpr (!is_unstoppable)
				_cancel_state._phase = channel_wait_phase::enqueued;
		}

		[[nodiscard]] auto try_cancel_locked(auto& list) noexcept -> bool
		{
			if constexpr (!is_unstoppable)
			{
				if (_cancel_state._phase != channel_wait_phase::enqueued)
				{
					_cancel_state._phase = channel_wait_phase::cancelled;
					return false;
				}
				if (::std::exchange(this->pending, false))
				{
					list.remove(static_cast<WaiterNode*>(this));
					return true;
				}
			}
			return false;
		}

		auto finish_stopped() noexcept -> void
		{
			if constexpr (!is_unstoppable)
			{
				reset_stop_cb();
				::stdexec::set_stopped(::std::move(_rcvr));
				return;
			}
			::std::unreachable();
		}
	};

	// basic_channel 整体分层设计：
	//  1. 缓冲存储层（QueuePolicy）：复用 Layer 1 策略队列决定有界/覆写/0 容量丢弃语义；
	//  2. 背压与点对点交接层（_producers / _poppers）：两条侵入式等待链表，满时挂起异步 push()，
	//     空时挂起异步 pop()，消费者空闲时优先零缓冲直接交接；
	//  3. 序列消费层（as_sequence）：通过轻量 queue_view 复用 Layer 2 push_sequence_engine，
	//     单活跃消费者、迭代 O(1) 栈排空、无锁外重入风险。
	//
	// 锁纪律：call_in_critical_section 是作用域锁，且持锁回调下游 set_* / start(next_op)
	// 会导致重入 try_push/close 自死锁或拉长关中断时间；因此所有跨锁路径均在锁内决策并返回
	// 动作枚举（action_t / outcome_t），离开临界区后再统一执行唤醒与完成调用。
	template <
		class Item,
		class QueuePolicy,
		class CriticalSection,
		class... Errors>
	class basic_channel
	{
	public:
		using value_type = Item;
		using queue_policy_type = QueuePolicy;
		using queue_type = channel_queue_t<Item, QueuePolicy>;
		using critical_section_type = CriticalSection;
		using error_list_t = unique_type_list_t<Errors...>;
		using error_variant_t = variant_from_list_t<error_list_t>;

		static constexpr bool is_void_item = ::std::is_void_v<Item>;
		static constexpr bool has_errors = !::std::is_same_v<error_list_t, type_list<>>;
		static constexpr bool is_nothrow_item_move =
			is_void_item || ::std::is_nothrow_move_constructible_v<Item>;

		using item_sender_t = ::std::conditional_t<
			is_void_item,
			simple_value_item_sender<>,
			simple_value_item_sender<Item>>;
		using pop_value_t = ::std::conditional_t<is_void_item, bool, ::std::optional<Item>>;

	private:
		using producer_waiter_t = channel_producer_waiter<Item>;
		using pop_waiter_t = channel_pop_waiter<Item, error_list_t>;
		using producer_list_t = ::NAGISA_NS::dsal::intrusive_list<producer_waiter_t>;
		using pop_list_t = ::NAGISA_NS::dsal::intrusive_list<pop_waiter_t>;

		struct seq_consumer_base
		{
			virtual auto can_direct_handoff_locked() const noexcept -> bool = 0;
			virtual auto prepare_direct_handoff_locked() noexcept -> void = 0;
			virtual auto direct_handoff_unlocked(item_sender_t&& item) noexcept -> void = 0;
			virtual auto notify_closed_locked(bool has_error, bool fail_fast) noexcept -> bool = 0;
			virtual auto kick_drain_unlocked() noexcept -> void = 0;

		protected:
			~seq_consumer_base() noexcept = default;
		};

		template <class Fn>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		auto with_lock(Fn&& fn)
			noexcept(noexcept(call_in_critical_section(::std::declval<CriticalSection&>(), ::std::forward<Fn>(fn))))
			-> decltype(auto)
		{
			return call_in_critical_section(_cs, ::std::forward<Fn>(fn));
		}

		// 必须在解锁前把整批摘出节点的 pending 全部清零：否则解锁后并发进入的
		// stop_callback 会误以为节点仍在链表中并执行重复 remove()/双重完成。
		template <class List>
		[[nodiscard]] static auto take_all_locked(List& list) noexcept -> List
		{
			auto detached = ::std::exchange(list, {});
			for (auto& node : detached)
				node.pending = false;
			return detached;
		}

		static auto complete_producers_unlocked(producer_list_t& list, emit_status status) noexcept -> void
		{
			while (!list.empty())
			{
				auto* node = list.pop_front();
				node->_complete(node, status);
			}
		}

		static auto complete_poppers_eof_unlocked(pop_list_t& list) noexcept -> void
		{
			while (!list.empty())
			{
				auto* node = list.pop_front();
				node->_complete(node, pop_value_t{});
			}
		}

		static auto complete_poppers_error_unlocked(pop_list_t& list, error_variant_t&& err) noexcept -> void
			requires has_errors
		{
			while (!list.empty())
			{
				auto* node = list.pop_front();
				bool const is_last = list.empty();
				::std::visit(
					[&]<class Alt>(Alt& alt) noexcept {
						if (is_last)
						{
							node->_complete_error(node, error_variant_t{ ::std::move(alt) });
						}
						else if constexpr (::std::copy_constructible<Alt>)
						{
							node->_complete_error(node, error_variant_t{ alt });
						}
						else
						{
							node->_complete_error(node, error_variant_t{ ::std::move(alt) });
							// 仅可移动错误由首个等待者消费，其余等待者按 EOF 完成。
							complete_poppers_eof_unlocked(list);
						}
					},
					err);
			}
		}

		template <class... Args>
		static constexpr auto emplace_pop_value(pop_value_t& out, Args&&... args)
			noexcept(is_void_item || ::std::is_nothrow_constructible_v<Item, Args&&...>) -> void
		{
			if constexpr (is_void_item)
				out = true;
			else
				out.emplace(::std::forward<Args>(args)...);
		}

		template <class... Args>
		static constexpr auto emplace_item_sender(scoped_slot<item_sender_t>& slot, Args&&... args)
			noexcept(is_void_item || ::std::is_nothrow_constructible_v<Item, Args&&...>) -> void
		{
			if constexpr (is_void_item)
				slot.emplace();
			else
				slot.emplace(Item(::std::forward<Args>(args)...));
		}

		// 出队腾出槽位后，按 FIFO 立即将阻塞在 _producers 队首的元素吸收进 _queue，
		// 保持“已缓冲元素 -> 等待中的生产者”的全局 FIFO 顺序，并在解锁后统一唤醒。
		[[nodiscard]] auto refill_queue_from_producers_locked()
			noexcept(is_nothrow_item_move && noexcept(_queue.full())) -> producer_list_t
		{
			producer_list_t woken{};
			while (!_queue.full() && !_producers.empty())
			{
				auto* p = ::std::addressof(_producers.front());
				if constexpr (is_void_item)
					[[maybe_unused]] auto st = _queue.try_push();
				else
					[[maybe_unused]] auto st = _queue.try_push(::std::move(*p->_item_ptr));
				(void)_producers.pop_front();
				p->pending = false;
				woken.push_back(p);
			}
			return woken;
		}

		// try_pop() 与异步 pop_op::start() 共用的锁内取元素逻辑：优先读 _queue，次之直取等待中的 _producers。
		[[nodiscard]] auto try_take_item_locked(pop_value_t& out, producer_list_t& woken)
			noexcept(queue_type::is_noexcept_pop && is_nothrow_item_move) -> bool
		{
			if (!_queue.empty())
			{
				if constexpr (is_void_item)
				{
					_queue.pop();
					out = true;
				}
				else
				{
					out.emplace(_queue.pop());
				}
				woken = refill_queue_from_producers_locked();
				return true;
			}
			if (!_producers.empty())
			{
				auto* p = _producers.pop_front();
				p->pending = false;
				if constexpr (is_void_item)
					out = true;
				else
					out.emplace(::std::move(*p->_item_ptr));
				woken.push_back(p);
				return true;
			}
			return false;
		}

		template <class DestSlot>
		auto copy_or_move_error_locked(DestSlot& dest) noexcept -> void
			requires has_errors
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_error.has_value());
			::std::visit(
				[&]<class Alt>(Alt& alt) noexcept {
					if constexpr (::std::copy_constructible<Alt>)
						dest.emplace(alt);
					else
						dest.emplace(::std::move(alt));
				},
				*_error.storage);
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS CriticalSection _cs{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS queue_type _queue{};
		producer_list_t _producers{};
		pop_list_t _poppers{};
		seq_consumer_base* _seq_consumer{ nullptr };
		bool _closed{ false };
		bool _has_error{ false };
		bool _fail_fast{ false };
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS error_slot<error_list_t> _error{};

	public:
		constexpr basic_channel()
			noexcept(::std::is_nothrow_default_constructible_v<CriticalSection>
				&& ::std::is_nothrow_default_constructible_v<queue_type>)
			requires ::std::default_initializable<CriticalSection> && ::std::default_initializable<queue_type>
		= default;

		constexpr explicit basic_channel(CriticalSection cs)
			noexcept(::std::is_nothrow_move_constructible_v<CriticalSection>
				&& ::std::is_nothrow_default_constructible_v<queue_type>)
			requires ::std::move_constructible<CriticalSection> && ::std::default_initializable<queue_type>
			: _cs{ ::std::move(cs) }
		{}

		template <class QueueArg>
			requires (!::std::same_as<::std::remove_cvref_t<QueueArg>, basic_channel>)
				&& (!::std::same_as<::std::remove_cvref_t<QueueArg>, CriticalSection>)
				&& ::std::default_initializable<CriticalSection>
				&& ::std::constructible_from<queue_type, QueueArg&&>
		constexpr explicit basic_channel(QueueArg&& qarg)
			noexcept(::std::is_nothrow_default_constructible_v<CriticalSection>
				&& ::std::is_nothrow_constructible_v<queue_type, QueueArg&&>)
			: _queue{ ::std::forward<QueueArg>(qarg) }
		{}

		template <class QueueArg>
			requires ::std::move_constructible<CriticalSection>
				&& ::std::constructible_from<queue_type, QueueArg&&>
		constexpr basic_channel(QueueArg&& qarg, CriticalSection cs)
			noexcept(::std::is_nothrow_move_constructible_v<CriticalSection>
				&& ::std::is_nothrow_constructible_v<queue_type, QueueArg&&>)
			: _cs{ ::std::move(cs) }
			, _queue{ ::std::forward<QueueArg>(qarg) }
		{}

		basic_channel(basic_channel&&) = delete;
		basic_channel(basic_channel const&) = delete;
		auto operator=(basic_channel&&) -> basic_channel& = delete;
		auto operator=(basic_channel const&) -> basic_channel& = delete;

		~basic_channel() noexcept
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_producers.empty() && "basic_channel destroyed with pending push() waiters");
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_poppers.empty() && "basic_channel destroyed with pending pop() waiters");
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_seq_consumer == nullptr && "basic_channel destroyed with active as_sequence() consumer");
		}

		// 非阻塞写入（可从 ISR 调用）：先于摘链/置位前就地构造元素，保证构造抛异常时不破坏通道状态。
		template <class... Args>
			requires ((is_void_item && sizeof...(Args) == 0)
				|| (!is_void_item && ::std::constructible_from<Item, Args&&...>))
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto try_push(Args&&... args) -> emit_status
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				// try_push 解锁后需要执行的外部动作（锁内只做决策与状态切换，绝不持锁回调用户代码）：
				//  - done       ：已关闭、已写入缓冲队列或按策略丢弃，解锁后直接返回 status。
				//  - wake_popper：已从 _poppers 摘下队首等待者，解锁后直接将 direct_val 交接给它。
				//  - handoff_seq：已抢占空闲 as_sequence() 消费者的 draining/next_op_active，
				//                 解锁后立即启动首条 next_op 并进入迭代排空循环。
				enum class action_t : ::std::uint8_t
				{
					done = 0,
					wake_popper,
					handoff_seq,
				};

				action_t action{ action_t::done };
				emit_status status{ emit_status::closed };
				pop_waiter_t* popper{ nullptr };
				seq_consumer_base* seq{ nullptr };
				pop_value_t direct_val{};
				scoped_slot<item_sender_t> direct_sender{};

				with_lock([&]() {
					if (_closed)
					{
						status = emit_status::closed;
						return;
					}

					// 1. 直接交接给正在等待的 pop() 消费者
					if (!_poppers.empty())
					{
						emplace_pop_value(direct_val, ::std::forward<Args>(args)...);
						popper = _poppers.pop_front();
						popper->pending = false;
						action = action_t::wake_popper;
						status = emit_status::accepted;
						return;
					}

					// 2. 直接交接给空闲的 as_sequence() 消费者（零缓冲）
					if (_seq_consumer != nullptr && _queue.empty() && _seq_consumer->can_direct_handoff_locked())
					{
						emplace_item_sender(direct_sender, ::std::forward<Args>(args)...);
						_seq_consumer->prepare_direct_handoff_locked();
						seq = _seq_consumer;
						action = action_t::handoff_seq;
						status = emit_status::accepted;
						return;
					}

					// 3. 写入 Layer 1 缓冲队列策略
					status = _queue.try_push(::std::forward<Args>(args)...);
				});

				if (action == action_t::wake_popper)
					popper->_complete(popper, ::std::move(direct_val));
				else if (action == action_t::handoff_seq)
					seq->direct_handoff_unlocked(direct_sender.move_out());

				return status;
			}
		}

		// 显式 ISR 别名，命名对齐 baremetal_run_loop / freertos_isr_run_loop
		template <class... Args>
			requires ((is_void_item && sizeof...(Args) == 0)
				|| (!is_void_item && ::std::constructible_from<Item, Args&&...>))
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto try_push_from_isr(Args&&... args) -> emit_status
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				return try_push(::std::forward<Args>(args)...);
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		[[nodiscard]] auto try_pop() -> pop_value_t
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				pop_value_t result{};
				producer_list_t woken_producers{};
				with_lock([&]() { (void)try_take_item_locked(result, woken_producers); });
				complete_producers_unlocked(woken_producers, emit_status::accepted);
				return result;
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto close() noexcept -> bool
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				bool closed_now{ false };
				producer_list_t prods{};
				pop_list_t pops{};
				seq_consumer_base* kick_seq{ nullptr };

				with_lock([&]() noexcept {
					if (_closed)
						return;
					_closed = true;
					closed_now = true;
					prods = take_all_locked(_producers);
					pops = take_all_locked(_poppers);
					if (_seq_consumer != nullptr)
					{
						if (_seq_consumer->notify_closed_locked(/*has_error=*/false, /*fail_fast=*/false))
							kick_seq = _seq_consumer;
					}
				});

				if (!closed_now)
					return false;

				// 仅操作栈上局部链表完成等待者——调用 kick_seq 后绝不再访问 this！
				complete_producers_unlocked(prods, emit_status::closed);
				complete_poppers_eof_unlocked(pops);
				if (kick_seq != nullptr)
					kick_seq->kick_drain_unlocked();
				return true;
			}
		}

		template <class E>
			requires has_errors && list_contains<::std::remove_cvref_t<E>, error_list_t>::value
		auto close_with_error(E&& err, stream_error::drain_then_error = {})
			noexcept(::std::is_nothrow_constructible_v<error_variant_t, E&&>) -> bool
		{
			return close_with_error_impl(::std::forward<E>(err), /*fail_fast=*/false);
		}

		template <class E>
			requires has_errors && list_contains<::std::remove_cvref_t<E>, error_list_t>::value
		auto close_with_error(E&& err, stream_error::fail_fast)
			noexcept(::std::is_nothrow_constructible_v<error_variant_t, E&&>) -> bool
		{
			return close_with_error_impl(::std::forward<E>(err), /*fail_fast=*/true);
		}

		[[nodiscard]] auto is_closed() noexcept -> bool
		{
			return with_lock([this]() noexcept { return _closed; });
		}

	private:
		template <class E>
		auto close_with_error_impl(E&& err, bool fail_fast)
			noexcept(::std::is_nothrow_constructible_v<error_variant_t, E&&>) -> bool
		{
			bool closed_now{ false };
			producer_list_t prods{};
			pop_list_t pops{};
			seq_consumer_base* kick_seq{ nullptr };
			::std::optional<error_variant_t> local_pop_err{};

			with_lock([&]() noexcept(::std::is_nothrow_constructible_v<error_variant_t, E&&>) {
				if (_closed)
					return;
				_closed = true;
				_has_error = true;
				_fail_fast = fail_fast;
				_error.emplace(::std::forward<E>(err));
				if (fail_fast)
					_queue.clear();
				closed_now = true;
				prods = take_all_locked(_producers);
				pops = take_all_locked(_poppers);
				if (!pops.empty())
				{
					::std::visit(
						[&]<class Alt>(Alt& alt) noexcept {
							if constexpr (::std::copy_constructible<Alt>)
								local_pop_err.emplace(alt);
							else if (_seq_consumer == nullptr)
								local_pop_err.emplace(::std::move(alt));
						},
						*_error.storage);
				}
				if (_seq_consumer != nullptr)
				{
					if (_seq_consumer->notify_closed_locked(/*has_error=*/true, fail_fast))
						kick_seq = _seq_consumer;
				}
			});

			if (!closed_now)
				return false;

			complete_producers_unlocked(prods, emit_status::closed);
			if (!pops.empty())
			{
				if (local_pop_err.has_value())
					complete_poppers_error_unlocked(pops, ::std::move(*local_pop_err));
				else
					complete_poppers_eof_unlocked(pops);
			}
			if (kick_seq != nullptr)
				kick_seq->kick_drain_unlocked();
			return true;
		}

	public:
		template <class ExceptionPolicy = no_exception_policy>
		struct push_sender
		{
			using sender_concept = ::stdexec::sender_t;
			static constexpr bool may_throw_move = !is_nothrow_item_move;
			using exc_error_list_t = ::std::conditional_t<
				may_throw_move && ExceptionPolicy::enabled,
				typename ExceptionPolicy::extra_error_list,
				type_list<>>;

			basic_channel* _channel;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS
			::std::conditional_t<is_void_item, empty_t, Item> _item{};

			template <class Self, class RcvrEnv>
			[[nodiscard]] static consteval auto get_completion_signatures() noexcept
			{
				return make_channel_op_signatures<emit_status, RcvrEnv, type_list<>, ExceptionPolicy, may_throw_move>();
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

			template <class Rcvr>
			struct op_state final : channel_cancelable_op_base<op_state<Rcvr>, producer_waiter_t, Rcvr>
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				using base_t = channel_cancelable_op_base<op_state<Rcvr>, producer_waiter_t, Rcvr>;

				basic_channel* _channel;
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS
				::std::conditional_t<is_void_item, empty_t, Item> _item{};

				template <class... ItemArgs>
				constexpr op_state(basic_channel* ch, Rcvr rcvr, ItemArgs&&... item_args)
					noexcept(::std::is_nothrow_move_constructible_v<Rcvr>
						&& (is_void_item || ::std::is_nothrow_constructible_v<Item, ItemArgs&&...>))
					: base_t{ ::std::move(rcvr) }
					, _channel{ ch }
					, _item{ ::std::forward<ItemArgs>(item_args)... }
				{
					if constexpr (!is_void_item)
						this->_item_ptr = ::std::addressof(_item);
					this->_complete = [](producer_waiter_t* base, emit_status st) noexcept {
						auto* self = static_cast<op_state*>(base);
						self->reset_stop_cb();
						::stdexec::set_value(::std::move(self->_rcvr), emit_status{ st });
					};
				}

				[[nodiscard]] auto cancel_wait() noexcept -> bool
				{
					return _channel->with_lock([this]() noexcept { return this->try_cancel_locked(_channel->_producers); });
				}

				auto start() & noexcept -> void
				{
					if (!this->check_and_arm_stop())
						return;

					// push_op::start() 在临界区内完成一次原子仲裁后返回的结果枚举，
					// 解锁后再按结果执行外部唤醒与完成信号发送（防止持锁回调导致死锁）：
					//  - queued    ：通道满且无空闲消费者，本节点已入队等待；解锁后立即返回且不再碰 this。
					//  - cancelled ：入队前已被 stop_callback 取消；解锁后注销 stop_cb 并发 set_stopped()。
					//  - done      ：已关闭（closed）或已写入缓冲（accepted/overwritten）；发 set_value(status)。
					//  - direct_pop：已摘下等待中的 pop()；先在锁外把元素交给 popper，再发 set_value(accepted)。
					//  - direct_seq：已抢占空闲 as_sequence()；先在锁外启动其排空循环，再发 set_value(accepted)。
					//  - error     ：移动元素时抛异常（仅启用 ExceptionPolicy 且元素可抛移动时可达）；发 set_error。
					enum class outcome_t : ::std::uint8_t
					{
						queued = 0,
						cancelled,
						done,
						direct_pop,
						direct_seq,
						error,
					};

					outcome_t outcome{ outcome_t::queued };
					emit_status status{ emit_status::accepted };
					pop_waiter_t* popper{ nullptr };
					seq_consumer_base* seq{ nullptr };
					scoped_slot<item_sender_t> direct_sender{};
					error_slot<exc_error_list_t> exc{};

					auto body = [&]() {
						if (this->is_cancelled_locked())
						{
							outcome = outcome_t::cancelled;
							return;
						}
						if (_channel->_closed)
						{
							status = emit_status::closed;
							outcome = outcome_t::done;
							return;
						}
						if (!_channel->_poppers.empty())
						{
							popper = _channel->_poppers.pop_front();
							popper->pending = false;
							outcome = outcome_t::direct_pop;
							return;
						}
						if (_channel->_seq_consumer != nullptr
							&& _channel->_queue.empty()
							&& _channel->_seq_consumer->can_direct_handoff_locked())
						{
							if constexpr (is_void_item)
								direct_sender.emplace();
							else
								direct_sender.emplace(::std::move(_item));
							_channel->_seq_consumer->prepare_direct_handoff_locked();
							seq = _channel->_seq_consumer;
							outcome = outcome_t::direct_seq;
							return;
						}
						if constexpr (is_void_item)
							status = _channel->_queue.try_push();
						else
							status = _channel->_queue.try_push(::std::move(_item));

						if (status != emit_status::dropped)
						{
							outcome = outcome_t::done;
							return;
						}

						// 队列满（或 0 容量 drop_when_busy）-> 作为侵入式生产者等待节点入队
						this->enqueue_locked(_channel->_producers);
						outcome = outcome_t::queued;
					};

					if constexpr (!may_throw_move || !ExceptionPolicy::enabled)
					{
						_channel->with_lock(body);
					}
					else
					{
						ExceptionPolicy::guard_void(
							[&] { _channel->with_lock(body); },
							[&](auto&& err) noexcept {
								exc.emplace(::std::forward<decltype(err)>(err));
								outcome = outcome_t::error;
							});
					}

					switch (outcome)
					{
					case outcome_t::queued:
						return; // 入队后绝不再访问 this！

					case outcome_t::cancelled:
						this->finish_stopped();
						return;

					case outcome_t::done:
						this->reset_stop_cb();
						::stdexec::set_value(::std::move(this->_rcvr), emit_status{ status });
						return;

					case outcome_t::direct_pop:
					{
						this->reset_stop_cb();
						pop_value_t val{};
						if constexpr (is_void_item)
							val = true;
						else
							val.emplace(::std::move(_item));
						popper->_complete(popper, ::std::move(val));
						::stdexec::set_value(::std::move(this->_rcvr), emit_status::accepted);
						return;
					}

					case outcome_t::direct_seq:
						this->reset_stop_cb();
						seq->direct_handoff_unlocked(direct_sender.move_out());
						::stdexec::set_value(::std::move(this->_rcvr), emit_status::accepted);
						return;

					case outcome_t::error:
						if constexpr (may_throw_move && ExceptionPolicy::enabled)
						{
							this->reset_stop_cb();
							exc.emit(::std::move(this->_rcvr));
							return;
						}
						::std::unreachable();
					}
				}
			};

			template <class Self, ::stdexec::receiver Rcvr>
				requires (is_void_item || ::std::constructible_from<Item, decltype(::std::forward_like<Self>(::std::declval<push_sender&>()._item))>)
			[[nodiscard]] constexpr auto connect(this Self&& self, Rcvr rcvr)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr>
					&& (is_void_item || ::std::is_nothrow_constructible_v<Item, decltype(::std::forward_like<Self>(self._item))>))
				-> op_state<Rcvr>
			{
				if constexpr (is_void_item)
					return op_state<Rcvr>{ self._channel, ::std::move(rcvr) };
				else
					return op_state<Rcvr>{ self._channel, ::std::move(rcvr), ::std::forward_like<Self>(self._item) };
			}
		};

		template <class ExceptionPolicy = no_exception_policy, class... Args>
			requires is_exception_policy_v<ExceptionPolicy>
				&& ((is_void_item && sizeof...(Args) == 0)
					|| (!is_void_item && ::std::constructible_from<Item, Args&&...>))
		[[nodiscard]] constexpr auto push(Args&&... args)
			noexcept(is_void_item || ::std::is_nothrow_constructible_v<Item, Args&&...>)
			-> push_sender<ExceptionPolicy>
		{
			if constexpr (is_void_item)
				return push_sender<ExceptionPolicy>{ this, {} };
			else
				return push_sender<ExceptionPolicy>{ this, Item(::std::forward<Args>(args)...) };
		}

		template <class ExceptionPolicy = no_exception_policy>
		struct pop_sender
		{
			using sender_concept = ::stdexec::sender_t;
			static constexpr bool may_throw_move = !is_nothrow_item_move;
			using exc_error_list_t = ::std::conditional_t<
				may_throw_move && ExceptionPolicy::enabled,
				typename ExceptionPolicy::extra_error_list,
				type_list<>>;

			basic_channel* _channel;

			template <class Self, class RcvrEnv>
			[[nodiscard]] static consteval auto get_completion_signatures() noexcept
			{
				return make_channel_op_signatures<pop_value_t, RcvrEnv, error_list_t, ExceptionPolicy, may_throw_move>();
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

			template <class Rcvr>
			struct op_state final : channel_cancelable_op_base<op_state<Rcvr>, pop_waiter_t, Rcvr>
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				using base_t = channel_cancelable_op_base<op_state<Rcvr>, pop_waiter_t, Rcvr>;

				basic_channel* _channel;

				constexpr op_state(basic_channel* ch, Rcvr rcvr)
					noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
					: base_t{ ::std::move(rcvr) }
					, _channel{ ch }
				{
					this->_complete = [](pop_waiter_t* base, pop_value_t&& val) noexcept {
						auto* self = static_cast<op_state*>(base);
						self->reset_stop_cb();
						::stdexec::set_value(::std::move(self->_rcvr), ::std::move(val));
					};
					if constexpr (has_errors)
					{
						this->_complete_error = [](pop_waiter_t* base, error_variant_t&& err) noexcept {
							auto* self = static_cast<op_state*>(base);
							self->reset_stop_cb();
							::std::visit(
								[self](auto&& e) noexcept {
									::stdexec::set_error(::std::move(self->_rcvr), ::std::move(e));
								},
								::std::move(err));
						};
					}
				}

				[[nodiscard]] auto cancel_wait() noexcept -> bool
				{
					return _channel->with_lock([this]() noexcept { return this->try_cancel_locked(_channel->_poppers); });
				}

				auto start() & noexcept -> void
				{
					if (!this->check_and_arm_stop())
						return;

					// pop_op::start() 在临界区内完成一次原子仲裁后返回的结果枚举，
					// 解锁后再按结果执行外部唤醒与完成信号发送：
					//  - queued   ：通道空且尚未关闭，本节点已挂入 _poppers；解锁后直接返回且不再碰 this。
					//  - cancelled：入队前已被 stop_callback 取消；解锁后注销 stop_cb 并发 set_stopped()。
					//  - got_value：成功弹出元素（并可能吸收了等待中的生产者）；先唤醒生产者再发 set_value(value)。
					//  - got_eof  ：通道已关闭且无错误、无剩余元素；发 set_value(nullopt / false)。
					//  - got_error：通道以 close_with_error 关闭且缓冲已排空；发 set_error(err)。
					//  - got_exc  ：弹出元素移动抛异常（仅启用 ExceptionPolicy 且元素可抛移动时可达）；发 set_error。
					enum class outcome_t : ::std::uint8_t
					{
						queued = 0,
						cancelled,
						got_value,
						got_eof,
						got_error,
						got_exc,
					};

					outcome_t outcome{ outcome_t::queued };
					pop_value_t value{};
					producer_list_t woken_producers{};
					error_slot<error_list_t> local_err{};
					error_slot<exc_error_list_t> exc{};

					auto body = [&]() {
						if (this->is_cancelled_locked())
						{
							outcome = outcome_t::cancelled;
							return;
						}
						if (_channel->try_take_item_locked(value, woken_producers))
						{
							outcome = outcome_t::got_value;
							return;
						}
						if (_channel->_closed)
						{
							if constexpr (has_errors)
							{
								if (_channel->_has_error)
								{
									_channel->copy_or_move_error_locked(local_err);
									outcome = outcome_t::got_error;
									return;
								}
							}
							outcome = outcome_t::got_eof;
							return;
						}
						this->enqueue_locked(_channel->_poppers);
						outcome = outcome_t::queued;
					};

					if constexpr (!may_throw_move || !ExceptionPolicy::enabled)
					{
						_channel->with_lock(body);
					}
					else
					{
						ExceptionPolicy::guard_void(
							[&] { _channel->with_lock(body); },
							[&](auto&& err) noexcept {
								exc.emplace(::std::forward<decltype(err)>(err));
								outcome = outcome_t::got_exc;
							});
					}

					switch (outcome)
					{
					case outcome_t::queued:
						return;

					case outcome_t::cancelled:
						this->finish_stopped();
						return;

					case outcome_t::got_value:
						this->reset_stop_cb();
						complete_producers_unlocked(woken_producers, emit_status::accepted);
						::stdexec::set_value(::std::move(this->_rcvr), ::std::move(value));
						return;

					case outcome_t::got_eof:
						this->reset_stop_cb();
						::stdexec::set_value(::std::move(this->_rcvr), pop_value_t{});
						return;

					case outcome_t::got_error:
						if constexpr (has_errors)
						{
							this->reset_stop_cb();
							local_err.emit(::std::move(this->_rcvr));
							return;
						}
						::std::unreachable();

					case outcome_t::got_exc:
						if constexpr (may_throw_move && ExceptionPolicy::enabled)
						{
							this->reset_stop_cb();
							exc.emit(::std::move(this->_rcvr));
							return;
						}
						::std::unreachable();
					}
				}
			};

			template <::stdexec::receiver Rcvr>
			[[nodiscard]] constexpr auto connect(Rcvr rcvr) const
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
				-> op_state<Rcvr>
			{
				return op_state<Rcvr>{ _channel, ::std::move(rcvr) };
			}
		};

		template <class ExceptionPolicy = no_exception_policy>
			requires is_exception_policy_v<ExceptionPolicy>
		[[nodiscard]] constexpr auto pop(ExceptionPolicy = {}) noexcept -> pop_sender<ExceptionPolicy>
		{
			return pop_sender<ExceptionPolicy>{ this };
		}

		template <class ExceptionPolicy>
		struct sequence_sender
		{
			using sender_concept = ::exec::sequence_sender_tag;
			using full_error_list_t = _sequence::full_error_list_t<ExceptionPolicy, error_list_t>;

			basic_channel* _channel;
			bool _close_on_unsubscribe{ false };

			template <class Self, class... Env>
			[[nodiscard]] static consteval auto get_item_types() noexcept
				-> ::exec::item_types<item_sender_t>
			{
				return {};
			}

			template <class Self, class RcvrEnv>
			[[nodiscard]] static consteval auto get_completion_signatures() noexcept
			{
				return make_sequence_completion_signatures<RcvrEnv, ExceptionPolicy, error_list_t>();
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

			template <class Rcvr>
			struct op_state final
				: seq_consumer_base
				, push_sequence_engine<
					op_state<Rcvr>,
					Rcvr,
					item_sender_t,
					Item,
					full_error_list_t,
					ExceptionPolicy,
					/*IsDrainThenError=*/true>
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				using engine_t = push_sequence_engine<
					op_state<Rcvr>,
					Rcvr,
					item_sender_t,
					Item,
					full_error_list_t,
					ExceptionPolicy,
					/*IsDrainThenError=*/true>;

				friend engine_t;

				// 为什么不直接把 _channel->_queue 交给 push_sequence_engine：
				//  1. 对 0 容量的 drop_when_busy，_queue 恒空但 _producers 里可能有汇合等待的 push()，
				//     通过 queue_view 把 _producers 也纳入 empty()/pop()，无需在引擎里特判通道逻辑；
				//  2. close_on_unsubscribe == false 时退订不能清空通道内剩余元素（留给后续消费者），
				//     因此由 queue_view::clear() 按标志位决定是否清空 _queue。
				struct queue_view
				{
					static constexpr bool is_noexcept_pop =
						queue_type::is_noexcept_pop && is_nothrow_item_move;

					op_state* _op;

					[[nodiscard]] auto empty() const noexcept -> bool
					{
						return _op->_channel->_queue.empty() && _op->_channel->_producers.empty();
					}

					auto pop() noexcept(is_noexcept_pop) -> Item
					{
						auto* ch = _op->_channel;
						if (!ch->_queue.empty())
							return ch->_queue.pop();
						NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!ch->_producers.empty());
						auto* p = ch->_producers.pop_front();
						p->pending = false;
						_op->_direct_popped_producer = p;
						if constexpr (!is_void_item)
							return ::std::move(*p->_item_ptr);
					}

					auto clear() noexcept -> void
					{
						if (_op->_close_on_unsubscribe)
							_op->_channel->_queue.clear();
					}
				};

				struct pop_wakeup_t { producer_list_t producers{}; };
				struct close_wakeup_t
				{
					producer_list_t producers{};
					pop_list_t poppers{};
				};

				basic_channel* _channel;
				bool _close_on_unsubscribe;
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
				push_drain_state<full_error_list_t> _drain_state{};
				producer_waiter_t* _direct_popped_producer{ nullptr };
				queue_view _queue_view{ this };

				constexpr op_state(basic_channel* ch, bool close_on_unsub, Rcvr rcvr)
					noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
					: _channel{ ch }
					, _close_on_unsubscribe{ close_on_unsub }
					, _rcvr{ ::std::move(rcvr) }
				{}

				op_state(op_state&&) = delete;
				op_state(op_state const&) = delete;
				auto operator=(op_state&&) -> op_state& = delete;
				auto operator=(op_state const&) -> op_state& = delete;

				template <class Fn>
				NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
				auto with_lock(Fn&& fn)
					noexcept(noexcept(_channel->with_lock(::std::forward<Fn>(fn)))) -> decltype(auto)
				{
					return _channel->with_lock(::std::forward<Fn>(fn));
				}

				[[nodiscard]] constexpr auto queue() noexcept -> queue_view& { return _queue_view; }
				[[nodiscard]] constexpr auto drain_state() noexcept -> push_drain_state<full_error_list_t>& { return _drain_state; }
				[[nodiscard]] constexpr auto rcvr() noexcept -> Rcvr& { return _rcvr; }
				[[nodiscard]] constexpr auto rcvr() const noexcept -> Rcvr const& { return _rcvr; }

				[[nodiscard]] auto on_item_popped_locked() noexcept -> pop_wakeup_t
				{
					if (_direct_popped_producer != nullptr)
					{
						pop_wakeup_t wake{};
						wake.producers.push_back(::std::exchange(_direct_popped_producer, nullptr));
						return wake;
					}
					return { _channel->refill_queue_from_producers_locked() };
				}

				auto on_item_popped_unlocked(pop_wakeup_t& wake) noexcept -> void
				{
					if (!wake.producers.empty())
						complete_producers_unlocked(wake.producers, emit_status::accepted);
				}

				[[nodiscard]] auto on_closed_locked() noexcept -> close_wakeup_t
				{
					close_wakeup_t cw{};
					if (_close_on_unsubscribe && !_channel->_closed)
					{
						_channel->_closed = true;
						cw.producers = take_all_locked(_channel->_producers);
						cw.poppers = take_all_locked(_channel->_poppers);
					}
					return cw;
				}

				auto on_closed_unlocked(close_wakeup_t& cw) noexcept -> void
				{
					if (!cw.producers.empty())
						complete_producers_unlocked(cw.producers, emit_status::closed);
					if (!cw.poppers.empty())
						complete_poppers_eof_unlocked(cw.poppers);
				}

				[[nodiscard]] auto on_terminating_locked(bool, bool) noexcept -> drain_hook_action
				{
					if (_channel->_seq_consumer == this)
						_channel->_seq_consumer = nullptr;
					return drain_hook_action::ready_to_finalize;
				}

				[[nodiscard]] auto can_direct_handoff_locked() const noexcept -> bool final
				{
					return _drain_state.term == term_kind::none
						&& !_drain_state.next_op_active
						&& !_drain_state.draining;
				}

				auto prepare_direct_handoff_locked() noexcept -> void final
				{
					_drain_state.next_op_active = true;
					_drain_state.draining = true;
				}

				auto direct_handoff_unlocked(item_sender_t&& item) noexcept -> void final
				{
					this->drain_with_first_item(::std::move(item), /*from_callback=*/true, /*from_stop_cb=*/false);
				}

				[[nodiscard]] auto notify_closed_locked(bool has_error, bool /*fail_fast*/) noexcept -> bool final
				{
					if (_drain_state.term != term_kind::none)
						return false;

					if constexpr (has_errors)
					{
						if (has_error)
						{
							_channel->copy_or_move_error_locked(_drain_state.error);
							_drain_state.term = term_kind::error;
						}
						else
						{
							_drain_state.term = term_kind::eof;
						}
					}
					else
					{
						static_cast<void>(has_error);
						_drain_state.term = term_kind::eof;
					}

					if (_drain_state.draining || _drain_state.next_op_active)
						return false;
					_drain_state.draining = true;
					return true;
				}

				auto kick_drain_unlocked() noexcept -> void final
				{
					this->drain(/*from_callback=*/true, /*from_stop_cb=*/false);
				}

				auto start() & noexcept -> void
				{
					if constexpr (!engine_t::is_unstoppable)
					{
						if (this->check_stop_requested())
						{
							close_wakeup_t cw{};
							if (_close_on_unsubscribe)
							{
								cw = with_lock([this]() noexcept { return on_closed_locked(); });
								on_closed_unlocked(cw);
							}
							::stdexec::set_stopped(::std::move(_rcvr));
							return;
						}
					}

					// 在注册 stop_cb 期间先持有 draining == true，确保同步或并发触发的
					// stop_callback 只记录 token_stop，不会与启动流程产生竞态。
					_drain_state.draining = true;
					this->emplace_stop_cb();

					close_wakeup_t cw{};
					with_lock([&]() noexcept {
						if (_drain_state.term != term_kind::none)
						{
							cw = on_closed_locked();
							return;
						}
						NAGISA_CONCURRENCY_SEQUENCE_ASSERT(
							_channel->_seq_consumer == nullptr
							&& "basic_channel::as_sequence() supports at most one active sequence consumer");
						_channel->_seq_consumer = this;

						if (_channel->_closed)
						{
							if constexpr (has_errors)
							{
								if (_channel->_has_error)
								{
									_channel->copy_or_move_error_locked(_drain_state.error);
									_drain_state.term = term_kind::error;
									return;
								}
							}
							_drain_state.term = term_kind::eof;
						}
					});

					on_closed_unlocked(cw);
					this->drain(/*from_callback=*/false, /*from_stop_cb=*/false);
				}
			};

			template <::stdexec::receiver Rcvr>
			[[nodiscard]] constexpr auto subscribe(Rcvr rcvr) const
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
				-> op_state<Rcvr>
			{
				return op_state<Rcvr>{ _channel, _close_on_unsubscribe, ::std::move(rcvr) };
			}
		};

		[[nodiscard]] constexpr auto as_sequence(bool close_on_unsubscribe = false) noexcept
			-> sequence_sender<no_exception_policy>
		{
			return { this, close_on_unsubscribe };
		}

		template <class ExceptionPolicy>
			requires is_exception_policy_v<ExceptionPolicy>
		[[nodiscard]] constexpr auto as_sequence(ExceptionPolicy, bool close_on_unsubscribe = false) noexcept
			-> sequence_sender<ExceptionPolicy>
		{
			return { this, close_on_unsubscribe };
		}
	};

	template <
		class Item,
		::std::size_t Capacity,
		class CriticalSection,
		overflow Overflow = overflow::drop_newest,
		class... Errors>
	using bounded_channel = basic_channel<
		Item,
		backpressure::bounded_fifo<Capacity, Overflow>,
		CriticalSection,
		Errors...>;

	template <
		class Item,
		class CriticalSection,
		class... Errors>
	using latest_channel = basic_channel<
		Item,
		backpressure::latest,
		CriticalSection,
		Errors...>;

	template <
		class Item,
		class CriticalSection,
		class... Errors>
	using drop_channel = basic_channel<
		Item,
		backpressure::drop_when_busy,
		CriticalSection,
		Errors...>;
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

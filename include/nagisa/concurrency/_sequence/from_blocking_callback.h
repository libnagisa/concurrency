#pragma once

// 整体设计思路与权责划分（from_blocking_callback — 零拷贝作用域借用 / 阻塞会合）：
//   1. 解决的核心问题：外部回调在自身栈上提供借用视图（std::span / T const&），同时下游流水线可能是
//      异步的（如 continues_on 切到工作线程）。若拷贝进队列则破坏零拷贝，若不等下游结束就返回回调
//      则产生悬垂视图 UAF。因此令生产者线程阻塞在自身栈上的 wait_node，直到下游 ~next_op() 完成。
//   2. 零堆分配并发排队：多生产者并发调用 emit_and_wait() 时，后续生产者将栈上 wait_node 挂入
//      ::NAGISA_NS::dsal::intrusive_list<wait_node> 按 FIFO 排队；前一生产者对应的 next_op 完成后，
//      drain() 直接弹出队首节点并借用其栈上参数启动下一个 next_op。
//   3. 同步快路径零等待开销：direct 路径下不预先调用 prepare_wait_locked()，仅当 start(next_op) 返回后
//      在 drain() 内发现 next_op 仍在异步执行（_active_producer == self_node）时才标记 is_waiting = true
//      并进入 wait()；若同步完成则完全跳过条件变量/RTOS 通知，且退出 drain() 后绝不再触碰 op_state。
//   4. 防死锁与防 UAF 的严格五步关闭顺序：
//      (1) 立即唤醒所有排队中（非活跃）生产者返回 closed；
//      (2) 保持活跃生产者阻塞直至 ~next_op() 执行完毕（保护其栈上借用视图不被提前销毁）；
//      (3) 唤醒活跃生产者；
//      (4) 仅当所有阻塞生产者均已唤醒后，才交由 unregister_controller 执行注销围栏（防止围栏等待回调
//          退出而回调仍在等待 op_state 的死锁）；
//      (5) 交由 finalize_sequence_terminal 无条件重置 stop_slot 后再发射终态完成信号。

#include "./environment.h"
#include "./unregister.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	template <class Registrar, class PolicySet, class... ItemTs>
	class blocking_callback_sender
	{
	public:
		using sender_concept = ::exec::sequence_sender_tag;
		using unregister_t = typename PolicySet::unregister_t;
		using error_list_t = typename PolicySet::error_list_t;
		using wait_tag_t = typename PolicySet::wait_tag_t;
		using exception_policy_t = typename PolicySet::exception_policy_t;
		using wait_policy_t = typename wait_tag_t::type;
		static constexpr bool is_drain_then_error = PolicySet::is_drain_then_error;
		using full_error_list_type = _sequence::full_error_list_t<exception_policy_t, error_list_t>;
		using item_sender_t = borrowed_item_sender<ItemTs...>;

		template <class Op>
		struct emitter_handle;

		template <class Rcvr>
		class op_state;

		template <class Self, class... Env>
		[[nodiscard]] static consteval auto get_item_types() noexcept -> ::exec::item_types<item_sender_t>
		{
			return {};
		}

		template <class Self, class RcvrEnv>
		[[nodiscard]] static consteval auto get_completion_signatures() noexcept
		{
			return make_sequence_completion_signatures<RcvrEnv, exception_policy_t, error_list_t>();
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

		template <class Self, ::exec::sequence_receiver_of<::exec::item_types<item_sender_t>> Rcvr>
			requires (::std::is_rvalue_reference_v<Self&&>
				|| (::std::copy_constructible<Registrar> && ::std::copy_constructible<PolicySet>))
		[[nodiscard]] constexpr auto subscribe(this Self&& self, Rcvr rcvr)
			noexcept(::std::is_nothrow_constructible_v<
				op_state<Rcvr>,
				copy_cvref_t<Self&&, Registrar>,
				copy_cvref_t<Self&&, PolicySet>,
				Rcvr&&>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{
				::std::forward<Self>(self)._registrar,
				::std::forward<Self>(self)._policies,
				::std::move(rcvr)
			};
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Registrar _registrar;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS PolicySet _policies;
	};

	// 仅持有由 unregister_storage_traits 决定的轻量句柄（围栏模式为 OpState*，shared_unfenced 为控制块 shared_ptr）。
	template <class Registrar, class PolicySet, class... ItemTs>
	template <class Op>
	struct blocking_callback_sender<Registrar, PolicySet, ItemTs...>::emitter_handle
	{
		using traits_t = unregister_storage_traits<unregister_t, wait_tag_t, Op>;
		using handle_t = typename traits_t::handle_type;

		handle_t _target{};

		template <class... Args>
			requires (sizeof...(Args) == sizeof...(ItemTs))
				&& ::std::constructible_from<::std::tuple<ItemTs...>, Args&&...>
		auto emit_and_wait(Args&&... args) const noexcept -> emit_status
		{
			return Op::emit_and_wait_from_handle(_target, ::std::forward<Args>(args)...);
		}

		auto set_done() const noexcept -> void
		{
			Op::set_done_from_handle(_target);
		}

		template <class E>
			requires list_contains<::std::remove_cvref_t<E>, error_list_t>::value
		auto set_error(E&& err) const
			noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<E>, E&&>) -> void
		{
			Op::set_error_from_handle(_target, ::std::forward<E>(err));
		}

		[[nodiscard]] auto is_stopped() const noexcept -> bool
		{
			return Op::is_stopped_from_handle(_target);
		}
	};

	template <class Registrar, class PolicySet, class... ItemTs>
	template <class Rcvr>
	class blocking_callback_sender<Registrar, PolicySet, ItemTs...>::op_state
	{
	public:
		using operation_state_concept = ::stdexec::operation_state_t;
		using traits_t = unregister_storage_traits<unregister_t, wait_tag_t, op_state>;
		using storage_t = typename traits_t::storage_type;
		using handle_t = typename traits_t::handle_type;
		using emitter_t = emitter_handle<op_state>;
		using unreg_handle_t = ::std::invoke_result_t<Registrar&, emitter_t>;
		using unreg_ctrl_t = unregister_controller<op_state, unregister_t, unreg_handle_t, exception_policy_t>;
		using stop_slot_t = stop_callback_slot<Rcvr, op_state>;
		using wake_token_t = typename wait_policy_t::wake_token;
		using args_tuple_t = ::std::tuple<ItemTs...>;
		static constexpr bool notifies_under_lock = wait_policy_t::notifies_under_lock;

		friend unreg_ctrl_t;
		friend typename stop_slot_t::callback_fn;

		// 阻塞等待节点全部位于调用方栈帧上，通过 dsal::intrusive_list 串接实现零堆分配 FIFO 排队。
		// is_waiting 用于区分"同步快路径未进入等待"与"异步路径已注册等待"，避免向未休眠的 RTOS 任务发送多余通知。
		struct wait_node : wait_policy_t::wait_node_base
		{
			wait_node* prev{ nullptr };
			wait_node* next{ nullptr };
			args_tuple_t* args_ptr{ nullptr };
			emit_status status{ emit_status::accepted };
			bool is_waiting{ false };
		};

		struct next_receiver
		{
			using receiver_concept = ::stdexec::receiver_t;

			op_state* _op;

			auto set_value() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁 _next_op 内部的 *this 之前先拷贝指针
				op->_next_op.destroy();
				op->on_next_completed(false);
			}

			auto set_stopped() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁 _next_op 内部的 *this 之前先拷贝指针
				op->_next_op.destroy();
				op->on_next_completed(true);
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr>
			{
				return ::stdexec::get_env(_op->_rcvr);
			}
		};

		using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_sender_t>;
		using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_receiver>;

		static constexpr bool is_nothrow_launch =
			noexcept(::exec::set_next(::std::declval<Rcvr&>(), ::std::declval<item_sender_t>()))
			&& noexcept(::stdexec::connect(::std::declval<next_sender_t>(), ::std::declval<next_receiver>()));

		template <class Reg, class Pol, class R>
		constexpr op_state(Reg&& reg, Pol&& pol, R&& rcvr)
			noexcept(::std::is_nothrow_constructible_v<Registrar, Reg&&>
				&& ::std::is_nothrow_constructible_v<Rcvr, R&&>
				&& ::std::is_nothrow_constructible_v<storage_t, wait_tag_t&&, op_state*>
				&& ::std::is_nothrow_constructible_v<unreg_ctrl_t, unregister_t&&>)
			: _registrar{ ::std::forward<Reg>(reg) }
			, _rcvr{ ::std::forward<R>(rcvr) }
			, _storage{ ::std::move(pol.resource_policy), this }
			, _unreg{ ::std::move(pol.unregister) }
		{}

		op_state(op_state&&) = delete;
		op_state(op_state const&) = delete;
		auto operator=(op_state&&) -> op_state& = delete;
		auto operator=(op_state const&) -> op_state& = delete;

		[[nodiscard]] constexpr auto storage() noexcept -> storage_t& { return _storage; }
		[[nodiscard]] constexpr auto drain_state() noexcept -> push_drain_state<full_error_list_type>& { return _state; }

		auto start() & noexcept -> void
		{
			if constexpr (!stop_slot_t::is_unstoppable)
			{
				if (stop_slot_t::stop_requested(_rcvr))
				{
					::stdexec::set_stopped(::std::move(_rcvr));
					return;
				}
			}

			_unreg.begin_register();
			_stop_slot.emplace(_rcvr, this);

			if constexpr (!stop_slot_t::is_unstoppable)
			{
				bool const stopped_early = with_lock([this]() noexcept -> bool {
					if (_state.term == term_kind::token_stop)
					{
						_unreg.abort_before_register_locked();
						_state.terminal_claimed = true;
						traits_t::detach_locked(_storage);
						return true;
					}
					return false;
				});

				if (stopped_early)
				{
					_stop_slot.reset();
					::stdexec::set_stopped(::std::move(_rcvr));
					return;
				}
			}

			emitter_t emitter{ traits_t::make_handle(_storage, this) };

			bool const reg_ok = _unreg.invoke_registrar(
				[&]() noexcept(::std::is_nothrow_invocable_v<Registrar&, emitter_t>) -> unreg_handle_t {
					return _registrar(::std::move(emitter));
				},
				[this](auto&& err) noexcept {
					bool const enter = with_lock([&]() noexcept -> bool {
						_unreg.finish_register_err_locked();
						_state.record_internal_error(::std::forward<decltype(err)>(err));
						if constexpr (notifies_under_lock)
							wake_all_queued_under_lock();
						if (_state.draining || _state.next_op_active)
							return false;
						_state.draining = true;
						return true;
					});
					if constexpr (!notifies_under_lock)
						wake_all_queued_unlocked();
					if (enter)
						drain(/*from_callback=*/false, /*from_stop_cb=*/false, nullptr);
				});

			if (!reg_ok)
				return;

			bool const enter = with_lock([this]() noexcept -> bool {
				_unreg.finish_register_ok_locked();
				if (_state.draining || _state.next_op_active)
					return false;
				if (_queued.empty() && _state.term == term_kind::none)
					return false;
				_state.draining = true;
				return true;
			});

			if (enter)
				drain(/*from_callback=*/false, /*from_stop_cb=*/false, nullptr);
		}

		// 生产者入口：将参数元组与 wait_node 固定在调用方栈帧上，按锁内决策 path_t 在锁外执行直接发射或阻塞排队。
		template <class... Args>
		static auto emit_and_wait_from_handle(handle_t const& target, Args&&... args) noexcept -> emit_status
		{
			args_tuple_t args_tuple{ ::std::forward<Args>(args)... };
			wait_node node{};
			if constexpr (sizeof...(ItemTs) > 0)
				node.args_ptr = ::std::addressof(args_tuple);

			// 锁内计算的发送路径决策（锁外执行对应动作，严禁持锁调用用户代码或阻塞）：
			enum class path_t : ::std::uint8_t
			{
				closed,   // 序列已进入终态或控制块已解绑，直接返回 emit_status::closed（不阻塞）
				stop_now, // 检测到 stop_token 已触发且当前空闲，由本线程接管关闭排空并返回 closed
				queued,   // 已有其他活跃生产者/排空线程：本节点已挂入 _queued 队列，锁外调用 wp.wait(node) 阻塞
				direct,   // 空闲快路径：已抢占 _active_producer 与 draining，锁外直接发射并在异步时才阻塞
			};

			struct lock_res
			{
				op_state* op{ nullptr };
				wait_policy_t* wp_ptr{ nullptr };
				path_t path{ path_t::closed };
			};

			[[maybe_unused]] auto pin = traits_t::pin(target);

			auto const lr = traits_t::lock_from_handle(
				target,
				lock_fn(),
				[&](op_state& op) noexcept -> lock_res {
					if (op._state.term != term_kind::none)
						return { nullptr, nullptr, path_t::closed };

					if (!op._state.next_op_active && !op._state.draining)
					{
						if (stop_slot_t::stop_requested(op._rcvr))
						{
							op._state.record_token_stop();
							if constexpr (notifies_under_lock)
								op.wake_all_queued_under_lock();
							op._state.draining = true;
							return { &op, &op.wp(), path_t::stop_now };
						}
						op._active_producer = &node;
						node.is_waiting = false; // 同步快路径零等待、零唤醒开销
						op._state.next_op_active = true;
						op._state.draining = true;
						return { &op, &op.wp(), path_t::direct };
					}

					node.is_waiting = true;
					op.wp().prepare_wait_locked(node);
					op._queued.push_back(&node);
					return { &op, &op.wp(), path_t::queued };
				},
				[]() noexcept -> lock_res {
					return { nullptr, nullptr, path_t::closed };
				});

			switch (lr.path)
			{
			case path_t::closed:
				return emit_status::closed;

			case path_t::stop_now:
				if constexpr (!notifies_under_lock)
					lr.op->wake_all_queued_unlocked();
				lr.op->drain(/*from_callback=*/true, /*from_stop_cb=*/false, nullptr);
				return emit_status::closed;

			case path_t::queued:
				lr.wp_ptr->wait(node); // 即使 shared_unfenced 解绑 op_state，pin 仍保活控制块与 wp
				return node.status;

			case path_t::direct:
				lr.op->launch_from_args_unlocked(args_tuple);
				if (lr.op->drain(/*from_callback=*/true, /*from_stop_cb=*/false, &node))
				{
					lr.wp_ptr->wait(node);
				}
				// 注意：若 drain() 返回 false，说明 node 已完成且 op_state 可能已被销毁；
				// 此时严禁再访问 op，只能读取当前栈上的 node.status。
				return node.status;
			}
			::std::unreachable();
		}

		static auto set_done_from_handle(handle_t const& target) noexcept -> void
		{
			[[maybe_unused]] auto pin = traits_t::pin(target);
			op_state* owner = traits_t::lock_from_handle(
				target,
				lock_fn(),
				[](op_state& op) noexcept -> op_state* {
					if (!op._state.record_upstream_eof())
						return nullptr;
					if (op._state.draining || op._state.next_op_active || op._unreg.in_register())
						return nullptr;
					op._state.draining = true;
					return &op;
				},
				[]() noexcept -> op_state* { return nullptr; });

			if (owner)
				owner->drain(/*from_callback=*/true, /*from_stop_cb=*/false, nullptr);
		}

		template <class E>
		static auto set_error_from_handle(handle_t const& target, E&& err)
			noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<E>, E&&>) -> void
		{
			[[maybe_unused]] auto pin = traits_t::pin(target);
			struct res_t
			{
				op_state* owner{ nullptr };
				bool wake_q{ false };
			};

			auto const r = traits_t::lock_from_handle(
				target,
				lock_fn(),
				[&](op_state& op) noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<E>, E&&>) -> res_t {
					if (!op._state.record_upstream_error(::std::forward<E>(err)))
						return {};
					if constexpr (!is_drain_then_error && notifies_under_lock)
						op.wake_all_queued_under_lock();
					if (op._state.draining || op._state.next_op_active || op._unreg.in_register())
						return { nullptr, !is_drain_then_error };
					op._state.draining = true;
					return { &op, !is_drain_then_error };
				},
				[]() noexcept -> res_t { return {}; });

			if constexpr (!is_drain_then_error && !notifies_under_lock)
			{
				if (r.wake_q)
					wake_all_queued_from_handle_unlocked(target);
			}

			if (r.owner)
				r.owner->drain(/*from_callback=*/true, /*from_stop_cb=*/false, nullptr);
		}

		[[nodiscard]] static auto is_stopped_from_handle(handle_t const& target) noexcept -> bool
		{
			return traits_t::lock_from_handle(
				target,
				lock_fn(),
				[](op_state& op) noexcept -> bool {
					return op._state.term != term_kind::none || stop_slot_t::stop_requested(op._rcvr);
				},
				[]() noexcept -> bool { return true; });
		}

	private:
		static constexpr auto lock_fn() noexcept
		{
			return [](wait_policy_t& wp, auto&& body) noexcept(
				noexcept(wp.with_lock(::std::forward<decltype(body)>(body)))) -> decltype(auto) {
				return wp.with_lock(::std::forward<decltype(body)>(body));
			};
		}

		[[nodiscard]] auto wp() noexcept -> wait_policy_t& { return _storage.resource(); }

		template <class Fn>
		auto with_lock(Fn&& fn) noexcept(noexcept(wp().with_lock(::std::forward<Fn>(fn)))) -> decltype(auto)
		{
			return wp().with_lock(::std::forward<Fn>(fn));
		}

		// 当 notifies_under_lock == true（如 std::mutex + std::condition_variable）时使用：
		// 在单次临界区内唤醒全部排队生产者，解锁后不再访问任何节点，彻底杜绝栈节点 UAF。
		auto wake_all_queued_under_lock() noexcept -> void
		{
			if (_queued.empty())
				return;
			while (!_queued.empty())
			{
				auto* n = _queued.pop_front();
				n->status = emit_status::closed;
				static_cast<void>(wp().mark_ready_locked(*n));
			}
			if constexpr (notifies_under_lock)
				wp().notify_locked();
		}

		// 当 notifies_under_lock == false（如 RTOS TaskHandle_t）时使用：
		// 每次临界区弹出一个节点，拷贝自包含 wake_token 后在锁外唤醒，不触碰节点或 op_state。
		auto wake_all_queued_unlocked() noexcept -> void
		{
			while (true)
			{
				auto tok = with_lock([this]() noexcept -> ::std::optional<wake_token_t> {
					if (_queued.empty())
						return ::std::nullopt;
					auto* n = _queued.pop_front();
					n->status = emit_status::closed;
					return wp().mark_ready_locked(*n);
				});
				if (!tok)
					break;
				wp().notify_unlocked(::std::move(*tok));
			}
		}

		static auto wake_all_queued_from_handle_unlocked(handle_t const& target) noexcept -> void
		{
			while (true)
			{
				struct pop_res
				{
					wait_policy_t* wp_ptr{ nullptr };
					::std::optional<wake_token_t> tok{};
				};
				auto r = traits_t::lock_from_handle(
					target,
					lock_fn(),
					[](op_state& op) noexcept -> pop_res {
						if (op._queued.empty())
							return {};
						auto* n = op._queued.pop_front();
						n->status = emit_status::closed;
						return { &op.wp(), op.wp().mark_ready_locked(*n) };
					},
					[]() noexcept -> pop_res { return {}; });
				if (!r.tok)
					break;
				r.wp_ptr->notify_unlocked(::std::move(*r.tok));
			}
		}

		auto on_stop_requested() noexcept -> void
		{
			bool const enter = with_lock([this]() noexcept -> bool {
				if (_state.terminal_claimed)
					return false;
				_state.record_token_stop();
				// 关闭第 1 步：立即唤醒所有排队中（非活跃）生产者；保持 _active_producer 阻塞直至 ~next_op()。
				if constexpr (notifies_under_lock)
					wake_all_queued_under_lock();
				if (_state.draining || _state.next_op_active || _unreg.in_register())
					return false;
				_state.draining = true;
				return true;
			});

			if constexpr (!notifies_under_lock)
				wake_all_queued_unlocked();

			if (enter)
				drain(/*from_callback=*/false, /*from_stop_cb=*/true, nullptr);
		}

		auto on_unreg_resume() noexcept -> void
		{
			drain(/*from_callback=*/false, /*from_stop_cb=*/false, nullptr);
		}

		// 由 next_receiver 在 _next_op.destroy() 之后立即调用
		auto on_next_completed(bool is_stopped) noexcept -> void
		{
			struct res_t
			{
				bool enter_drain{ false };
				bool has_active_wake{ false };
				bool wake_queued{ false };
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS wake_token_t active_tok{};
			};

			auto res = with_lock([&]() noexcept -> res_t {
				res_t r{};
				_state.next_op_active = false;

				// 关闭第 2/3 步：_next_op 已彻底销毁，此时可安全唤醒 _active_producer
				if (auto* finished = ::std::exchange(_active_producer, nullptr))
				{
					finished->status = emit_status::accepted;
					if (finished->is_waiting)
					{
						r.active_tok = wp().mark_ready_locked(*finished);
						r.has_active_wake = true;
						if constexpr (notifies_under_lock)
							wp().notify_locked();
					}
				}

				if (is_stopped)
				{
					_state.record_downstream_break();
					if constexpr (notifies_under_lock)
						wake_all_queued_under_lock();
					else
						r.wake_queued = true;
				}

				if (!_state.draining)
				{
					_state.draining = true;
					r.enter_drain = true;
				}
				return r;
			});

			if constexpr (!notifies_under_lock)
			{
				if (res.has_active_wake)
					wp().notify_unlocked(::std::move(res.active_tok));
				if (res.wake_queued)
					wake_all_queued_unlocked();
			}

			if (res.enter_drain)
				drain(/*from_callback=*/false, /*from_stop_cb=*/false, nullptr);
		}

		auto launch_from_args_unlocked(args_tuple_t& args) noexcept -> void
		{
			if constexpr (sizeof...(ItemTs) == 0)
				launch_item_unlocked(item_sender_t{});
			else
				launch_item_unlocked(item_sender_t{ ::std::move(args) });
		}

		auto launch_item_unlocked(item_sender_t&& item_sender) noexcept -> void
		{
			bool const constructed = exception_policy_t::guard_bool(
				[&]() noexcept(is_nothrow_launch) {
					_next_op.construct_from([&]() noexcept(is_nothrow_launch) {
						return ::stdexec::connect(
							::exec::set_next(_rcvr, ::std::move(item_sender)),
							next_receiver{ this });
					});
				},
				[this](auto&& err) noexcept {
					struct err_wake_t
					{
						bool has_active{ false };
						NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS wake_token_t active_tok{};
					};
					auto ew = with_lock([&]() noexcept -> err_wake_t {
						err_wake_t w{};
						_state.next_op_active = false;
						_state.record_internal_error(::std::forward<decltype(err)>(err));
						if (auto* failed = ::std::exchange(_active_producer, nullptr))
						{
							failed->status = emit_status::closed;
							if (failed->is_waiting)
							{
								w.active_tok = wp().mark_ready_locked(*failed);
								w.has_active = true;
							}
						}
						if constexpr (notifies_under_lock)
						{
							wake_all_queued_under_lock();
							if (w.has_active)
								wp().notify_locked();
						}
						return w;
					});
					if constexpr (!notifies_under_lock)
					{
						if (ew.has_active)
							wp().notify_unlocked(::std::move(ew.active_tok));
						wake_all_queued_unlocked();
					}
				});

			if (constructed)
				::stdexec::start(_next_op.get());
		}

		// 迭代式排空循环（O(1) 栈空间、零堆分配）：
		// 当且仅当 self_node 仍处于活跃状态且调用方需要在锁外 wp.wait(*self_node) 时返回 true。
		auto drain(bool from_callback, bool from_stop_cb, wait_node* self_node) noexcept -> bool
		{
			// 锁内计算的本轮排空动作（退出临界区后再通过 switch 分发，杜绝持锁调用户代码）：
			enum class step_t : ::std::uint8_t
			{
				park = 0, // 暂停排空：无待处理项，或正等待异步 next_op / register() / 异步注销完成
				recheck,  // 刚在锁内完成队列清理或取消标记，立即重新进入下一轮锁内判定
				launch,   // 已弹出下一个排队生产者节点，锁外启动其 borrowed_item_sender
				unreg,    // 所有阻塞生产者均已唤醒：交由 unregister_controller 在锁外执行注销围栏
				finalize, // 全部围栏就绪：交由 finalize_sequence_terminal 重置 stop_slot 并发射终态
			};

			struct decision_t
			{
				step_t step{ step_t::park };
				drain_hook_action unreg_act{ drain_hook_action::park };
				bool need_wait{ false };
				bool wake_queued_unlocked{ false };
				term_kind final_term{ term_kind::none };
				storage_slot<item_sender_t> item_sender{};
				bool has_item_sender{ false };

				~decision_t() noexcept
				{
					if (has_item_sender)
						item_sender.destroy();
				}
			};

			while (true)
			{
				decision_t dec{};

				with_lock([&]() noexcept {
					if (_state.next_op_active)
					{
						if (self_node != nullptr && _active_producer == self_node)
						{
							self_node->is_waiting = true;
							wp().prepare_wait_locked(*self_node);
							dec.need_wait = true;
						}
						_state.draining = false;
						dec.step = step_t::park;
						return;
					}

					bool const allow_drain =
						(_state.term == term_kind::none)
						|| (_state.term == term_kind::eof)
						|| (_state.term == term_kind::error && is_drain_then_error);

					if (allow_drain && !_queued.empty())
					{
						if (stop_slot_t::stop_requested(_rcvr))
						{
							_state.record_token_stop();
							if constexpr (notifies_under_lock)
								wake_all_queued_under_lock();
							else
								dec.wake_queued_unlocked = true;
							dec.step = step_t::recheck;
							return;
						}

						auto* next_node = _queued.pop_front();
						_active_producer = next_node;
						_state.next_op_active = true;
						if constexpr (sizeof...(ItemTs) == 0)
							dec.item_sender.construct();
						else
							dec.item_sender.construct(::std::move(*next_node->args_ptr));
						dec.has_item_sender = true;
						dec.step = step_t::launch;
						return;
					}

					if (!allow_drain && !_queued.empty())
					{
						if constexpr (notifies_under_lock)
							wake_all_queued_under_lock();
						else
							dec.wake_queued_unlocked = true;
						dec.step = step_t::recheck;
						return;
					}

					if (_state.term == term_kind::none || _unreg.in_register())
					{
						_state.draining = false;
						dec.step = step_t::park;
						return;
					}

					// 关闭第 4 步：至此已满足 !next_op_active、_active_producer == nullptr、_queued.empty()；
					// 所有阻塞生产者均已被唤醒，先在锁内解绑共享控制块再交由 unregister_controller 判定围栏。
					traits_t::detach_locked(_storage);
					auto const act = _unreg.template decide_locked<traits_t::is_shared>(from_callback, from_stop_cb);
					if (act == drain_hook_action::park)
					{
						_state.draining = false;
						dec.step = step_t::park;
						return;
					}
					if (act != drain_hook_action::ready_to_finalize)
					{
						dec.step = step_t::unreg;
						dec.unreg_act = act;
						return;
					}

					if (_state.terminal_claimed)
					{
						_state.draining = false;
						dec.step = step_t::park;
						return;
					}

					_state.terminal_claimed = true;
					_state.draining = false;
					dec.final_term = _state.term;
					dec.step = step_t::finalize;
				});

				if constexpr (!notifies_under_lock)
				{
					if (dec.wake_queued_unlocked)
						wake_all_queued_unlocked();
				}

				switch (dec.step)
				{
				case step_t::park:
					return dec.need_wait;

				case step_t::recheck:
					continue;

				case step_t::launch:
					launch_item_unlocked(::std::move(dec.item_sender.get()));
					continue;

				case step_t::unreg:
					if (!_unreg.run_unlocked(*this, dec.unreg_act))
						return false;
					continue;

				case step_t::finalize:
					// 关闭第 5 步：无条件重置 stop_slot 并发射终态完成信号
					finalize_sequence_terminal(_stop_slot, _rcvr, _state, dec.final_term);
					return false;
				}
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Registrar _registrar;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS storage_t _storage;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS unreg_ctrl_t _unreg;

		push_drain_state<full_error_list_type> _state{};
		wait_node* _active_producer{ nullptr };
		::NAGISA_NS::dsal::intrusive_list<wait_node> _queued{};

		storage_slot<next_op_t> _next_op{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS stop_slot_t _stop_slot{};
	};

	template <class... ItemTs, class Registrar, class... Policies>
	[[nodiscard]] constexpr auto from_blocking_callback(Registrar&& registrar, Policies&&... policies)
	{
		auto pol = make_policy_set<policy_profile::blocking_callback>(::std::forward<Policies>(policies)...);
		using sender_t = blocking_callback_sender<::std::remove_cvref_t<Registrar>, decltype(pol), ItemTs...>;
		return sender_t{ ::std::forward<Registrar>(registrar), ::std::move(pol) };
	}
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

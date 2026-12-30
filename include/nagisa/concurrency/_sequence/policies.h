#pragma once

// 序列模块策略与扩展点定义层（纯核心：零异常、零堆、零 <mutex>）。
//
// 整体设计思路：
//   所有正交维度（背压队列、注销围栏与存储生命周期、流错误排空、错误类型、临界区/阻塞等待、异常捕获）
//   均抽象为编译期策略标签，并在 make_policy_set 中按类别萃取，顺序无关、零运行期开销。
//   为了让纯核心保持 freestanding 且不写任何 #if 特性分流，本文件开放三个编译期扩展点：
//     - is_*_policy_v<T>                  ：扩展头文件注册新策略标签
//     - queue_for<Item, BackpressureTag>  ：dynamic_fifo.h 注入堆分配环形队列
//     - unregister_storage_traits<...>    ：shared_unfenced.h 注入 shared_ptr 控制块生命周期

#include "./utils.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// overflow：FIFO 缓冲区写满时的溢出处理策略。
	enum class overflow : ::std::uint8_t
	{
		// 保留历史数据，拒绝新到达元素（try_emit 返回 dropped）；适合按序命令/协议帧。
		drop_newest = 0,
		// 淘汰队首最旧元素并写入新数据（try_emit 返回 overwritten）；适合实时传感器滑动窗口。
		drop_oldest,
	};

	// offload_when：sync_fenced_offload 模式下将注销动作卸载到外部调度器的触发时机。
	enum class offload_when : ::std::uint8_t
	{
		// 仅在回调线程或 stop_token 回调内触发注销时卸载（防止回调内同步 unregister 自死锁）；
		// 若由异步消费者线程触发，则直接同步注销以省去一次调度跳转。
		on_callback_or_stop_cb = 0,
		// 无论触发线程为何，总是卸载到目标调度器；适合 ISR/中断源或要求固定线程注销的外部 API。
		always,
	};

	// 背压策略：决定消费者正在执行 next_op（忙碌）期间新事件到达时的缓冲与淘汰行为。
	namespace backpressure
	{
		// 零槽位：消费者空闲时直通交接，忙碌时直接丢弃（返回 dropped）。
		struct drop_when_busy {};

		// 单槽覆写（零堆）：忙碌时仅保留最新一条事件，后到者覆盖前值（返回 overwritten）。
		struct latest {};

		// 内联定长环形 FIFO（零堆）：在 op_state 内原地分配 Capacity 个槽位。
		template <::std::size_t Capacity, overflow Overflow = overflow::drop_newest>
			requires (Capacity > 0)
		struct bounded_fifo
		{
			static constexpr ::std::size_t capacity = Capacity;
			static constexpr overflow overflow_policy = Overflow;
		};
	}

	// 注销围栏策略：表达外部回调 API 的注销保证，以决定终态信号何时能安全发出且无 UAF。
	// （无围栏共享控制块 shared_unfenced 位于独立扩展头 sequence/shared_unfenced.h）
	namespace unregister_mode
	{
		// 同步围栏（默认，零堆）：直接调用注销句柄，且外部 API 保证返回后不再有任何在飞回调。
		// 注意：若外部 API 在回调线程内调用 unregister 会自死锁，须改用 sync_fenced_offload。
		struct sync_fenced {};

		// 卸载同步围栏（零堆）：通过不可取消环境 env<> 切到指定调度器后再同步注销，
		// 用于隔离回调线程/中断上下文与可能阻塞的注销调用。
		template <::stdexec::scheduler Sched, offload_when When = offload_when::on_callback_or_stop_cb>
		struct sync_fenced_offload
		{
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Sched scheduler;
			static constexpr offload_when when = When;
		};

		template <offload_when When = offload_when::on_callback_or_stop_cb, ::stdexec::scheduler Sched>
		[[nodiscard]] constexpr auto offload_to(Sched&& sched)
			noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<Sched>, Sched&&>)
			-> sync_fenced_offload<::std::remove_cvref_t<Sched>, When>
		{
			return sync_fenced_offload<::std::remove_cvref_t<Sched>, When>{ ::std::forward<Sched>(sched) };
		}

		// 异步围栏（零堆）：发起异步注销并挂起终结流程，待底层停稳回调（或注销 sender 完成）后再发终态。
		struct async_fenced {};
	}

	// 流错误排空策略：上游调用 set_error(e) 时如何处理队列里尚未消费的正常元素。
	namespace stream_error
	{
		// 先把已入队的有效元素全部发给下游，再发 set_error(e)（默认）。
		struct drain_then_error {};

		// 立即清空队列中未消费元素，待当前活跃 next_op 销毁后立刻发 set_error(e)。
		struct fail_fast {};
	}

	// 声明有限流可能发出的序列级错误类型（set_error）与逐元素可恢复错误类型（try_emit_error）。
	template <class... Es>
	struct error_types {};

	template <class... Es>
	struct item_error_types {};

	// 默认无异常策略：不生成任何 try/catch 也不追加 exception_ptr 签名，保证 -fno-exceptions 零开销。
	// 如需捕获异常，显式包含 sequence/exception.h 并传入 nc::catch_exceptions。
	struct no_exception_policy
	{
		static constexpr bool enabled = false;
		using extra_error_list = type_list<>;

		template <class Fn, class OnError>
		static constexpr auto guard_bool(Fn&& fn, OnError&&) noexcept -> bool
		{
			::std::forward<Fn>(fn)();
			return true;
		}

		template <class Fn, class OnError>
		static constexpr auto guard_void(Fn&& fn, OnError&&) noexcept -> void
		{
			::std::forward<Fn>(fn)();
		}
	};

	// 临界区策略包装：区分“类型标签（在 op_state 内原地构造，以支持不可移动的 std::mutex）”
	// 与“值包装（携带自定义临界区句柄/引用）”。
	template <class CS>
	struct critical_section_type
	{
		using type = CS;
	};

	template <class CS>
	struct critical_section_value
	{
		using type = CS;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS CS cs;
	};

	template <class CS>
	[[nodiscard]] constexpr auto with_critical_section() noexcept -> critical_section_type<CS>
	{
		return {};
	}

	template <class CS>
	[[nodiscard]] constexpr auto with_critical_section(CS&& cs)
		noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<CS>, CS&&>)
		-> critical_section_value<::std::remove_cvref_t<CS>>
	{
		return critical_section_value<::std::remove_cvref_t<CS>>{ ::std::forward<CS>(cs) };
	}

	// blocking_wait_policy 概念与策略包装（供 from_blocking_callback 与 std_support.h 共用）：
	// 参数化互斥与生产者线程阻塞等待，实现零堆分配与零 UAF：
	//  - notifies_under_lock == true（如 std_blocking_wait_policy）：
	//    唤醒严格在锁内完成（notify_locked()），确保解锁后既不访问栈上 wait_node，也不访问 op_state 内的 CV。
	//  - notifies_under_lock == false（如 FreeRTOS TaskHandle_t + ulTaskNotifyTakeIndexed）：
	//    mark_ready_locked() 将 RTOS 句柄拷贝至自包含 wake_token，并在临界区外唤醒。
	template <class WP>
	concept blocking_wait_policy = requires(
		WP& wp,
		typename WP::wait_node_base& node,
		typename WP::wake_token tok)
	{
		typename WP::wait_node_base;
		typename WP::wake_token;
		{ WP::notifies_under_lock } -> ::std::convertible_to<bool>;
		{ wp.with_lock([]() noexcept {}) };
		{ wp.prepare_wait_locked(node) } noexcept;
		{ wp.mark_ready_locked(node) } noexcept -> ::std::same_as<typename WP::wake_token>;
		{ wp.notify_unlocked(::std::move(tok)) } noexcept;
		{ wp.wait(node) } noexcept;
	} && (!WP::notifies_under_lock || requires(WP& wp) {
		{ wp.notify_locked() } noexcept;
	});

	template <blocking_wait_policy WP>
	struct blocking_wait_type
	{
		using type = WP;
	};

	template <blocking_wait_policy WP>
	struct blocking_wait_value
	{
		using type = WP;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS WP wp;
	};

	template <blocking_wait_policy WP>
	[[nodiscard]] constexpr auto with_blocking_wait() noexcept -> blocking_wait_type<WP>
	{
		return {};
	}

	template <class WP>
		requires blocking_wait_policy<::std::remove_cvref_t<WP>>
	[[nodiscard]] constexpr auto with_blocking_wait(WP&& wp)
		noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<WP>, WP&&>)
		-> blocking_wait_value<::std::remove_cvref_t<WP>>
	{
		return blocking_wait_value<::std::remove_cvref_t<WP>>{ ::std::forward<WP>(wp) };
	}

	// resource_member_box：在 op_state 或共享控制块的成员初始化列表里原地构造不可移动资源
	// （std::mutex / std_blocking_wait_policy），避免 GCC 下 prvalue 工厂函数向
	// [[no_unique_address]] 成员初始化时无法拷贝消除的问题。
	template <class PolicyTag>
	struct resource_member_box;

	template <class CS>
	struct resource_member_box<critical_section_type<CS>>
	{
		using resource_type = CS;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS CS resource{};

		constexpr explicit resource_member_box(critical_section_type<CS> const&)
			noexcept(::std::is_nothrow_default_constructible_v<CS>)
		{}
	};

	template <class CS>
	struct resource_member_box<critical_section_value<CS>>
	{
		using resource_type = CS;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS CS resource;

		constexpr explicit resource_member_box(critical_section_value<CS> p)
			noexcept(::std::is_nothrow_move_constructible_v<CS>)
			: resource(::std::move(p.cs))
		{}
	};

	template <blocking_wait_policy WP>
	struct resource_member_box<blocking_wait_type<WP>>
	{
		using resource_type = WP;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS WP resource{};

		constexpr explicit resource_member_box(blocking_wait_type<WP> const&)
			noexcept(::std::is_nothrow_default_constructible_v<WP>)
		{}
	};

	template <blocking_wait_policy WP>
	struct resource_member_box<blocking_wait_value<WP>>
	{
		using resource_type = WP;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS WP resource;

		constexpr explicit resource_member_box(blocking_wait_value<WP> p)
			noexcept(::std::is_nothrow_move_constructible_v<WP>)
			: resource(::std::move(p.wp))
		{}
	};

	// 注销存储扩展点（unregister_storage_traits）：
	// - 主模板（sync_fenced / sync_fenced_offload / async_fenced）：零堆分配，临界区或等待策略
	//   直接内联存于 op_state，发射器仅保存 OpState*；
	// - 扩展头 sequence/shared_unfenced.h 特化该模板，将锁与解绑标志托管到 std::shared_ptr 控制块，
	//   使三大回调数据源（from_callback / from_blocking_callback / from_inline_callback）完全消除重复分支。
	template <class UnregTag, class ResourcePolicy, class OpState>
	struct unregister_storage_traits
	{
		static constexpr bool is_shared = false;
		using resource_type = typename ResourcePolicy::type;
		using handle_type = OpState*;

		struct storage_type
		{
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS resource_member_box<ResourcePolicy> box;

			constexpr storage_type(ResourcePolicy p, OpState*)
				noexcept(::std::is_nothrow_constructible_v<resource_member_box<ResourcePolicy>, ResourcePolicy&&>)
				: box(::std::move(p))
			{}

			[[nodiscard]] constexpr auto resource() noexcept -> resource_type& { return box.resource; }
		};

		[[nodiscard]] static constexpr auto make_handle(storage_type&, OpState* owner) noexcept -> handle_type
		{
			return owner;
		}

		// 固定 op_state 模式下由注销围栏保证无残留回调，解绑为空操作
		static constexpr auto detach_locked(storage_type&) noexcept -> void {}

		// 通过发射器句柄访问 op_state：固定模式下 op_state 必然存活，直接零开销调用 on_live
		template <class LockFn, class OnLive, class OnDetached>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		static auto lock_from_handle(
			handle_type h,
			LockFn&& lock_fn,
			OnLive&& on_live,
			OnDetached&&)
			noexcept(noexcept(lock_fn(h->storage().resource(), ::std::declval<void(*)() noexcept>()))
				&& ::std::is_nothrow_invocable_v<OnLive&, OpState&>) -> decltype(auto)
		{
			return lock_fn(h->storage().resource(), [&]() noexcept(::std::is_nothrow_invocable_v<OnLive&, OpState&>) -> decltype(auto) {
				return on_live(*h);
			});
		}

		// 在持有句柄期间固定控制块（固定模式下为空对象，零开销）
		struct pin_guard {};
		[[nodiscard]] static constexpr auto pin(handle_type const&) noexcept -> pin_guard { return {}; }
	};

	// 队列策略实现（所有成员仅在临界区内由排空引擎调用，本身无需内部加锁）。
	template <class Q, class Item>
	concept item_queue_policy = requires(Q& q, Q const& cq)
	{
		{ cq.empty() } noexcept -> ::std::same_as<bool>;
		{ q.clear() } noexcept;
		{ Q::is_noexcept_pop } -> ::std::convertible_to<bool>;
	};

	template <class Item>
	struct drop_when_busy_queue
	{
		using value_type = Item;
		static constexpr bool is_noexcept_pop = true;

		constexpr drop_when_busy_queue() noexcept = default;
		constexpr explicit drop_when_busy_queue(backpressure::drop_when_busy) noexcept {}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return true; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return true; }

		template <class... Args>
		[[nodiscard]] constexpr auto try_push(Args&&...) noexcept -> emit_status
		{
			return emit_status::dropped;
		}

		[[nodiscard]] auto pop() noexcept -> Item
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "pop() called on empty drop_when_busy_queue");
			::std::unreachable();
		}

		constexpr auto clear() noexcept -> void {}
	};

	template <>
	struct drop_when_busy_queue<void>
	{
		using value_type = void;
		static constexpr bool is_noexcept_pop = true;

		constexpr drop_when_busy_queue() noexcept = default;
		constexpr explicit drop_when_busy_queue(backpressure::drop_when_busy) noexcept {}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return true; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return true; }
		[[nodiscard]] constexpr auto try_push() noexcept -> emit_status { return emit_status::dropped; }
		auto pop() noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "pop() called on empty drop_when_busy_queue");
			::std::unreachable();
		}
		constexpr auto clear() noexcept -> void {}
	};

	template <class Item>
	class latest_queue
	{
	public:
		using value_type = Item;
		static constexpr bool is_noexcept_pop = ::std::is_nothrow_move_constructible_v<Item>;

		constexpr latest_queue() noexcept = default;
		constexpr explicit latest_queue(backpressure::latest) noexcept {}
		latest_queue(latest_queue&&) = delete;
		latest_queue(latest_queue const&) = delete;
		auto operator=(latest_queue&&) -> latest_queue& = delete;
		auto operator=(latest_queue const&) -> latest_queue& = delete;

		constexpr ~latest_queue() noexcept
		{
			clear();
		}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return !_has_value; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _has_value; }

		template <class... Args>
		constexpr auto try_push(Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<Item, Args&&...>) -> emit_status
		{
			if (_has_value)
			{
				_slot.destroy();
				_has_value = false; // 必须在重新构造前清除标志，保证异常安全
				_slot.construct(::std::forward<Args>(args)...);
				_has_value = true;
				return emit_status::overwritten;
			}
			_slot.construct(::std::forward<Args>(args)...);
			_has_value = true;
			return emit_status::accepted;
		}

		[[nodiscard]] constexpr auto pop() noexcept(is_noexcept_pop) -> Item
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_has_value);
			struct guard_t
			{
				latest_queue* self;
				constexpr ~guard_t() noexcept
				{
					self->_slot.destroy();
					self->_has_value = false;
				}
			} guard{ this };
			return ::std::move(_slot.get());
		}

		constexpr auto clear() noexcept -> void
		{
			if (_has_value)
			{
				_slot.destroy();
				_has_value = false;
			}
		}

	private:
		storage_slot<Item> _slot;
		bool _has_value{ false };
	};

	template <>
	class latest_queue<void>
	{
	public:
		using value_type = void;
		static constexpr bool is_noexcept_pop = true;

		constexpr latest_queue() noexcept = default;
		constexpr explicit latest_queue(backpressure::latest) noexcept {}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return !_pending; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _pending; }

		constexpr auto try_push() noexcept -> emit_status
		{
			if (_pending)
				return emit_status::overwritten;
			_pending = true;
			return emit_status::accepted;
		}

		constexpr auto pop() noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_pending);
			_pending = false;
		}

		constexpr auto clear() noexcept -> void { _pending = false; }

	private:
		bool _pending{ false };
	};

	template <class Item, ::std::size_t Capacity, overflow Overflow = overflow::drop_newest>
		requires (Capacity > 0)
	class bounded_fifo_queue
	{
	public:
		using value_type = Item;
		static constexpr ::std::size_t capacity_v = Capacity;
		static constexpr overflow overflow_v = Overflow;
		static constexpr bool is_noexcept_pop = fixed_ring_buffer<Item, Capacity>::is_noexcept_pop;

		constexpr bounded_fifo_queue() noexcept = default;
		constexpr explicit bounded_fifo_queue(backpressure::bounded_fifo<Capacity, Overflow>) noexcept {}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _ring.empty(); }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _ring.full(); }
		[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _ring.size(); }

		template <class... Args>
		constexpr auto try_push(Args&&... args)
			noexcept(noexcept(_ring.emplace_back(::std::forward<Args>(args)...))) -> emit_status
		{
			if constexpr (Overflow == overflow::drop_oldest)
			{
				return _ring.push_overwrite_oldest(::std::forward<Args>(args)...);
			}
			else
			{
				if (_ring.full())
					return emit_status::dropped;
				_ring.emplace_back(::std::forward<Args>(args)...);
				return emit_status::accepted;
			}
		}

		[[nodiscard]] constexpr auto pop() noexcept(is_noexcept_pop) -> Item
		{
			return _ring.pop_front();
		}

		constexpr auto clear() noexcept -> void { _ring.clear(); }

	private:
		fixed_ring_buffer<Item, Capacity> _ring;
	};

	// 从 BackpressureTag 映射到具体 QueueType 的可扩展元工厂（dynamic_fifo.h 会特化此模板）
	template <class Item, class BackpressureTag>
	struct queue_for;

	template <class Item>
	struct queue_for<Item, backpressure::drop_when_busy>
	{
		using type = drop_when_busy_queue<Item>;
	};

	template <class Item>
	struct queue_for<Item, backpressure::latest>
	{
		using type = latest_queue<Item>;
	};

	template <class Item, ::std::size_t Capacity, overflow Overflow>
	struct queue_for<Item, backpressure::bounded_fifo<Capacity, Overflow>>
	{
		using type = bounded_fifo_queue<Item, Capacity, Overflow>;
	};

	template <class Item, class BackpressureTag>
	using queue_for_t = typename queue_for<Item, BackpressureTag>::type;

	// 可扩展的策略类别萃取特征（各独立扩展头文件通过特化这些变量模板接入核心）
	template <class T> inline constexpr bool is_backpressure_policy_v = false;
	template <> inline constexpr bool is_backpressure_policy_v<backpressure::drop_when_busy> = true;
	template <> inline constexpr bool is_backpressure_policy_v<backpressure::latest> = true;
	template <::std::size_t N, overflow O>
	inline constexpr bool is_backpressure_policy_v<backpressure::bounded_fifo<N, O>> = true;

	template <class T> inline constexpr bool is_unregister_policy_v = false;
	template <> inline constexpr bool is_unregister_policy_v<unregister_mode::sync_fenced> = true;
	template <class Sched, offload_when When>
	inline constexpr bool is_unregister_policy_v<unregister_mode::sync_fenced_offload<Sched, When>> = true;
	template <> inline constexpr bool is_unregister_policy_v<unregister_mode::async_fenced> = true;

	template <class T> inline constexpr bool is_stream_error_policy_v = false;
	template <> inline constexpr bool is_stream_error_policy_v<stream_error::drain_then_error> = true;
	template <> inline constexpr bool is_stream_error_policy_v<stream_error::fail_fast> = true;

	template <class T> inline constexpr bool is_error_types_policy_v = false;
	template <class... Es> inline constexpr bool is_error_types_policy_v<error_types<Es...>> = true;

	template <class T> inline constexpr bool is_item_error_types_policy_v = false;
	template <class... Es> inline constexpr bool is_item_error_types_policy_v<item_error_types<Es...>> = true;

	template <class T> inline constexpr bool is_exception_policy_v = false;
	template <> inline constexpr bool is_exception_policy_v<no_exception_policy> = true;

	template <class T> inline constexpr bool is_critical_section_policy_v = false;
	template <class CS> inline constexpr bool is_critical_section_policy_v<critical_section_type<CS>> = true;
	template <class CS> inline constexpr bool is_critical_section_policy_v<critical_section_value<CS>> = true;

	template <class T> inline constexpr bool is_blocking_wait_policy_tag_v = false;
	template <class WP> inline constexpr bool is_blocking_wait_policy_tag_v<blocking_wait_type<WP>> = true;
	template <class WP> inline constexpr bool is_blocking_wait_policy_tag_v<blocking_wait_value<WP>> = true;

	// 为兼容模板模板参数（find_policy_type），提供薄类模板包装
	template <class T> struct is_backpressure_policy : ::std::bool_constant<is_backpressure_policy_v<T>> {};
	template <class T> struct is_unregister_policy : ::std::bool_constant<is_unregister_policy_v<T>> {};
	template <class T> struct is_stream_error_policy : ::std::bool_constant<is_stream_error_policy_v<T>> {};
	template <class T> struct is_error_types_policy : ::std::bool_constant<is_error_types_policy_v<T>> {};
	template <class T> struct is_item_error_types_policy : ::std::bool_constant<is_item_error_types_policy_v<T>> {};
	template <class T> struct is_exception_policy : ::std::bool_constant<is_exception_policy_v<T>> {};
	template <class T> struct is_critical_section_policy : ::std::bool_constant<is_critical_section_policy_v<T>> {};
	template <class T> struct is_blocking_wait_policy_tag : ::std::bool_constant<is_blocking_wait_policy_tag_v<T>> {};

	// 回调源策略配置档位：由同一套 make_policy_set<Profile> 统一校验与萃取，
	// 避免 from_callback / from_inline_callback / from_blocking_callback 各自复制策略解析器。
	enum class policy_profile : ::std::uint8_t
	{
		// from_callback：含背压队列、流错误排空、逐元素错误、临界区与异常策略。
		buffered_callback = 0,
		// from_inline_callback：零缓冲直通，仅允许注销、序列错误、临界区与异常策略。
		inline_callback,
		// from_blocking_callback：阻塞会合，以 blocking_wait_policy 替代背压队列与临界区。
		blocking_callback,
	};

	template <policy_profile Profile, class T>
	inline constexpr bool is_policy_allowed_v = []() consteval {
		if constexpr (Profile == policy_profile::buffered_callback)
		{
			return is_backpressure_policy_v<T>
				|| is_unregister_policy_v<T>
				|| is_stream_error_policy_v<T>
				|| is_error_types_policy_v<T>
				|| is_item_error_types_policy_v<T>
				|| is_exception_policy_v<T>
				|| is_critical_section_policy_v<T>;
		}
		else if constexpr (Profile == policy_profile::inline_callback)
		{
			return is_unregister_policy_v<T>
				|| is_error_types_policy_v<T>
				|| is_exception_policy_v<T>
				|| is_critical_section_policy_v<T>;
		}
		else
		{
			return is_unregister_policy_v<T>
				|| is_stream_error_policy_v<T>
				|| is_error_types_policy_v<T>
				|| is_exception_policy_v<T>
				|| is_blocking_wait_policy_tag_v<T>;
		}
	}();

	template <class T>
	inline constexpr bool is_known_sequence_policy_v = is_policy_allowed_v<policy_profile::buffered_callback, T>;

	template <class T>
	struct error_list_from_tag;

	template <class... Es>
	struct error_list_from_tag<error_types<Es...>>
	{
		using type = unique_type_list_t<Es...>;
	};

	template <class... Es>
	struct error_list_from_tag<item_error_types<Es...>>
	{
		using type = unique_type_list_t<Es...>;
	};

	struct missing_critical_section_policy {};
	struct missing_blocking_wait_policy {};

	template <
		class Backpressure,
		class Unregister,
		class StreamError,
		class ErrorTag,
		class ItemErrorTag,
		class ResourcePolicy,
		class ExceptionPolicy>
	struct sequence_policy_set
	{
		using backpressure_t = Backpressure;
		using unregister_t = Unregister;
		using stream_error_t = StreamError;
		using error_list_t = typename error_list_from_tag<ErrorTag>::type;
		using item_error_list_t = typename error_list_from_tag<ItemErrorTag>::type;
		using resource_policy_t = ResourcePolicy;
		using cs_policy_t = ResourcePolicy;
		using wait_tag_t = ResourcePolicy;
		using exception_policy_t = ExceptionPolicy;

		static constexpr bool has_exception_handling = ExceptionPolicy::enabled;
		static constexpr bool is_drain_then_error = ::std::is_same_v<StreamError, stream_error::drain_then_error>;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Backpressure backpressure{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Unregister unregister{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS ResourcePolicy resource_policy{};
	};

	template <template <class> class Pred, class Default, class... Ts>
	struct find_policy_type
	{
		static constexpr ::std::size_t count = (0 + ... + (Pred<Ts>::value ? 1 : 0));
		static_assert(count <= 1, "Duplicate policy of the same category supplied to sequence source");

		template <class... Us>
		struct pick { using type = Default; };

		template <class Head, class... Tail>
		struct pick<Head, Tail...>
		{
			using type = ::std::conditional_t<Pred<Head>::value, Head, typename pick<Tail...>::type>;
		};

		using type = typename pick<Ts...>::type;
	};

	template <template <class> class Pred, class Default>
	constexpr auto extract_policy_value() noexcept -> Default
	{
		return Default{};
	}

	template <template <class> class Pred, class Default, class Head, class... Tail>
	constexpr decltype(auto) extract_policy_value(Head&& head, Tail&&... tail) noexcept
	{
		if constexpr (Pred<::std::remove_cvref_t<Head>>::value)
		{
			return ::std::forward<Head>(head);
		}
		else
		{
			return extract_policy_value<Pred, Default>(::std::forward<Tail>(tail)...);
		}
	}

	template <policy_profile Profile = policy_profile::buffered_callback, class... Policies>
	[[nodiscard]] constexpr auto make_policy_set(Policies&&... policies)
	{
		static_assert((... && is_policy_allowed_v<Profile, ::std::remove_cvref_t<Policies>>),
			"Unrecognized or disallowed policy passed to sequence source");

		using unreg_t = typename find_policy_type<is_unregister_policy, unregister_mode::sync_fenced, ::std::remove_cvref_t<Policies>...>::type;
		using serr_t = typename find_policy_type<is_stream_error_policy, stream_error::drain_then_error, ::std::remove_cvref_t<Policies>...>::type;
		using err_t = typename find_policy_type<is_error_types_policy, error_types<>, ::std::remove_cvref_t<Policies>...>::type;
		using ierr_t = typename find_policy_type<is_item_error_types_policy, item_error_types<>, ::std::remove_cvref_t<Policies>...>::type;
		using exc_t = typename find_policy_type<is_exception_policy, no_exception_policy, ::std::remove_cvref_t<Policies>...>::type;

		if constexpr (Profile == policy_profile::blocking_callback)
		{
			using wp_t = typename find_policy_type<is_blocking_wait_policy_tag, missing_blocking_wait_policy, ::std::remove_cvref_t<Policies>...>::type;
			static_assert(!::std::is_same_v<wp_t, missing_blocking_wait_policy>,
				"from_blocking_callback requires an explicit blocking wait policy: pass with_blocking_wait(...) "
				"or include <nagisa/concurrency/sequence/std_support.h> and pass with_std_blocking_wait()");

			using set_t = sequence_policy_set<empty_t, unreg_t, serr_t, err_t, item_error_types<>, wp_t, exc_t>;
			return set_t{
				.backpressure    = {},
				.unregister      = extract_policy_value<is_unregister_policy, unreg_t>(::std::forward<Policies>(policies)...),
				.resource_policy = extract_policy_value<is_blocking_wait_policy_tag, wp_t>(::std::forward<Policies>(policies)...),
			};
		}
		else
		{
			using bp_default_t = ::std::conditional_t<
				Profile == policy_profile::buffered_callback,
				backpressure::drop_when_busy,
				empty_t>;
			using bp_t = typename find_policy_type<is_backpressure_policy, bp_default_t, ::std::remove_cvref_t<Policies>...>::type;
			using cs_t = typename find_policy_type<is_critical_section_policy, missing_critical_section_policy, ::std::remove_cvref_t<Policies>...>::type;
			static_assert(!::std::is_same_v<cs_t, missing_critical_section_policy>,
				"Sequence source requires an explicit critical section policy: pass with_critical_section(...) "
				"or include <nagisa/concurrency/sequence/std_support.h> and pass with_std_mutex()");

			using set_t = sequence_policy_set<bp_t, unreg_t, serr_t, err_t, ierr_t, cs_t, exc_t>;
			return set_t{
				.backpressure    = extract_policy_value<is_backpressure_policy, bp_t>(::std::forward<Policies>(policies)...),
				.unregister      = extract_policy_value<is_unregister_policy, unreg_t>(::std::forward<Policies>(policies)...),
				.resource_policy = extract_policy_value<is_critical_section_policy, cs_t>(::std::forward<Policies>(policies)...),
			};
		}
	}

	// sync_fenced_offload 调度器的严格零开销编译期约束：
	// - schedule(sched) 必须为 noexcept
	// - connect(schedule(sched), Rcvr) 必须为 noexcept
	// - 在 ::stdexec::env<>（不可取消环境）下仅以 set_value_t() 完成（不可取消且不失败）
	template <class Sched, class Rcvr>
	concept valid_offload_scheduler_for =
		::stdexec::scheduler<Sched>
		&& requires(Sched& s, Rcvr r)
		{
			{ ::stdexec::schedule(s) } noexcept;
			{ ::stdexec::connect(::stdexec::schedule(s), ::std::move(r)) } noexcept;
		}
		&& ::std::is_same_v<
			::stdexec::completion_signatures_of_t<::stdexec::schedule_result_t<Sched>, ::stdexec::env<>>,
			::stdexec::completion_signatures<::stdexec::set_value_t()>>;
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

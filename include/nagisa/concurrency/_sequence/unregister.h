#pragma once

// 外部回调源共享注销控制器（unregister_controller）：
// 由 from_callback / from_inline_callback / from_blocking_callback 三者共同复用，
// 将外部回调 API 的注册重入保护（_in_register）与 4 种注销围栏策略
// （sync_fenced / sync_fenced_offload / async_fenced / shared_unfenced）沉淀为一份零开销实现。
//
// 职责边界：
//   - 锁内仅调用 decide_locked() 计算 drain_hook_action 枚举，绝不持锁执行用户代码；
//   - 锁外调用 run_unlocked(op, act) 执行同步注销、卸载调度或发起异步围栏；
//   - 异步/卸载完成后，由控制器负责销毁 _unreg_op、置 _done = true，并在未持有 draining 时
//     回调 op.on_unreg_resume() 恢复排空循环。

#include "./push_core.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	template <class T>
	struct is_sync_fenced_offload : ::std::false_type {};

	template <class Sched, offload_when When>
	struct is_sync_fenced_offload<unregister_mode::sync_fenced_offload<Sched, When>> : ::std::true_type {};

	template <class T>
	inline constexpr bool is_sync_fenced_offload_v = is_sync_fenced_offload<T>::value;

	template <class T>
	inline constexpr bool is_sync_fenced_v = ::std::is_same_v<T, unregister_mode::sync_fenced>;

	template <class T>
	inline constexpr bool is_async_fenced_v = ::std::is_same_v<T, unregister_mode::async_fenced>;

	// 同步注销句柄兼容三种形态：void（无注销）、可调用对象（先调用再析构）与非可调用 RAII 守卫（仅析构）。
	template <class Handle>
	inline constexpr bool is_nothrow_sync_unregister_v = []() consteval {
		if constexpr (::std::is_void_v<Handle>)
			return true;
		else if constexpr (::std::invocable<Handle&>)
			return ::std::is_nothrow_invocable_v<Handle&>;
		else if constexpr (::std::invocable<Handle&&>)
			return ::std::is_nothrow_invocable_v<Handle&&>;
		else
			return true;
	}();

	template <class Handle>
	auto invoke_and_destroy_sync_unreg(storage_slot<Handle>& slot)
		noexcept(is_nothrow_sync_unregister_v<Handle>) -> void
	{
		if constexpr (!::std::is_void_v<Handle>)
		{
			// RAII 析构守卫：即便注销调用在 catch_exceptions 模式下抛异常，也必须销毁存储槽，避免泄漏。
			struct destroy_guard
			{
				storage_slot<Handle>* s;
				~destroy_guard() noexcept { s->destroy(); }
			} guard{ &slot };

			if constexpr (::std::invocable<Handle&>)
				::std::invoke(slot.get());
			else if constexpr (::std::invocable<Handle&&>)
				::std::invoke(::std::move(slot.get()));
		}
	}

	template <class Handle, class DoneFn>
	struct async_unreg_dispatch
	{
		static constexpr bool is_sender = (!::std::is_void_v<Handle>) && ::stdexec::sender<Handle>;
		static constexpr bool is_sender_factory = (!::std::is_void_v<Handle>) && !is_sender
			&& requires(Handle& h) { { h() } -> ::stdexec::sender; };
		static constexpr bool is_callback = (!::std::is_void_v<Handle>) && !is_sender && !is_sender_factory
			&& ::std::invocable<Handle&, DoneFn>;
	};

	// 卸载调度接收器：必须返回不可取消的 ::stdexec::env<>，绝不可转发下游接收器的 stop_token。
	// 若关闭由 token_stop 触发时转发了已取消令牌，schedule(sched) 会直接在回调线程短路取消，
	// 导致注销卸载失败或在回调线程内自死锁。
	template <class Op, class Controller>
	struct offload_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		Op* _op;
		Controller* _ctrl;

		auto set_value() && noexcept -> void
		{
			auto* op = _op;
			auto* ctrl = _ctrl;
			ctrl->on_offload_ready(*op);
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	template <class Op, class Controller>
	struct async_unreg_done_fn
	{
		Op* _op;
		Controller* _ctrl;

		auto operator()() const noexcept -> void
		{
			_ctrl->on_async_done(*_op);
		}
	};

	template <class Op, class Controller>
	struct async_unreg_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		Op* _op;
		Controller* _ctrl;

		auto set_value() && noexcept -> void
		{
			auto* op = _op;
			auto* ctrl = _ctrl;
			ctrl->on_async_sender_done(*op);
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	// 按注销策略选择内联 _unreg_op 存储类型：不需要调度/异步 sender 时退化为空对象 empty_t（零尺寸）。
	template <class Op, class Controller, class UnregPolicy, class UnregHandle>
	struct unreg_op_selector
	{
		using type = empty_t;
	};

	template <class Op, class Controller, class Sched, offload_when When, class UnregHandle>
	struct unreg_op_selector<Op, Controller, unregister_mode::sync_fenced_offload<Sched, When>, UnregHandle>
	{
		using rcvr_t = offload_receiver<Op, Controller>;
		static_assert(valid_offload_scheduler_for<Sched, rcvr_t>,
			"sync_fenced_offload requires a zero-overhead scheduler with noexcept schedule()/connect() "
			"and set_value_t()-only completion under stdexec::env<>");
		using type = storage_slot<::stdexec::connect_result_t<::stdexec::schedule_result_t<Sched>, rcvr_t>>;
	};

	template <class Op, class Controller, class UnregHandle>
		requires (!::std::is_void_v<UnregHandle>)
	struct unreg_op_selector<Op, Controller, unregister_mode::async_fenced, UnregHandle>
	{
		using done_fn_t = async_unreg_done_fn<Op, Controller>;
		using rcvr_t = async_unreg_receiver<Op, Controller>;
		using disp = async_unreg_dispatch<UnregHandle, done_fn_t>;

		static auto deduce_type()
		{
			if constexpr (disp::is_sender)
			{
				static_assert(
					::std::is_same_v<
						::stdexec::completion_signatures_of_t<UnregHandle, ::stdexec::env<>>,
						::stdexec::completion_signatures<::stdexec::set_value_t()>>,
					"async_fenced unregister sender must complete only with set_value_t() under stdexec::env<>");
				static_assert(
					noexcept(::stdexec::connect(::std::declval<UnregHandle>(), ::std::declval<rcvr_t>())),
					"async_fenced unregister sender connect() must be noexcept");
				return ::std::type_identity<storage_slot<::stdexec::connect_result_t<UnregHandle, rcvr_t>>>{};
			}
			else if constexpr (disp::is_sender_factory)
			{
				using snd_t = ::std::invoke_result_t<UnregHandle&>;
				static_assert(noexcept(::std::declval<UnregHandle&>()()),
					"async_fenced unregister sender factory must be noexcept");
				static_assert(
					::std::is_same_v<
						::stdexec::completion_signatures_of_t<snd_t, ::stdexec::env<>>,
						::stdexec::completion_signatures<::stdexec::set_value_t()>>,
					"async_fenced unregister sender must complete only with set_value_t() under stdexec::env<>");
				static_assert(
					noexcept(::stdexec::connect(::std::declval<snd_t>(), ::std::declval<rcvr_t>())),
					"async_fenced unregister sender connect() must be noexcept");
				return ::std::type_identity<storage_slot<::stdexec::connect_result_t<snd_t, rcvr_t>>>{};
			}
			else
			{
				static_assert(disp::is_callback,
					"async_fenced registrar must return an unregister sender, sender factory, or callable(done_fn)");
				static_assert(
					::std::is_nothrow_invocable_v<UnregHandle&, done_fn_t>,
					"async_fenced begin_unregister(done_fn) must be noexcept");
				return ::std::type_identity<empty_t>{};
			}
		}

		using type = typename decltype(deduce_type())::type;
	};

	// 共享注销生命周期控制器：
	// Op 需提供：
	//   - `with_lock(Fn&&)`
	//   - `drain_state()` -> `push_drain_state<...>&`
	//   - `on_unreg_resume() noexcept`（由卸载/异步注销完成回调在抢占 draining 后触发，恢复排空循环）
	template <class Op, class UnregPolicy, class UnregHandle, class ExceptionPolicy>
	class unregister_controller
	{
		using offload_rcvr_t = offload_receiver<Op, unregister_controller>;
		using async_done_t = async_unreg_done_fn<Op, unregister_controller>;
		using async_rcvr_t = async_unreg_receiver<Op, unregister_controller>;
		using unreg_op_storage_t = typename unreg_op_selector<Op, unregister_controller, UnregPolicy, UnregHandle>::type;

		friend offload_rcvr_t;
		friend async_done_t;
		friend async_rcvr_t;

	public:
		constexpr explicit unregister_controller(UnregPolicy policy)
			noexcept(::std::is_nothrow_move_constructible_v<UnregPolicy>)
			: _policy(::std::move(policy))
		{}

		unregister_controller(unregister_controller&&) = delete;
		unregister_controller(unregister_controller const&) = delete;
		auto operator=(unregister_controller&&) -> unregister_controller& = delete;
		auto operator=(unregister_controller const&) -> unregister_controller& = delete;

		~unregister_controller() noexcept
		{
			if constexpr (!::std::is_void_v<UnregHandle>)
			{
				if (_has_handle)
					_handle.destroy();
			}
		}

		[[nodiscard]] auto in_register() const noexcept -> bool { return _in_register; }

		auto begin_register() noexcept -> void { _in_register = true; }

		auto abort_before_register_locked() noexcept -> void
		{
			_in_register = false;
			_done = true;
		}

		auto finish_register_ok_locked() noexcept -> void
		{
			if constexpr (::std::is_void_v<UnregHandle>)
				_done = true;
			else
				_has_handle = true;
			_in_register = false;
		}

		auto finish_register_err_locked() noexcept -> void
		{
			_in_register = false;
			_done = true;
		}

		// 在锁外调用 registrar 并原地构造注销句柄；若启用 catch_exceptions 且抛异常则调用 on_error。
		template <class RegCall, class OnError>
		auto invoke_registrar(RegCall&& reg_call, OnError&& on_error) noexcept -> bool
		{
			return ExceptionPolicy::guard_bool(
				[&]() noexcept(::std::is_nothrow_invocable_v<RegCall&>) {
					if constexpr (::std::is_void_v<UnregHandle>)
						::std::invoke(reg_call);
					else
						_handle.construct_from(reg_call);
				},
				::std::forward<OnError>(on_error));
		}

		// 锁内决策：判断当前应挂起、执行哪类锁外清理，还是已满足围栏可直接终结。
		template <bool IsShared>
		auto decide_locked(bool from_callback, bool from_stop_cb) noexcept -> drain_hook_action
		{
			if (_in_register)
				return drain_hook_action::park;

			if (!_started && !_done)
			{
				_started = true;
				if constexpr (::std::is_void_v<UnregHandle>)
				{
					_done = true;
					return drain_hook_action::ready_to_finalize;
				}
				else if constexpr (is_sync_fenced_v<UnregPolicy> || IsShared)
				{
					return drain_hook_action::run_sync_cleanup;
				}
				else if constexpr (is_sync_fenced_offload_v<UnregPolicy>)
				{
					bool const need_offload =
						(UnregPolicy::when == offload_when::always) || from_callback || from_stop_cb;
					return need_offload
						? drain_hook_action::run_offload_cleanup
						: drain_hook_action::run_sync_cleanup;
				}
				else if constexpr (is_async_fenced_v<UnregPolicy>)
				{
					return drain_hook_action::run_async_cleanup;
				}
			}

			return _done ? drain_hook_action::ready_to_finalize : drain_hook_action::park;
		}

		// 锁外执行清理动作（调用方持有 draining == true）。
		// 返回 true 表示注销已同步完成、可继续排空循环；返回 false 表示已释放 draining 挂起等待异步完成。
		auto run_unlocked(Op& op, drain_hook_action act) noexcept -> bool
		{
			if (act == drain_hook_action::run_sync_cleanup)
			{
				invoke_sync_once(op);
				op.with_lock([this]() noexcept { _done = true; });
				return true;
			}

			if constexpr (is_sync_fenced_offload_v<UnregPolicy>)
			{
				if (act == drain_hook_action::run_offload_cleanup)
				{
					_unreg_op.construct_from([&]() noexcept {
						return ::stdexec::connect(
							::stdexec::schedule(_policy.scheduler),
							offload_rcvr_t{ &op, this });
					});
					::stdexec::start(_unreg_op.get());
					return park_unless_done(op);
				}
			}

			if constexpr (is_async_fenced_v<UnregPolicy> && !::std::is_void_v<UnregHandle>)
			{
				if (act == drain_hook_action::run_async_cleanup)
				{
					using disp = async_unreg_dispatch<UnregHandle, async_done_t>;
					if constexpr (disp::is_sender)
					{
						_unreg_op.construct_from([&]() noexcept {
							return ::stdexec::connect(::std::move(_handle.get()), async_rcvr_t{ &op, this });
						});
						destroy_handle_now();
						::stdexec::start(_unreg_op.get());
					}
					else if constexpr (disp::is_sender_factory)
					{
						_unreg_op.construct_from([&]() noexcept {
							return ::stdexec::connect(::std::invoke(_handle.get()), async_rcvr_t{ &op, this });
						});
						destroy_handle_now();
						::stdexec::start(_unreg_op.get());
					}
					else
					{
						// 回调风格：调用期间保持 draining == true，即使 done_fn 同步触发也不会在析构前终结。
						::std::invoke(_handle.get(), async_done_t{ &op, this });
						destroy_handle_now();
					}
					return park_unless_done(op);
				}
			}

			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "Unreachable unregister hook action");
			::std::unreachable();
		}

	private:
		auto destroy_handle_now() noexcept -> void
		{
			if constexpr (!::std::is_void_v<UnregHandle>)
			{
				if (_has_handle)
				{
					_has_handle = false;
					_handle.destroy();
				}
			}
		}

		auto invoke_sync_once(Op& op) noexcept -> void
		{
			if constexpr (!::std::is_void_v<UnregHandle>)
			{
				if (_has_handle)
				{
					_has_handle = false;
					ExceptionPolicy::guard_void(
						[this]() noexcept(is_nothrow_sync_unregister_v<UnregHandle>) {
							invoke_and_destroy_sync_unreg(_handle);
						},
						[&op](auto&& err) noexcept {
							op.with_lock([&]() noexcept {
								op.drain_state().record_internal_error(::std::forward<decltype(err)>(err));
							});
						});
				}
			}
		}

		auto park_unless_done(Op& op) noexcept -> bool
		{
			return op.with_lock([&]() noexcept -> bool {
				if (_done)
					return true;
				op.drain_state().draining = false;
				return false;
			});
		}

		auto on_offload_ready(Op& op) noexcept -> void
		{
			if constexpr (is_sync_fenced_offload_v<UnregPolicy>)
			{
				_unreg_op.destroy();
				invoke_sync_once(op);
				complete_async_and_resume(op);
			}
		}

		auto on_async_sender_done(Op& op) noexcept -> void
		{
			if constexpr (is_async_fenced_v<UnregPolicy> && !::std::is_void_v<UnregHandle>)
			{
				using disp = async_unreg_dispatch<UnregHandle, async_done_t>;
				if constexpr (disp::is_sender || disp::is_sender_factory)
					_unreg_op.destroy();
				on_async_done(op);
			}
		}

		auto on_async_done(Op& op) noexcept -> void
		{
			complete_async_and_resume(op);
		}

		auto complete_async_and_resume(Op& op) noexcept -> void
		{
			bool const enter = op.with_lock([&]() noexcept -> bool {
				_done = true;
				if (op.drain_state().draining)
					return false;
				op.drain_state().draining = true;
				return true;
			});
			if (enter)
				op.on_unreg_resume();
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS UnregPolicy _policy;
		bool _in_register{ false };
		bool _has_handle{ false };
		bool _started{ false };
		bool _done{ false };
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS storage_slot<UnregHandle> _handle{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS unreg_op_storage_t _unreg_op{};
	};
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

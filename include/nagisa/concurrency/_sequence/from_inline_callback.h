#pragma once

// 整体设计思路（为什么将 from_inline_callback 独立于 from_callback 与 from_blocking_callback）：
//   - from_callback 需持有值缓冲队列，无法零拷贝传递回调栈上的借用视图（std::span / T const&）；
//   - from_blocking_callback 需阻塞回调线程，不可用于 ISR 或单线程事件循环；
//   - 本组件面向"零中间缓冲 + 不可阻塞回调线程（含 ISR）+ 下游必同步完成"场景，直接在回调栈帧上
//     构造并执行 borrowed_item_sender -> next_op，做到零缓冲、零堆分配、ISR 兼容。
//   - 若并发回调在当前 next_op 尚未退出时重入，直接返回 emit_status::dropped 守住单槽不变量；
//     若下游违规异步完成，则由 NAGISA_CONCURRENCY_SEQUENCE_ASSERT 暴露生命周期违约。
//   - 生命周期与注销围栏全部委托给共享的 unregister_controller、stop_callback_slot 与
//     unregister_storage_traits，本文件仅专注同步直通发射路径，零机械重复代码。

#include "./environment.h"
#include "./unregister.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	template <class Registrar, class PolicySet, class... ItemTs>
	class inline_callback_sender
	{
	public:
		using sender_concept = ::exec::sequence_sender_tag;
		using unregister_t = typename PolicySet::unregister_t;
		using error_list_t = typename PolicySet::error_list_t;
		using cs_policy_t = typename PolicySet::cs_policy_t;
		using exception_policy_t = typename PolicySet::exception_policy_t;
		using cs_t = typename cs_policy_t::type;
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
	struct inline_callback_sender<Registrar, PolicySet, ItemTs...>::emitter_handle
	{
		using traits_t = unregister_storage_traits<unregister_t, cs_policy_t, Op>;
		using handle_t = typename traits_t::handle_type;

		handle_t _target{};

		template <class... Args>
			requires (sizeof...(Args) == sizeof...(ItemTs))
				&& ::std::constructible_from<::std::tuple<ItemTs...>, Args&&...>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto emit(Args&&... args) const noexcept -> emit_status
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				return Op::emit_from_handle(_target, ::std::forward<Args>(args)...);
			}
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
	class inline_callback_sender<Registrar, PolicySet, ItemTs...>::op_state
	{
	public:
		using operation_state_concept = ::stdexec::operation_state_t;
		using traits_t = unregister_storage_traits<unregister_t, cs_policy_t, op_state>;
		using storage_t = typename traits_t::storage_type;
		using handle_t = typename traits_t::handle_type;
		using emitter_t = emitter_handle<op_state>;
		using unreg_handle_t = ::std::invoke_result_t<Registrar&, emitter_t>;
		using unreg_ctrl_t = unregister_controller<op_state, unregister_t, unreg_handle_t, exception_policy_t>;
		using stop_slot_t = stop_callback_slot<Rcvr, op_state>;

		friend unreg_ctrl_t;
		friend typename stop_slot_t::callback_fn;

		struct next_receiver
		{
			using receiver_concept = ::stdexec::receiver_t;

			op_state* _op;

			auto set_value() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁 _next_op 内部的 *this 之前先拷贝指针
				op->_next_op.destroy();
				op->_sync_completed = true;
				op->with_lock([op]() noexcept {
					op->_state.next_op_active = false;
				});
			}

			auto set_stopped() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁 _next_op 内部的 *this 之前先拷贝指针
				op->_next_op.destroy();
				op->_sync_completed = true;
				op->with_lock([op]() noexcept {
					op->_state.next_op_active = false;
					op->_state.record_downstream_break();
				});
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
				&& ::std::is_nothrow_constructible_v<storage_t, cs_policy_t&&, op_state*>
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
						if (_state.draining || _state.next_op_active)
							return false;
						_state.draining = true;
						return true;
					});
					if (enter)
						shutdown_drain(/*from_callback=*/false, /*from_stop_cb=*/false);
				});

			if (!reg_ok)
				return;

			bool const enter = with_lock([this]() noexcept -> bool {
				_unreg.finish_register_ok_locked();
				if (_state.draining || _state.next_op_active || _state.term == term_kind::none)
					return false;
				_state.draining = true;
				return true;
			});

			if (enter)
				shutdown_drain(/*from_callback=*/false, /*from_stop_cb=*/false);
		}

		// 统一回调入口：使用 FORCEINLINE + FLATTEN 将 ISR 热路径展平进调用方段，避免依赖 IRAM_ATTR。
		template <class... Args>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		static auto emit_from_handle(handle_t const& target, Args&&... args) noexcept -> emit_status
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				// 设计说明（锁内决策 + 锁外执行）：
				// call_in_critical_section 为作用域式临界区，绝不能在持锁期间调用用户回调
				// （set_next / connect / start / unregister / set_*）。因此先在锁内计算
				// claim_res 枚举决定后续分支，退出临界区后再执行具体动作。
				enum class claim_res : ::std::uint8_t
				{
					closed,   // 序列已进入终态或控制块已解绑，直接返回 emit_status::closed
					busy,     // 当前已有活跃 next_op 或正在关闭，避免重入并直接丢弃（emit_status::dropped）
					stop_now, // 首次检测到 stop_token 已触发，由当前线程接管关闭排空并返回 closed
					claimed,  // 成功抢占唯一 next_op 槽位，退出临界区后在当前栈帧上同步启动 next_op
				};

				struct lock_res
				{
					op_state* op{ nullptr };
					claim_res res{ claim_res::closed };
				};

				[[maybe_unused]] auto pin = traits_t::pin(target);

				auto const lr = traits_t::lock_from_handle(
					target,
					lock_fn(),
					[](op_state& op) noexcept -> lock_res {
						if (op._state.term != term_kind::none)
							return { nullptr, claim_res::closed };
						if (op._state.next_op_active || op._state.draining)
							return { nullptr, claim_res::busy };
						if (stop_slot_t::stop_requested(op._rcvr))
						{
							op._state.record_token_stop();
							op._state.draining = true;
							return { &op, claim_res::stop_now };
						}
						op._state.next_op_active = true;
						op._state.draining = true;
						return { &op, claim_res::claimed };
					},
					[]() noexcept -> lock_res {
						return { nullptr, claim_res::closed };
					});

				if (lr.res == claim_res::closed)
					return emit_status::closed;
				if (lr.res == claim_res::busy)
					return emit_status::dropped;
				if (lr.res == claim_res::stop_now)
				{
					lr.op->shutdown_drain(/*from_callback=*/true, /*from_stop_cb=*/false);
					return emit_status::closed;
				}

				auto* op = lr.op;
				op->_sync_completed = false;
				if constexpr (sizeof...(ItemTs) == 0)
					op->launch_inline_unlocked(item_sender_t{});
				else
					op->launch_inline_unlocked(item_sender_t{ ::std::tuple<ItemTs...>{ ::std::forward<Args>(args)... } });

				bool const need_shutdown = op->with_lock([op]() noexcept -> bool {
					if (op->_state.term != term_kind::none)
						return true;
					op->_state.draining = false;
					return false;
				});

				if (need_shutdown)
					op->shutdown_drain(/*from_callback=*/true, /*from_stop_cb=*/false);

				return emit_status::accepted;
			}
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
				owner->shutdown_drain(/*from_callback=*/true, /*from_stop_cb=*/false);
		}

		template <class E>
		static auto set_error_from_handle(handle_t const& target, E&& err)
			noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<E>, E&&>) -> void
		{
			[[maybe_unused]] auto pin = traits_t::pin(target);
			op_state* owner = traits_t::lock_from_handle(
				target,
				lock_fn(),
				[&](op_state& op) noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<E>, E&&>) -> op_state* {
					if (!op._state.record_upstream_error(::std::forward<E>(err)))
						return nullptr;
					if (op._state.draining || op._state.next_op_active || op._unreg.in_register())
						return nullptr;
					op._state.draining = true;
					return &op;
				},
				[]() noexcept -> op_state* { return nullptr; });

			if (owner)
				owner->shutdown_drain(/*from_callback=*/true, /*from_stop_cb=*/false);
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
			return [](cs_t& cs, auto&& body) noexcept(
				noexcept(call_in_critical_section(cs, ::std::forward<decltype(body)>(body)))) -> decltype(auto) {
				return call_in_critical_section(cs, ::std::forward<decltype(body)>(body));
			};
		}

		template <class Fn>
		auto with_lock(Fn&& fn) noexcept(noexcept(call_in_critical_section(::std::declval<cs_t&>(), ::std::forward<Fn>(fn))))
			-> decltype(auto)
		{
			return call_in_critical_section(_storage.resource(), ::std::forward<Fn>(fn));
		}

		auto on_stop_requested() noexcept -> void
		{
			bool const enter = with_lock([this]() noexcept -> bool {
				if (_state.terminal_claimed)
					return false;
				_state.record_token_stop();
				if (_state.draining || _state.next_op_active || _unreg.in_register())
					return false;
				_state.draining = true;
				return true;
			});

			if (enter)
				shutdown_drain(/*from_callback=*/false, /*from_stop_cb=*/true);
		}

		auto on_unreg_resume() noexcept -> void
		{
			shutdown_drain(/*from_callback=*/false, /*from_stop_cb=*/false);
		}

		auto launch_inline_unlocked(item_sender_t&& item_sender) noexcept -> void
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
					with_lock([&]() noexcept {
						_state.next_op_active = false;
						_state.record_internal_error(::std::forward<decltype(err)>(err));
					});
				});

			if (constructed)
			{
				::stdexec::start(_next_op.get());
				// 方案 3a 严格不变量：next_op 必须在 start() 返回前同步完成
				NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_sync_completed && "from_inline_callback requires synchronous next_op completion before start() returns");
			}
		}

		// 关闭排空状态机：通过共享 unregister_controller 完成锁内决策 -> 锁外执行注销围栏 -> 终态收尾。
		// 前置条件：调用方持有 _state.draining == true 且 _state.term != none。
		auto shutdown_drain(bool from_callback, bool from_stop_cb) noexcept -> void
		{
			struct decision_t
			{
				drain_hook_action act{ drain_hook_action::park };
				term_kind final_term{ term_kind::none };
			};

			while (true)
			{
				auto const dec = with_lock([&]() noexcept -> decision_t {
					if (_state.next_op_active || _unreg.in_register())
					{
						_state.draining = false;
						return { drain_hook_action::park, term_kind::none };
					}

					// shared_unfenced 模式下先在锁内将控制块与 op_state 解绑，再走注销控制器。
					traits_t::detach_locked(_storage);
					auto const act = _unreg.template decide_locked<traits_t::is_shared>(from_callback, from_stop_cb);
					if (act == drain_hook_action::park)
					{
						_state.draining = false;
						return { drain_hook_action::park, term_kind::none };
					}
					if (act != drain_hook_action::ready_to_finalize)
						return { act, term_kind::none };

					if (_state.terminal_claimed)
					{
						_state.draining = false;
						return { drain_hook_action::park, term_kind::none };
					}
					_state.terminal_claimed = true;
					_state.draining = false;
					return { drain_hook_action::ready_to_finalize, _state.term };
				});

				if (dec.act == drain_hook_action::park)
					return;

				if (dec.act == drain_hook_action::ready_to_finalize)
				{
					finalize_sequence_terminal(_stop_slot, _rcvr, _state, dec.final_term);
					return;
				}

				if (!_unreg.run_unlocked(*this, dec.act))
					return;
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Registrar _registrar;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS storage_t _storage;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS unreg_ctrl_t _unreg;

		push_drain_state<full_error_list_type> _state{};
		bool _sync_completed{ false };

		storage_slot<next_op_t> _next_op{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS stop_slot_t _stop_slot{};
	};

	template <class... ItemTs, class Registrar, class... Policies>
	[[nodiscard]] constexpr auto from_inline_callback(Registrar&& registrar, Policies&&... policies)
	{
		auto pol = make_policy_set<policy_profile::inline_callback>(::std::forward<Policies>(policies)...);
		using sender_t = inline_callback_sender<::std::remove_cvref_t<Registrar>, decltype(pol), ItemTs...>;
		return sender_t{ ::std::forward<Registrar>(registrar), ::std::move(pol) };
	}
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

#pragma once

#include "./unregister.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// from_callback：单订阅者推送回调 sequence_sender 数据源。
	//
	// 与 push_core.h 的职责划分：
	//   - push_sequence_engine 负责“单活跃 next_op 串行化、O(1) 排空循环、终态优先级格与 stop_cb 收尾”；
	//   - 本类只负责外部回调 API 的“注册 -> 重入保护 -> 4 种注销围栏策略”生命周期管理。
	//
	// 关键设计取舍：
	//   - 固定 op_state（零堆）与 shared_unfenced（shared_ptr 控制块）统一走 unregister_storage_traits，
	//     状态机代码仅维护一份，零堆路径编译后零额外开销；
	//   - emitter_handle 的 noexcept 推导只依赖已完整的 sender 类型，不触碰尚未完整的 op_state；
	//   - _in_register 标志保护 start() 期间的同步回调重入：注册过程中即使回调立刻触发 set_done()
	//     或下游中断，也必须推迟到 _registrar 返回并构造完 _unreg_handle 之后才允许发起注销与终结。

	template <class PolicySet, class Registrar, class... ItemTs>
	class from_callback_sender
	{
	public:
		using sender_concept = ::exec::sequence_sender_tag;

		using backpressure_t = typename PolicySet::backpressure_t;
		using unregister_t = typename PolicySet::unregister_t;
		using error_list_t = typename PolicySet::error_list_t;
		using item_error_list_t = typename PolicySet::item_error_list_t;
		using cs_policy_t = typename PolicySet::cs_policy_t;
		using cs_type = typename cs_policy_t::type;
		using exception_policy_t = typename PolicySet::exception_policy_t;

		static constexpr bool has_exception_handling = PolicySet::has_exception_handling;
		static constexpr bool is_drain_then_error = PolicySet::is_drain_then_error;

		using item_sender_t = value_item_sender<item_error_list_t, ItemTs...>;
		using item_payload_type = item_payload_t<item_error_list_t, ItemTs...>;
		using queue_t = queue_for_t<item_payload_type, backpressure_t>;
		using full_error_list_t_ = full_error_list_t<exception_policy_t, error_list_t>;

		static constexpr bool is_void_item = ::std::is_void_v<item_payload_type>;
		static constexpr bool has_item_errors = !::std::is_same_v<item_error_list_t, type_list<>>;

		// 以下 noexcept 辅助函数刻意放在 sender 层而非 op_state 内：
		// 计算 unreg_handle_t = invoke_result_t<Registrar&, emitter_handle<op_state>> 时 op_state 尚不完整，
		// 若 emitter_handle 的 noexcept 子句触碰 op_state 成员会触发不完整类型硬错误。
		template <class... Args>
		static constexpr auto is_nothrow_value_payload() noexcept -> bool
		{
			if constexpr (!has_item_errors)
			{
				if constexpr (sizeof...(ItemTs) == 0)
					return true;
				else if constexpr (sizeof...(ItemTs) == 1)
					return ::std::is_nothrow_constructible_v<item_payload_type, Args&&...>;
				else
					return ::std::is_nothrow_constructible_v<::std::tuple<ItemTs...>, Args&&...>;
			}
			else
			{
				using box_t = value_box_t<ItemTs...>;
				if constexpr (sizeof...(ItemTs) == 0)
					return true;
				else
					return ::std::is_nothrow_constructible_v<box_t, Args&&...>;
			}
		}

		template <class... Args>
		static constexpr auto make_value_payload(Args&&... args)
			noexcept(is_nothrow_value_payload<Args...>())
		{
			if constexpr (!has_item_errors)
			{
				if constexpr (sizeof...(ItemTs) == 0)
				{
					static_assert(sizeof...(Args) == 0, "void sequence source expects 0 arguments to try_emit()");
					return;
				}
				else if constexpr (sizeof...(ItemTs) == 1)
				{
					return item_payload_type(::std::forward<Args>(args)...);
				}
				else
				{
					return ::std::tuple<ItemTs...>(::std::forward<Args>(args)...);
				}
			}
			else
			{
				using box_t = value_box_t<ItemTs...>;
				if constexpr (sizeof...(ItemTs) == 0)
				{
					static_assert(sizeof...(Args) == 0, "void sequence source expects 0 arguments to try_emit()");
					return item_payload_type(::std::in_place_index<0>, tagged_item_value<box_t>{});
				}
				else
				{
					return item_payload_type(
						::std::in_place_index<0>,
						tagged_item_value<box_t>{ box_t(::std::forward<Args>(args)...) });
				}
			}
		}

		static constexpr auto is_nothrow_lock() noexcept -> bool
		{
			return noexcept(::NAGISA_NS::concurrency::call_in_critical_section(
				::std::declval<cs_type&>(), ::std::declval<void(*)() noexcept>()));
		}

		static constexpr auto is_nothrow_queue_push_payload() noexcept -> bool
		{
			if constexpr (is_void_item)
				return noexcept(::std::declval<queue_t&>().try_push());
			else
				return noexcept(::std::declval<queue_t&>().try_push(::std::declval<item_payload_type>()));
		}

		template <class... Args>
		static constexpr auto is_nothrow_emit_value() noexcept -> bool
		{
			return is_nothrow_lock() && is_nothrow_value_payload<Args...>() && is_nothrow_queue_push_payload();
		}

		template <class ItemErr>
		static constexpr auto is_nothrow_emit_item_error() noexcept -> bool
		{
			return is_nothrow_lock()
				&& ::std::is_nothrow_constructible_v<item_payload_type, ItemErr&&>
				&& is_nothrow_queue_push_payload();
		}

		template <class E>
		static constexpr auto is_nothrow_emit_seq_error() noexcept -> bool
		{
			return is_nothrow_lock()
				&& ::std::is_nothrow_constructible_v<variant_from_list_t<full_error_list_t_>, E&&>;
		}

		template <class OpState>
		class emitter_handle
		{
		public:
			using traits_t = unregister_storage_traits<unregister_t, cs_policy_t, OpState>;
			using handle_t = typename traits_t::handle_type;

			constexpr explicit emitter_handle(handle_t h) noexcept
				: _handle(::std::move(h))
			{}

			template <class... Args>
			NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
			auto try_emit(Args&&... args) const
				noexcept(is_nothrow_emit_value<Args...>()) -> emit_status
			{
				return OpState::try_emit_value_from_handle(_handle, ::std::forward<Args>(args)...);
			}

			template <class ItemErr>
				requires (has_item_errors && list_contains<::std::remove_cvref_t<ItemErr>, item_error_list_t>::value)
			NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
			auto try_emit_error(ItemErr&& err) const
				noexcept(is_nothrow_emit_item_error<ItemErr>()) -> emit_status
			{
				return OpState::try_emit_item_error_from_handle(_handle, ::std::forward<ItemErr>(err));
			}

			auto set_done() const noexcept -> void
			{
				OpState::emit_done_from_handle(_handle);
			}

			template <class E>
				requires (list_contains<::std::remove_cvref_t<E>, full_error_list_t_>::value)
			auto set_error(E&& err) const
				noexcept(is_nothrow_emit_seq_error<E>()) -> void
			{
				OpState::emit_error_from_handle(_handle, ::std::forward<E>(err));
			}

			[[nodiscard]] auto is_stopped() const noexcept -> bool
			{
				return OpState::is_stopped_from_handle(_handle);
			}

		private:
			handle_t _handle;
		};

		template <class Rcvr>
		class op_state final
			: public push_sequence_engine<
				op_state<Rcvr>,
				Rcvr,
				item_sender_t,
				item_payload_type,
				full_error_list_t_,
				exception_policy_t,
				is_drain_then_error>
		{
			using engine_t = push_sequence_engine<
				op_state<Rcvr>,
				Rcvr,
				item_sender_t,
				item_payload_type,
				full_error_list_t_,
				exception_policy_t,
				is_drain_then_error>;

			using storage_traits_t = unregister_storage_traits<unregister_t, cs_policy_t, op_state>;
			using storage_t = typename storage_traits_t::storage_type;
			using handle_t = typename storage_traits_t::handle_type;

		public:
			using operation_state_concept = ::stdexec::operation_state_t;
			using emitter_t = emitter_handle<op_state>;
			using unreg_handle_t = ::std::invoke_result_t<Registrar&, emitter_t>;

		private:
			using unreg_ctrl_t = unregister_controller<op_state, unregister_t, unreg_handle_t, exception_policy_t>;

			friend engine_t;
			friend storage_traits_t;
			friend unreg_ctrl_t;
			friend emitter_handle<op_state>;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Registrar _registrar;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS storage_t _storage;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS queue_t _queue;

			push_drain_state<full_error_list_t_> _state{};
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS unreg_ctrl_t _unreg;

			[[nodiscard]] constexpr auto storage() noexcept -> storage_t& { return _storage; }

			static constexpr auto lock_cs = [](cs_type& cs, auto&& fn)
				noexcept(noexcept(::NAGISA_NS::concurrency::call_in_critical_section(cs, ::std::forward<decltype(fn)>(fn)))) -> decltype(auto)
			{
				return ::NAGISA_NS::concurrency::call_in_critical_section(cs, ::std::forward<decltype(fn)>(fn));
			};

			template <class Fn>
			NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
			auto with_lock(Fn&& fn)
				noexcept(noexcept(::NAGISA_NS::concurrency::call_in_critical_section(
					::std::declval<cs_type&>(), ::std::forward<Fn>(fn)))) -> decltype(auto)
			{
				return ::NAGISA_NS::concurrency::call_in_critical_section(_storage.resource(), ::std::forward<Fn>(fn));
			}

			[[nodiscard]] constexpr auto queue() noexcept -> queue_t& { return _queue; }
			[[nodiscard]] constexpr auto drain_state() noexcept -> push_drain_state<full_error_list_t_>& { return _state; }
			[[nodiscard]] constexpr auto rcvr() noexcept -> Rcvr& { return _rcvr; }
			[[nodiscard]] constexpr auto rcvr() const noexcept -> Rcvr const& { return _rcvr; }

			auto on_terminating_locked(bool from_callback, bool from_stop_cb) noexcept -> drain_hook_action
			{
				if (_unreg.in_register())
					return drain_hook_action::park;
				storage_traits_t::detach_locked(_storage);
				return _unreg.template decide_locked<storage_traits_t::is_shared>(from_callback, from_stop_cb);
			}

			auto run_hook_action(drain_hook_action act, bool, bool) noexcept -> bool
			{
				return _unreg.run_unlocked(*this, act);
			}

			auto on_unreg_resume() noexcept -> void
			{
				this->drain(/*from_callback=*/false, /*from_stop_cb=*/false);
			}

			// 发射路径经由 storage_traits_t::lock_from_handle 统一封装：
			// 固定模式下直接锁 op_state；shared_unfenced 模式下通过局部 pin 固定控制块并校验 detached，
			// 保证即便 op_state 已销毁，迟到回调也只返回 closed 而绝不解引用悬垂指针。
			template <class MakePayload>
			static auto try_emit_payload_from_handle(handle_t const& h, MakePayload&& make_payload)
				noexcept(is_nothrow_lock() && ::std::is_nothrow_invocable_v<MakePayload&> && is_nothrow_queue_push_payload())
				-> emit_status
			{
				// emit_action：try_emit 临界区决策后需要在锁外执行的后续动作
				enum class emit_action : ::std::uint8_t
				{
					// 无需锁外操作（元素已入队/覆写/丢弃，或流已关闭/解绑）
					done = 0,
					// 直通发射：消费者空闲，锁内已构造元素并抢占 next_op_active + draining，
					// 锁外直接启动该元素并进入排空循环（支持零槽 drop_when_busy）。
					launch_direct,
					// 取消收尾：直通路径发现 stop_token 已请求取消，锁内已记录 token_stop 并抢占 draining，
					// 锁外直接进入排空循环执行注销与终态发送。
					drain_stop,
				};

				struct res_t
				{
					emit_status status{ emit_status::closed };
					emit_action action{ emit_action::done };
					op_state* op{ nullptr };
					storage_slot<item_sender_t> direct_sender{};
					bool has_direct{ false };

					~res_t() noexcept
					{
						if (has_direct)
							direct_sender.destroy();
					}
				};

				[[maybe_unused]] auto pin = storage_traits_t::pin(h);
				res_t res{};

				storage_traits_t::lock_from_handle(
					h,
					lock_cs,
					[&](op_state& op) noexcept(::std::is_nothrow_invocable_v<MakePayload&> && is_nothrow_queue_push_payload()) {
						if (op._state.term != term_kind::none)
						{
							res.status = emit_status::closed;
							return;
						}
						if (!op._state.next_op_active && !op._state.draining)
						{
							if (op.check_stop_requested())
							{
								op._state.record_token_stop();
								op._queue.clear();
								op._state.draining = true;
								res.status = emit_status::closed;
								res.action = emit_action::drain_stop;
								res.op = ::std::addressof(op);
								return;
							}
							if constexpr (is_void_item)
							{
								make_payload();
								res.direct_sender.construct();
							}
							else
							{
								res.direct_sender.construct(make_payload());
							}
							res.has_direct = true;
							op._state.next_op_active = true;
							op._state.draining = true;
							res.status = emit_status::accepted;
							res.action = emit_action::launch_direct;
							res.op = ::std::addressof(op);
							return;
						}

						if constexpr (is_void_item)
						{
							make_payload();
							res.status = op._queue.try_push();
						}
						else
						{
							res.status = op._queue.try_push(make_payload());
						}
					},
					[&]() noexcept {
						res.status = emit_status::closed;
					});

				if (res.action == emit_action::launch_direct)
				{
					res.op->drain_with_first_item(::std::move(res.direct_sender.get()), /*from_callback=*/true, /*from_stop_cb=*/false);
				}
				else if (res.action == emit_action::drain_stop)
				{
					res.op->drain(/*from_callback=*/true, /*from_stop_cb=*/false);
				}
				return res.status;
			}

			template <class... Args>
			NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
			static auto try_emit_value_from_handle(handle_t const& h, Args&&... args)
				noexcept(is_nothrow_emit_value<Args...>()) -> emit_status
			{
				return try_emit_payload_from_handle(h, [&]() noexcept(is_nothrow_value_payload<Args...>()) -> decltype(auto) {
					return make_value_payload(::std::forward<Args>(args)...);
				});
			}

			template <class ItemErr>
			NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
			static auto try_emit_item_error_from_handle(handle_t const& h, ItemErr&& err)
				noexcept(is_nothrow_emit_item_error<ItemErr>()) -> emit_status
			{
				return try_emit_payload_from_handle(h, [&]() noexcept(::std::is_nothrow_constructible_v<item_payload_type, ItemErr&&>) -> item_payload_type {
					return item_payload_type(::std::forward<ItemErr>(err));
				});
			}

			static auto emit_done_from_handle(handle_t const& h) noexcept -> void
			{
				[[maybe_unused]] auto pin = storage_traits_t::pin(h);
				op_state* to_drain = nullptr;
				storage_traits_t::lock_from_handle(
					h,
					lock_cs,
					[&](op_state& op) noexcept {
						if (!op._state.record_upstream_eof())
							return;
						if (op._state.draining || op._state.next_op_active || op._unreg.in_register())
							return;
						op._state.draining = true;
						to_drain = ::std::addressof(op);
					},
					[]() noexcept {});

				if (to_drain != nullptr)
					to_drain->drain(/*from_callback=*/true, /*from_stop_cb=*/false);
			}

			template <class E>
			static auto emit_error_from_handle(handle_t const& h, E&& err)
				noexcept(is_nothrow_emit_seq_error<E>()) -> void
			{
				[[maybe_unused]] auto pin = storage_traits_t::pin(h);
				op_state* to_drain = nullptr;
				storage_traits_t::lock_from_handle(
					h,
					lock_cs,
					[&](op_state& op) noexcept(::std::is_nothrow_constructible_v<variant_from_list_t<full_error_list_t_>, E&&>) {
						if (!op._state.record_upstream_error(::std::forward<E>(err)))
							return;
						if constexpr (!is_drain_then_error)
							op._queue.clear();
						if (op._state.draining || op._state.next_op_active || op._unreg.in_register())
							return;
						op._state.draining = true;
						to_drain = ::std::addressof(op);
					},
					[]() noexcept {});

				if (to_drain != nullptr)
					to_drain->drain(/*from_callback=*/true, /*from_stop_cb=*/false);
			}

			[[nodiscard]] static auto is_stopped_from_handle(handle_t const& h) noexcept -> bool
			{
				[[maybe_unused]] auto pin = storage_traits_t::pin(h);
				return storage_traits_t::lock_from_handle(
					h,
					lock_cs,
					[](op_state& op) noexcept -> bool {
						return op._state.term != term_kind::none || op.check_stop_requested();
					},
					[]() noexcept -> bool {
						return true;
					});
			}

		public:
			template <class R, class Reg>
			explicit op_state(R&& r, Reg&& reg, PolicySet policies)
				: _rcvr(::std::forward<R>(r))
				, _registrar(::std::forward<Reg>(reg))
				, _storage(::std::move(policies.resource_policy), this)
				, _queue(policies.backpressure)
				, _unreg(::std::move(policies.unregister))
			{}

			op_state(op_state&&) = delete;
			op_state(op_state const&) = delete;
			auto operator=(op_state&&) -> op_state& = delete;
			auto operator=(op_state const&) -> op_state& = delete;
			~op_state() noexcept = default;

			// 启动时序与重入保护：
			//   1. 先预检 stop_token，已取消则直接短路，不调用 registrar；
			//   2. 置 _in_register = true 并挂接 stop_cb，若挂接瞬间被取消则直接短路返回；
			//   3. 锁外调用 registrar（同步回调可能在此期间直通发射或记录终态，但因 _in_register == true
			//      不会提前注销）；
			//   4. 构造完注销句柄并清除 _in_register 后，若期间累积了队列元素或终态则补踢一次 drain()。
			auto start() & noexcept -> void
			{
				if constexpr (!engine_t::is_unstoppable)
				{
					if (this->check_stop_requested())
					{
						::stdexec::set_stopped(::std::move(_rcvr));
						return;
					}
				}

				_unreg.begin_register();
				this->emplace_stop_cb();

				if constexpr (!engine_t::is_unstoppable)
				{
					bool const stopped_early = with_lock([&]() noexcept -> bool {
						if (_state.term == term_kind::token_stop)
						{
							_unreg.abort_before_register_locked();
							_state.terminal_claimed = true;
							storage_traits_t::detach_locked(_storage);
							return true;
						}
						return false;
					});

					if (stopped_early)
					{
						this->reset_stop_cb();
						::stdexec::set_stopped(::std::move(_rcvr));
						return;
					}
				}

				bool const reg_ok = _unreg.invoke_registrar(
					[this]() noexcept(::std::is_nothrow_invocable_v<Registrar&, emitter_t>) -> decltype(auto) {
						return ::std::invoke(_registrar, emitter_t{ storage_traits_t::make_handle(_storage, this) });
					},
					[this](auto&& err) noexcept {
						with_lock([&]() noexcept {
							_unreg.finish_register_err_locked();
							_state.record_internal_error(::std::move(err));
							_queue.clear();
						});
					});

				bool const enter = with_lock([&]() noexcept -> bool {
					if (reg_ok)
						_unreg.finish_register_ok_locked();
					if (!_state.draining && !_state.next_op_active && (!_queue.empty() || _state.term != term_kind::none))
					{
						_state.draining = true;
						return true;
					}
					return false;
				});

				if (enter)
					this->drain(/*from_callback=*/false, /*from_stop_cb=*/false);
			}
		};

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Registrar _registrar;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS PolicySet _policies;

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

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<>
		{
			return {};
		}

		template <class Self, ::stdexec::receiver Rcvr>
			requires ::exec::sequence_receiver_of<Rcvr, ::exec::item_types<item_sender_t>>
				&& (::std::is_rvalue_reference_v<Self&&>
					|| (::std::copy_constructible<Registrar> && ::std::copy_constructible<PolicySet>))
		[[nodiscard]] auto subscribe(this Self&& self, Rcvr rcvr) -> op_state<Rcvr>
		{
			return op_state<Rcvr>{
				::std::move(rcvr),
				::std::forward<Self>(self)._registrar,
				::std::forward<Self>(self)._policies,
			};
		}
	};

	template <class... ItemTs, class Registrar, class... Policies>
	[[nodiscard]] constexpr auto from_callback(Registrar&& registrar, Policies&&... policies)
	{
		auto policy_set = make_policy_set(::std::forward<Policies>(policies)...);
		using policy_set_t = decltype(policy_set);
		return from_callback_sender<policy_set_t, ::std::remove_cvref_t<Registrar>, ItemTs...>{
			._registrar = ::std::forward<Registrar>(registrar),
			._policies = ::std::move(policy_set),
		};
	}
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

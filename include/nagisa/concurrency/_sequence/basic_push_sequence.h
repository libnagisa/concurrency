#pragma once

#include "./common.h"
#include "./concepts.h"
#include "./slot_policy.h"
#include "./backpressure_policy.h"
#include "./recursion_policy.h"
#include "./lifecycle_policy.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 仿照 schedulers/_trigger/trigger.h 的偏特化裁剪：unstoppable_token 时 0 字节开销。
template <class SeqRcvr, class Derived>
struct seq_stop_base
{
	struct stop_callback_fn
	{
		Derived* _self;
		auto operator()() const noexcept -> void
		{
			_self->on_stop_requested();
		}
	};

	using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<SeqRcvr>>;
	using stop_callback_t = ::stdexec::stop_callback_for_t<stop_token_t, stop_callback_fn>;

	::std::optional<stop_callback_t> _stop_cb{};

	[[nodiscard]] auto check_already_stopped() const noexcept -> bool
	{
		return ::stdexec::get_stop_token(::stdexec::get_env(static_cast<Derived const&>(*this)._rcvr)).stop_requested();
	}

	auto emplace_stop_cb() noexcept -> void
	{
		auto& self = static_cast<Derived&>(*this);
		_stop_cb.emplace(
			::stdexec::get_stop_token(::stdexec::get_env(self._rcvr)),
			stop_callback_fn{ ::std::addressof(self) });
	}

	auto clear_stop_cb() noexcept -> void
	{
		_stop_cb.reset();
	}
};

template <class SeqRcvr, class Derived>
	requires ::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<SeqRcvr>>>
struct seq_stop_base<SeqRcvr, Derived>
{
	[[nodiscard]] constexpr static auto check_already_stopped() noexcept -> bool { return false; }
	constexpr static auto emplace_stop_cb() noexcept -> void {}
	constexpr static auto clear_stop_cb() noexcept -> void {}
};

// ============================================================================
// 极致纯净的框架级骨架：basic_push_sequence_sender
// 零公共枚举、零特判；4 个 Policy 均直接按值存储并由严格 Concept 约束。
// ============================================================================
template <
	class RegisterFn,
	slot_policy SlotPolicy,
	backpressure_policy BackpressurePolicy,
	recursion_policy RecursionPolicy,
	lifecycle_policy LifecyclePolicy,
	class... Values>
struct basic_push_sequence_sender
{
	using sender_concept = ::exec::sequence_sender_tag;
	using item_sender_t = decltype(::stdexec::just(::std::declval<::std::decay_t<Values>>()...));
	using stored_tuple_t = ::std::tuple<::std::decay_t<Values>...>;
	using error_list = typename LifecyclePolicy::error_list;

	RegisterFn _register_fn;
	NAGISA_SEQ_NO_UNIQUE_ADDRESS SlotPolicy _slot_policy{};
	NAGISA_SEQ_NO_UNIQUE_ADDRESS BackpressurePolicy _bp_policy{};
	NAGISA_SEQ_NO_UNIQUE_ADDRESS RecursionPolicy _drv_policy{};
	NAGISA_SEQ_NO_UNIQUE_ADDRESS LifecyclePolicy _lc_policy{};

	template <class Env>
	[[nodiscard]] consteval static auto get_item_types(Env const&) noexcept
		-> ::exec::item_types<item_sender_t>
	{
		return {};
	}

	template <class Env>
	[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
		-> make_sequence_completion_signatures<Env, error_list>
	{
		return {};
	}

	template <class SeqRcvr>
	struct op_state final : seq_stop_base<SeqRcvr, op_state<SeqRcvr>>
	{
		using operation_state_concept = ::stdexec::operation_state_t;

		using next_env_t = typename SlotPolicy::template next_env_type<::stdexec::env_of_t<SeqRcvr>>;
		using drv_slot_state_t = typename RecursionPolicy::slot_state_type;
		using bp_slot_state_t = typename BackpressurePolicy::slot_state_type;
		using token_t = typename decltype(::std::declval<SlotPolicy const&>().template make_pool<empty_t, empty_t, empty_t>())::token_type;

		struct next_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;

			op_state* _self;
			NAGISA_SEQ_NO_UNIQUE_ADDRESS token_t _tok{};

			[[nodiscard]] auto get_env() const noexcept -> next_env_t
			{
				return _self->_pool.make_next_env(::stdexec::get_env(_self->_rcvr));
			}

			auto set_value() && noexcept -> void
			{
				_self->on_next_done(_tok, ::stdexec::set_value);
			}

			auto set_stopped() && noexcept -> void
			{
				_self->on_next_done(_tok, ::stdexec::set_stopped);
			}
		};

		using next_sender_t = ::exec::next_sender_of_t<SeqRcvr, item_sender_t>;
		using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;
		using pool_t = decltype(::std::declval<SlotPolicy const&>().template make_pool<next_op_t, drv_slot_state_t, bp_slot_state_t>());
		using bp_controller_t = decltype(::std::declval<BackpressurePolicy const&>().template make_controller<stored_tuple_t, SlotPolicy, pool_t>());

		static_assert(slot_pool<pool_t, next_sender_t, next_rcvr, drv_slot_state_t>,
			"SlotPolicy::make_pool() 返回值不满足 slot_pool concept");

		// 传给 Driver 的按值槽位句柄：直接以 stdexec 完成标签分派 advance。
		struct slot_lane
		{
			op_state* _self;

			[[nodiscard]] auto driver_state(token_t tok) const noexcept -> drv_slot_state_t&
			{
				return _self->_pool.driver_state(tok);
			}

			template <class... Args>
			auto start(token_t tok, Args&&... args) const -> void
			{
				auto next_snd = ::exec::set_next(
					_self->_rcvr,
					::stdexec::just(::std::decay_t<Values>(::std::forward<Args>(args))...));
				_self->_pool.start(tok, ::std::move(next_snd), next_rcvr{ _self, tok });
			}

			template <class Tag>
			auto advance(token_t tok, Tag tag, bool from_callback) const noexcept
			{
				return _self->advance_slot(tok, tag, from_callback);
			}
		};

		// 传给 LifecyclePolicy 的按值终结句柄（唯一成员函数 .unregister() 约定）。
		struct term_handle
		{
			op_state* _self;

			auto unregister() const noexcept -> void
			{
				if constexpr (!::std::is_void_v<reg_handle_t> && LifecyclePolicy::has_handle)
				{
					if (_self->_reg_handle.has_value())
					{
						_self->_reg_handle->unregister();
						_self->_reg_handle.reset();
					}
				}
			}

			[[nodiscard]] auto make_unregister_sender() const
			{
				return _self->_reg_handle->unregister();
			}

			auto emit_terminal() const noexcept -> void
			{
				_self->clear_stop_cb();
				_self->_lc.emit_terminal(_self->_rcvr);
			}
		};

		// 暴露给外部 register_fn 的推送句柄：尾置返回类型原样透传 bp.submit(...) 的任意返回值。
		struct emitter
		{
			op_state* _self;

			template <class... Args>
			auto emit(Args&&... args) const
				-> decltype(::std::declval<bp_controller_t&>().submit(
					::std::declval<pool_t&>(),
					::std::declval<RecursionPolicy const&>(),
					::std::declval<slot_lane const&>(),
					::std::forward<Args>(args)...))
			{
				return _self->emit(::std::forward<Args>(args)...);
			}

			auto complete(bool from_callback = true) const noexcept -> void
			{
				_self->complete(from_callback);
			}

			template <class E>
			auto fail(E&& err, bool from_callback = true) const noexcept -> void
			{
				_self->fail(::std::forward<E>(err), from_callback);
			}
		};

		using reg_handle_t = ::std::invoke_result_t<RegisterFn&, emitter>;
		using reg_storage_t = ::std::conditional_t<
			::std::is_void_v<reg_handle_t> || !LifecyclePolicy::has_handle,
			empty_t,
			::std::optional<reg_handle_t>>;
		using lc_state_t = decltype(::std::declval<LifecyclePolicy const&>().template make_state<term_handle, reg_handle_t>());

		static_assert(terminal_handle<term_handle>, "term_handle 不满足 terminal_handle concept");
		static_assert(lifecycle_state<lc_state_t, term_handle, SeqRcvr>,
			"LifecyclePolicy::make_state() 返回值不满足 lifecycle_state concept");

		NAGISA_SEQ_NO_UNIQUE_ADDRESS SeqRcvr _rcvr;
		RegisterFn _register_fn;
		NAGISA_SEQ_NO_UNIQUE_ADDRESS pool_t _pool;
		NAGISA_SEQ_NO_UNIQUE_ADDRESS bp_controller_t _bp;
		NAGISA_SEQ_NO_UNIQUE_ADDRESS RecursionPolicy _drv;
		NAGISA_SEQ_NO_UNIQUE_ADDRESS lc_state_t _lc;
		NAGISA_SEQ_NO_UNIQUE_ADDRESS reg_storage_t _reg_handle{};

		template <class R>
		constexpr op_state(
			R&& rcvr,
			RegisterFn reg_fn,
			SlotPolicy const& slot_p,
			BackpressurePolicy const& bp_p,
			RecursionPolicy drv_p,
			LifecyclePolicy const& lc_p)
			: _rcvr(::std::forward<R>(rcvr))
			, _register_fn(::std::move(reg_fn))
			, _pool(slot_p.template make_pool<next_op_t, drv_slot_state_t, bp_slot_state_t>())
			, _bp(bp_p.template make_controller<stored_tuple_t, SlotPolicy, pool_t>())
			, _drv(::std::move(drv_p))
			, _lc(lc_p.template make_state<term_handle, reg_handle_t>())
		{}

		op_state(op_state const&) = delete;
		auto operator=(op_state const&) -> op_state& = delete;

		// --- 1. stdexec::start() ---
		auto start() & noexcept -> void
		{
			if (this->check_already_stopped())
			{
				if constexpr (!::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<SeqRcvr>>>)
					::stdexec::set_stopped(::std::move(_rcvr));
				return;
			}
			this->emplace_stop_cb();
			_lc.begin_register();
			if constexpr (::std::is_void_v<reg_handle_t> || !LifecyclePolicy::has_handle)
				_register_fn(emitter{ this });
			else
				_reg_handle.emplace(_register_fn(emitter{ this }));
			_lc.end_register(term_handle{ this });
		}

		// --- 2. 外部回调入口：原样透传 _bp.submit(...) 返回值 ---
		template <class... Args>
		auto emit(Args&&... args)
			-> decltype(::std::declval<bp_controller_t&>().submit(
				::std::declval<pool_t&>(),
				::std::declval<RecursionPolicy const&>(),
				::std::declval<slot_lane const&>(),
				::std::forward<Args>(args)...))
		{
			static_assert(backpressure_controller<bp_controller_t, pool_t, RecursionPolicy, slot_lane, Args&&...>,
				"BackpressurePolicy::make_controller() 返回值不满足 backpressure_controller concept");
			static_assert(lane_handle<slot_lane, token_t, drv_slot_state_t, Args&&...>,
				"slot_lane 不满足 lane_handle concept");
			static_assert(recursion_driver<RecursionPolicy, token_t, slot_lane, Args&&...>,
				"RecursionPolicy 不满足 recursion_driver concept");

			return _bp.submit(_pool, _drv, slot_lane{ this }, ::std::forward<Args>(args)...);
		}

		// --- 3. 原始事件入口：直接通知 LifecyclePolicy，不在骨架里编码优先级 ---
		auto complete(bool from_callback = true) noexcept -> void
		{
			apply_close(_lc.on_eof(), from_callback);
		}

		template <class E>
		auto fail(E&& err, bool from_callback = true) noexcept -> void
		{
			apply_close(_lc.on_error(::std::forward<E>(err)), from_callback);
		}

		auto on_stop_requested() noexcept -> void
		{
			apply_close(_lc.on_stop_requested(), /*from_callback=*/false);
		}

		// --- 4. next_op 完成入口：先销毁 next_op，再以 stdexec 标签交由 Driver 仲裁 ---
		template <class Tag>
		auto on_next_done(token_t tok, Tag tag) noexcept -> void
		{
			_pool.destroy(tok);
			_drv.finish(tok, slot_lane{ this }, tag);
		}

		// --- 5. 槽位推进：set_value 热路径零关闭分支 ---
		template <class Tag>
		auto advance_slot(token_t tok, Tag, bool from_callback) noexcept
		{
			if constexpr (::std::same_as<Tag, ::stdexec::set_stopped_t>)
				apply_close(_lc.on_downstream_break(), from_callback);
			auto res = _bp.complete(_pool, tok, _lc.allow_drain());
			static_assert(complete_outcome<decltype(res), token_t, slot_lane>,
				"BackpressurePolicy::complete 返回值不满足 complete_outcome concept");
			if (res.became_quiescent)
				_lc.on_quiescent(term_handle{ this }, from_callback);
			return ::std::move(res.next);
		}

		// --- 6. 统一关闭执行 ---
		auto apply_close(bool discard, bool from_callback) noexcept -> void
		{
			if (discard)
				_pool.cancel_siblings();
			bool const became_quiescent = _bp.close(_pool, discard);
			_lc.on_close_requested(term_handle{ this }, from_callback);
			if (became_quiescent)
				_lc.on_quiescent(term_handle{ this }, from_callback);
		}
	};

	template <class SeqRcvr>
	auto subscribe(SeqRcvr&& rcvr) && -> op_state<::std::remove_cvref_t<SeqRcvr>>
	{
		return op_state<::std::remove_cvref_t<SeqRcvr>>{
			::std::forward<SeqRcvr>(rcvr),
			::std::move(_register_fn),
			_slot_policy,
			_bp_policy,
			::std::move(_drv_policy),
			_lc_policy
		};
	}
};

// ============================================================================
// 通用工厂：直接传入 Policy 对象并自动推导类型
// ============================================================================

template <
	class... Values,
	class RegisterFn,
	slot_policy SlotPolicy,
	backpressure_policy BackpressurePolicy,
	recursion_policy RecursionPolicy = recursion::trampoline_loop,
	lifecycle_policy LifecyclePolicy = lifecycle::guarded_sync<>>
[[nodiscard]] constexpr auto make_push_sequence(
	RegisterFn&& reg_fn,
	SlotPolicy slot_p,
	BackpressurePolicy bp_p,
	RecursionPolicy drv_p = {},
	LifecyclePolicy lc_p = {})
{
	return basic_push_sequence_sender<
		::std::decay_t<RegisterFn>,
		SlotPolicy,
		BackpressurePolicy,
		RecursionPolicy,
		LifecyclePolicy,
		Values...>{
		::std::forward<RegisterFn>(reg_fn),
		::std::move(slot_p),
		::std::move(bp_p),
		::std::move(drv_p),
		::std::move(lc_p)
	};
}

// 3a 最朴素零开销同步直通（emit 返回 void）。
template <class... Values, class RegisterFn>
[[nodiscard]] constexpr auto from_inline_callback(RegisterFn&& reg_fn)
{
	return make_push_sequence<Values...>(
		::std::forward<RegisterFn>(reg_fn),
		slot::inline_stack{},
		backpressure::direct{},
		recursion::direct{},
		lifecycle::raw_sync{});
}

// 思路 1 默认组合：单槽 + 有界 FIFO(16) + 无锁跳板防爆栈 + 重入守卫同步反注册。
template <class... Values, class RegisterFn>
[[nodiscard]] constexpr auto from_callback(RegisterFn&& reg_fn)
{
	return make_push_sequence<Values...>(
		::std::forward<RegisterFn>(reg_fn),
		slot::single_slot{},
		backpressure::bounded_fifo<16, null_mutex, queue_overflow::drop_newest>{},
		recursion::trampoline_loop{},
		lifecycle::guarded_sync<>{});
}

// 3b 默认组合：单槽 + 同步等待交接(atomic_wait) + 无锁跳板防爆栈 + 重入守卫同步反注册。
template <class... Values, class RegisterFn>
[[nodiscard]] constexpr auto from_blocking_callback(RegisterFn&& reg_fn)
{
	return make_push_sequence<Values...>(
		::std::forward<RegisterFn>(reg_fn),
		slot::single_slot{},
		backpressure::blocking_wait<wait_policy::atomic_wait, null_mutex>{},
		recursion::trampoline_loop{},
		lifecycle::guarded_sync<>{});
}

NAGISA_BUILD_LIB_DETAIL_END

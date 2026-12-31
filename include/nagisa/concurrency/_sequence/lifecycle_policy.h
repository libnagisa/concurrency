#pragma once

#include "./common.h"
#include "./concepts.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 卸载条件策略（取代焊死的 offload_when 枚举，用户可自定义条件谓词）。
struct offload_on_callback
{
	[[nodiscard]] constexpr static auto should_offload(bool from_callback) noexcept -> bool
	{
		return from_callback;
	}
};

struct offload_always
{
	[[nodiscard]] constexpr static auto should_offload(bool) noexcept -> bool
	{
		return true;
	}
};

// 独立无锁汇合位掩码：协调 register 返回、关闭请求、全槽归零、反注册完成与唯一终结发射。
struct lifecycle_rendezvous
{
	static constexpr ::std::uint8_t bit_quiescent        = 1u << 0;
	static constexpr ::std::uint8_t bit_reg_done         = 1u << 1;
	static constexpr ::std::uint8_t bit_close_seen       = 1u << 2;
	static constexpr ::std::uint8_t bit_unreg_started    = 1u << 3;
	static constexpr ::std::uint8_t bit_unreg_done       = 1u << 4;
	static constexpr ::std::uint8_t bit_terminal_emitted = 1u << 5;
	static constexpr ::std::uint8_t bit_close_from_cb    = 1u << 6;

	::std::atomic<::std::uint8_t> _flags{ 0 };

	[[nodiscard]] auto fetch_or(::std::uint8_t bits) noexcept -> ::std::uint8_t
	{
		return _flags.fetch_or(bits, ::std::memory_order_acq_rel);
	}

	[[nodiscard]] auto try_claim_bit(::std::uint8_t bit) noexcept -> bool
	{
		auto st = _flags.load(::std::memory_order_acquire);
		while (true)
		{
			if (st & bit)
				return false;
			if (_flags.compare_exchange_weak(
					st,
					static_cast<::std::uint8_t>(st | bit),
					::std::memory_order_acq_rel,
					::std::memory_order_acquire))
				return true;
		}
	}

	[[nodiscard]] auto try_claim_terminal() noexcept -> bool
	{
		constexpr ::std::uint8_t ready = bit_quiescent | bit_reg_done | bit_unreg_done;
		auto st = _flags.load(::std::memory_order_acquire);
		while (true)
		{
			if ((st & ready) != ready || (st & bit_terminal_emitted))
				return false;
			if (_flags.compare_exchange_weak(
					st,
					static_cast<::std::uint8_t>(st | bit_terminal_emitted),
					::std::memory_order_acq_rel,
					::std::memory_order_acquire))
				return true;
		}
	}
};

// 私有终结优先级跟踪器：优先级语义完全收敛在内建 lifecycle 策略内部，绝不泄漏成公共枚举。
template <class ErrorList, class StreamErrorMode>
struct term_tracker
{
	static constexpr ::std::uint8_t state_none  = 0;
	static constexpr ::std::uint8_t state_eof   = 1;
	static constexpr ::std::uint8_t state_error = 2;
	static constexpr ::std::uint8_t state_break = 3;
	static constexpr ::std::uint8_t state_stop  = 4;

	::std::atomic<::std::uint8_t> _term{ state_none };
	NAGISA_SEQ_NO_UNIQUE_ADDRESS error_storage<ErrorList> _error{};

	auto on_eof() noexcept -> bool { return escalate(state_eof); }
	auto on_downstream_break() noexcept -> bool { return escalate(state_break); }
	auto on_stop_requested() noexcept -> bool { return escalate(state_stop); }

	template <class E>
	auto on_error(E&& err) noexcept -> bool
	{
		if constexpr (error_storage<ErrorList>::has_errors)
			_error.store(::std::forward<E>(err));
		return escalate(state_error);
	}

	[[nodiscard]] auto allow_drain() const noexcept -> bool
	{
		auto const t = _term.load(::std::memory_order_acquire);
		if (t == state_none || t == state_eof)
			return true;
		if (t == state_error)
			return ::std::same_as<StreamErrorMode, stream_error::drain_then_error>;
		return false;
	}

	template <class SeqRcvr>
	auto emit_terminal(SeqRcvr& rcvr) noexcept -> void
	{
		auto const t = _term.load(::std::memory_order_acquire);
		if (t == state_eof || t == state_none)
		{
			::stdexec::set_value(::std::move(rcvr));
		}
		else if (t == state_error)
		{
			if constexpr (error_storage<ErrorList>::has_errors)
				_error.emit_error(rcvr);
			else
				::stdexec::set_value(::std::move(rcvr));
		}
		else if (t == state_break)
		{
			set_value_unless_stopped(rcvr);
		}
		else
		{
			if constexpr (!::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<SeqRcvr>>>)
				::stdexec::set_stopped(::std::move(rcvr));
			else
				::stdexec::set_value(::std::move(rcvr));
		}
	}

private:
	auto escalate(::std::uint8_t next_state) noexcept -> bool
	{
		auto cur = _term.load(::std::memory_order_acquire);
		while (next_state > cur)
		{
			if (_term.compare_exchange_weak(
					cur, next_state, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
			{
				cur = next_state;
				break;
			}
		}
		if (cur == state_break || cur == state_stop)
			return true;
		if (cur == state_error)
			return ::std::same_as<StreamErrorMode, stream_error::fail_fast>;
		return false;
	}
};

// ============================================================================
// 定制点 4：LifecyclePolicy（直接接收原始事件，内部状态完全自治；唯一 .unregister() 约定）
// ============================================================================
namespace lifecycle
{
	// 零开销同步反注册：0 字节成员，无重入守卫与原子状态。
	struct raw_sync
	{
		using error_list = type_list<>;
		static constexpr bool has_handle = true;

		template <class TermHandle, class RegHandle>
		struct state
		{
			static_assert(valid_sync_reg_result<RegHandle>,
				"raw_sync 要求 register_fn 返回 void 或提供 h.unregister() -> void");

			constexpr auto begin_register() noexcept -> void {}
			constexpr auto end_register(TermHandle const&) noexcept -> void {}
			constexpr auto on_eof() noexcept -> bool { return true; }
			constexpr auto on_downstream_break() noexcept -> bool { return true; }
			constexpr auto on_stop_requested() noexcept -> bool { return true; }
			template <class E>
			constexpr auto on_error(E&&) noexcept -> bool { return true; }

			[[nodiscard]] constexpr static auto allow_drain() noexcept -> bool { return false; }
			constexpr auto on_close_requested(TermHandle const&, bool) noexcept -> void {}

			constexpr auto on_quiescent(TermHandle const& h, bool) noexcept -> void
			{
				h.unregister();
				h.emit_terminal();
			}

			template <class SeqRcvr>
			constexpr auto emit_terminal(SeqRcvr& rcvr) noexcept -> void
			{
				set_value_unless_stopped(rcvr);
			}
		};

		template <class TermHandle, class RegHandle>
			requires valid_sync_reg_result<RegHandle>
		[[nodiscard]] constexpr auto make_state() const noexcept -> state<TermHandle, RegHandle>
		{
			return state<TermHandle, RegHandle>{};
		}
	};

	// 无反注册（register_fn 必须返回 void）：归零即直接发射序列终结。
	template <class ErrorList = type_list<>, class StreamErrorMode = stream_error::drain_then_error>
	struct none
	{
		using error_list = ErrorList;
		static constexpr bool has_handle = false;

		template <class TermHandle, class RegHandle>
		struct state
		{
			static_assert(::std::is_void_v<RegHandle>, "lifecycle::none 要求 register_fn 返回 void");

			term_tracker<ErrorList, StreamErrorMode> _term{};

			constexpr auto begin_register() noexcept -> void {}
			constexpr auto end_register(TermHandle const&) noexcept -> void {}
			auto on_eof() noexcept -> bool { return _term.on_eof(); }
			auto on_downstream_break() noexcept -> bool { return _term.on_downstream_break(); }
			auto on_stop_requested() noexcept -> bool { return _term.on_stop_requested(); }
			template <class E>
			auto on_error(E&& err) noexcept -> bool { return _term.on_error(::std::forward<E>(err)); }

			[[nodiscard]] auto allow_drain() const noexcept -> bool { return _term.allow_drain(); }
			constexpr auto on_close_requested(TermHandle const&, bool) noexcept -> void {}
			constexpr auto on_quiescent(TermHandle const& h, bool) noexcept -> void { h.emit_terminal(); }

			template <class SeqRcvr>
			auto emit_terminal(SeqRcvr& rcvr) noexcept -> void { _term.emit_terminal(rcvr); }
		};

		template <class TermHandle, class RegHandle>
			requires ::std::is_void_v<RegHandle>
		[[nodiscard]] constexpr auto make_state() const noexcept -> state<TermHandle, RegHandle>
		{
			return state<TermHandle, RegHandle>{};
		}
	};

	// 带重入守卫的同步栅栏反注册。
	template <class ErrorList = type_list<>, class StreamErrorMode = stream_error::drain_then_error>
	struct guarded_sync
	{
		using error_list = ErrorList;
		static constexpr bool has_handle = true;

		template <class TermHandle, class RegHandle>
		struct state
		{
			static_assert(valid_sync_reg_result<RegHandle>,
				"guarded_sync 要求 register_fn 返回 void 或提供 h.unregister() -> void");

			term_tracker<ErrorList, StreamErrorMode> _term{};
			lifecycle_rendezvous _rv{};

			constexpr auto begin_register() noexcept -> void {}

			auto end_register(TermHandle const& h) noexcept -> void
			{
				auto const after = static_cast<::std::uint8_t>(
					_rv.fetch_or(lifecycle_rendezvous::bit_reg_done) | lifecycle_rendezvous::bit_reg_done);
				if (after & lifecycle_rendezvous::bit_close_seen)
					run_unreg_once(h);
				try_finish(h);
			}

			auto on_eof() noexcept -> bool { return _term.on_eof(); }
			auto on_downstream_break() noexcept -> bool { return _term.on_downstream_break(); }
			auto on_stop_requested() noexcept -> bool { return _term.on_stop_requested(); }
			template <class E>
			auto on_error(E&& err) noexcept -> bool { return _term.on_error(::std::forward<E>(err)); }

			[[nodiscard]] auto allow_drain() const noexcept -> bool { return _term.allow_drain(); }

			auto on_close_requested(TermHandle const& h, bool) noexcept -> void
			{
				auto const after = static_cast<::std::uint8_t>(
					_rv.fetch_or(lifecycle_rendezvous::bit_close_seen) | lifecycle_rendezvous::bit_close_seen);
				if (after & lifecycle_rendezvous::bit_reg_done)
					run_unreg_once(h);
			}

			auto on_quiescent(TermHandle const& h, bool) noexcept -> void
			{
				(void)_rv.fetch_or(lifecycle_rendezvous::bit_quiescent);
				try_finish(h);
			}

			template <class SeqRcvr>
			auto emit_terminal(SeqRcvr& rcvr) noexcept -> void { _term.emit_terminal(rcvr); }

		private:
			auto run_unreg_once(TermHandle const& h) noexcept -> void
			{
				if (_rv.try_claim_bit(lifecycle_rendezvous::bit_unreg_started))
				{
					h.unregister();
					(void)_rv.fetch_or(lifecycle_rendezvous::bit_unreg_done);
				}
			}

			auto try_finish(TermHandle const& h) noexcept -> void
			{
				if (_rv.try_claim_terminal())
					h.emit_terminal();
			}
		};

		template <class TermHandle, class RegHandle>
			requires valid_sync_reg_result<RegHandle>
		[[nodiscard]] constexpr auto make_state() const noexcept -> state<TermHandle, RegHandle>
		{
			return state<TermHandle, RegHandle>{};
		}
	};

	// 卸载反注册：卸载条件由独立的 offload_condition 策略类型决定，无公共枚举。
	template <
		class Sched,
		offload_condition Condition = offload_on_callback,
		class ErrorList = type_list<>,
		class StreamErrorMode = stream_error::drain_then_error>
	struct offload_to
	{
		using error_list = ErrorList;
		static constexpr bool has_handle = true;

		Sched _sched;

		constexpr explicit offload_to(Sched sched)
			noexcept(::std::is_nothrow_move_constructible_v<Sched>)
			: _sched(::std::move(sched))
		{}

		template <class TermHandle, class RegHandle>
		struct state
		{
			static_assert(valid_sync_reg_result<RegHandle>,
				"offload_to 要求 register_fn 返回 void 或提供 h.unregister() -> void");

			struct offload_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;

				state* _self;
				TermHandle _handle;

				[[nodiscard]] constexpr auto get_env() const noexcept -> unstoppable_env { return {}; }

				auto set_value() && noexcept -> void
				{
					auto* s = _self;
					auto h = _handle;
					s->destroy_op();
					h.unregister();
					(void)s->_rv.fetch_or(lifecycle_rendezvous::bit_unreg_done);
					s->try_finish(h);
				}

				auto set_stopped() && noexcept -> void
				{
					::std::move(*this).set_value();
				}
			};

			using op_t = ::stdexec::connect_result_t<::stdexec::schedule_result_t<Sched&>, offload_rcvr>;

			Sched _sched;
			term_tracker<ErrorList, StreamErrorMode> _term{};
			lifecycle_rendezvous _rv{};
			manual_lifetime<op_t> _op{};
			bool _op_active{ false };

			constexpr explicit state(Sched sched)
				noexcept(::std::is_nothrow_move_constructible_v<Sched>)
				: _sched(::std::move(sched))
			{}

			state(state const&) = delete;
			auto operator=(state const&) -> state& = delete;

			~state() noexcept { destroy_op(); }

			auto destroy_op() noexcept -> void
			{
				if (_op_active)
				{
					_op_active = false;
					_op.destroy();
				}
			}

			constexpr auto begin_register() noexcept -> void {}

			auto end_register(TermHandle const& h) noexcept -> void
			{
				auto const after = static_cast<::std::uint8_t>(
					_rv.fetch_or(lifecycle_rendezvous::bit_reg_done) | lifecycle_rendezvous::bit_reg_done);
				if (after & lifecycle_rendezvous::bit_close_seen)
					run_unreg_once(h, (after & lifecycle_rendezvous::bit_close_from_cb) != 0);
				try_finish(h);
			}

			auto on_eof() noexcept -> bool { return _term.on_eof(); }
			auto on_downstream_break() noexcept -> bool { return _term.on_downstream_break(); }
			auto on_stop_requested() noexcept -> bool { return _term.on_stop_requested(); }
			template <class E>
			auto on_error(E&& err) noexcept -> bool { return _term.on_error(::std::forward<E>(err)); }

			[[nodiscard]] auto allow_drain() const noexcept -> bool { return _term.allow_drain(); }

			auto on_close_requested(TermHandle const& h, bool from_callback) noexcept -> void
			{
				auto const bits = static_cast<::std::uint8_t>(
					lifecycle_rendezvous::bit_close_seen
					| (from_callback ? lifecycle_rendezvous::bit_close_from_cb : 0u));
				auto const after = static_cast<::std::uint8_t>(_rv.fetch_or(bits) | bits);
				if (after & lifecycle_rendezvous::bit_reg_done)
					run_unreg_once(h, from_callback);
			}

			auto on_quiescent(TermHandle const& h, bool) noexcept -> void
			{
				(void)_rv.fetch_or(lifecycle_rendezvous::bit_quiescent);
				try_finish(h);
			}

			template <class SeqRcvr>
			auto emit_terminal(SeqRcvr& rcvr) noexcept -> void { _term.emit_terminal(rcvr); }

		private:
			auto run_unreg_once(TermHandle const& h, bool from_callback) noexcept -> void
			{
				if (!_rv.try_claim_bit(lifecycle_rendezvous::bit_unreg_started))
					return;
				if (!Condition::should_offload(from_callback))
				{
					h.unregister();
					(void)_rv.fetch_or(lifecycle_rendezvous::bit_unreg_done);
					return;
				}
				auto& ref = _op.construct_from([&]() {
					return ::stdexec::connect(::stdexec::schedule(_sched), offload_rcvr{ this, h });
				});
				_op_active = true;
				::stdexec::start(ref);
			}

			auto try_finish(TermHandle const& h) noexcept -> void
			{
				if (_rv.try_claim_terminal())
					h.emit_terminal();
			}
		};

		template <class TermHandle, class RegHandle>
			requires valid_sync_reg_result<RegHandle>
		[[nodiscard]] constexpr auto make_state() const noexcept -> state<TermHandle, RegHandle>
		{
			return state<TermHandle, RegHandle>{ _sched };
		}
	};

	template <class Sched>
	offload_to(Sched) -> offload_to<Sched>;

	// 异步栅栏反注册：严格要求 h.unregister() 返回 sender；使用 manual_lifetime<op_t> 精确存储。
	template <class ErrorList = type_list<>, class StreamErrorMode = stream_error::drain_then_error>
	struct async_fenced
	{
		using error_list = ErrorList;
		static constexpr bool has_handle = true;

		template <class TermHandle, class RegHandle>
		struct state
		{
			static_assert(async_unregister_handle<RegHandle>,
				"async_fenced 要求 register_fn 返回的对象提供 h.unregister() -> stdexec::sender");

			struct done_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;

				state* _self;
				TermHandle _handle;

				[[nodiscard]] constexpr auto get_env() const noexcept -> unstoppable_env { return {}; }

				auto complete() && noexcept -> void
				{
					auto* s = _self;
					auto h = _handle;
					s->destroy_op();
					(void)s->_rv.fetch_or(lifecycle_rendezvous::bit_unreg_done);
					s->try_finish(h);
				}

				auto set_value(auto&&...) && noexcept -> void { ::std::move(*this).complete(); }
				auto set_error(auto&&) && noexcept -> void { ::std::move(*this).complete(); }
				auto set_stopped() && noexcept -> void { ::std::move(*this).complete(); }
			};

			using unreg_sender_t = decltype(::std::declval<RegHandle&>().unregister());
			using op_t = ::stdexec::connect_result_t<unreg_sender_t, done_rcvr>;

			term_tracker<ErrorList, StreamErrorMode> _term{};
			lifecycle_rendezvous _rv{};
			manual_lifetime<op_t> _op{};
			bool _op_active{ false };

			constexpr state() noexcept = default;
			state(state const&) = delete;
			auto operator=(state const&) -> state& = delete;

			~state() noexcept { destroy_op(); }

			auto destroy_op() noexcept -> void
			{
				if (_op_active)
				{
					_op_active = false;
					_op.destroy();
				}
			}

			constexpr auto begin_register() noexcept -> void {}

			auto end_register(TermHandle const& h) noexcept -> void
			{
				auto const after = static_cast<::std::uint8_t>(
					_rv.fetch_or(lifecycle_rendezvous::bit_reg_done) | lifecycle_rendezvous::bit_reg_done);
				if (after & lifecycle_rendezvous::bit_close_seen)
					run_unreg_once(h);
				try_finish(h);
			}

			auto on_eof() noexcept -> bool { return _term.on_eof(); }
			auto on_downstream_break() noexcept -> bool { return _term.on_downstream_break(); }
			auto on_stop_requested() noexcept -> bool { return _term.on_stop_requested(); }
			template <class E>
			auto on_error(E&& err) noexcept -> bool { return _term.on_error(::std::forward<E>(err)); }

			[[nodiscard]] auto allow_drain() const noexcept -> bool { return _term.allow_drain(); }

			auto on_close_requested(TermHandle const& h, bool) noexcept -> void
			{
				auto const after = static_cast<::std::uint8_t>(
					_rv.fetch_or(lifecycle_rendezvous::bit_close_seen) | lifecycle_rendezvous::bit_close_seen);
				if (after & lifecycle_rendezvous::bit_reg_done)
					run_unreg_once(h);
			}

			auto on_quiescent(TermHandle const& h, bool) noexcept -> void
			{
				(void)_rv.fetch_or(lifecycle_rendezvous::bit_quiescent);
				try_finish(h);
			}

			template <class SeqRcvr>
			auto emit_terminal(SeqRcvr& rcvr) noexcept -> void { _term.emit_terminal(rcvr); }

		private:
			auto run_unreg_once(TermHandle const& h) noexcept -> void
			{
				if (!_rv.try_claim_bit(lifecycle_rendezvous::bit_unreg_started))
					return;
				auto& ref = _op.construct_from([&]() {
					return ::stdexec::connect(h.make_unregister_sender(), done_rcvr{ this, h });
				});
				_op_active = true;
				::stdexec::start(ref);
			}

			auto try_finish(TermHandle const& h) noexcept -> void
			{
				if (_rv.try_claim_terminal())
					h.emit_terminal();
			}
		};

		template <class TermHandle, class RegHandle>
			requires async_unregister_handle<RegHandle>
		[[nodiscard]] constexpr auto make_state() const noexcept -> state<TermHandle, RegHandle>
		{
			return state<TermHandle, RegHandle>{};
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

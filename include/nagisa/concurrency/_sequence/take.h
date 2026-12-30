#pragma once

// take 序列适配器实现：将任意序列（或单值 sender）截断为至多前 N 项后立即中断上游。
//
// 核心设计思路：
//   - 配额计数 _remaining 采用原子 CAS 扣减，既支持顺序单流，也支持 exec::merge 等并发多流上游；
//   - 最后一个允许通过的元素在下游 next_op 完成后立刻向上游回传 set_stopped()，
//     而不是等第 N+1 个元素到达才拒绝（对无限推送流至关重要：第 N+1 项可能永远不会到来）；
//   - _broke_by_take 区分“take 主动触发的上游停止”与“外部取消”，当上游以 set_stopped() 收尾且
//     外部 stop_token 未取消时，按序列协议调用 set_value_unless_stopped 转为正常 set_value()。

#include "./utils.h"
#include <nagisa/concurrency/environment.h>
#include "./macro_push.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence_take
{
	// take 的单项 next 操作状态：
	// 若已超额则直接向上游发出 set_stopped() 中断；否则转发给下游 next_op，
	// 并在最后一个允许的项完成时立刻向上游返回 set_stopped()，避免等待下一个永远不来的项。
	template <class DownNextSender, class UpNextRcvr>
	struct take_next_op
	{
		using operation_state_concept = ::stdexec::operation_state_tag;

		struct inner_rcvr
		{
			using receiver_concept = ::stdexec::receiver_tag;

			take_next_op* _op;

			constexpr auto set_value() noexcept -> void
			{
				auto* op = _op;
				bool const break_after = op->_break_after;
				if (break_after)
				{
					op->_broke_by_take->store(true, ::std::memory_order_release);
				}
				op->_destroy_down();
				if (break_after)
				{
					::stdexec::set_stopped(::std::move(op->_up_rcvr));
				}
				else
				{
					::stdexec::set_value(::std::move(op->_up_rcvr));
				}
			}

			constexpr auto set_stopped() noexcept -> void
			{
				auto* op = _op;
				op->_remaining->store(0, ::std::memory_order_release);
				op->_destroy_down();
				::stdexec::set_stopped(::std::move(op->_up_rcvr));
			}

			[[nodiscard]] constexpr auto get_env() const noexcept
				-> ::stdexec::env_of_t<UpNextRcvr>
			{
				return ::stdexec::get_env(_op->_up_rcvr);
			}
		};

		using down_op_t = ::stdexec::connect_result_t<DownNextSender, inner_rcvr>;

		constexpr take_next_op(
			::std::atomic<::std::size_t>* remaining,
			::std::atomic<bool>* broke_by_take,
			::std::optional<DownNextSender>&& down_next,
			bool break_after,
			UpNextRcvr&& up_rcvr)
			noexcept(
				::std::is_nothrow_move_constructible_v<UpNextRcvr>
				&& _sequence::nothrow_connectable_to<DownNextSender, inner_rcvr>)
			: _remaining{ remaining }
			, _broke_by_take{ broke_by_take }
			, _up_rcvr{ ::std::move(up_rcvr) }
			, _break_after{ break_after }
			, _active{ down_next.has_value() }
		{
			if (_active)
			{
				_down_op.construct_from(
					::stdexec::connect,
					::std::move(*down_next),
					inner_rcvr{ this });
			}
		}

		take_next_op(take_next_op&&) = delete;
		auto operator=(take_next_op&&) -> take_next_op& = delete;

		constexpr ~take_next_op() noexcept
		{
			_destroy_down();
		}

		constexpr auto _destroy_down() noexcept -> void
		{
			if (_active)
			{
				_active = false;
				_down_op.destroy();
			}
		}

		constexpr auto start() & noexcept -> void
		{
			if (_active)
			{
				::stdexec::start(_down_op.get());
			}
			else
			{
				_broke_by_take->store(true, ::std::memory_order_release);
				::stdexec::set_stopped(::std::move(_up_rcvr));
			}
		}

		::std::atomic<::std::size_t>* _remaining;
		::std::atomic<bool>* _broke_by_take;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS UpNextRcvr _up_rcvr;
		bool _break_after{ false };
		bool _active{ false };
		_sequence::storage_slot<down_op_t> _down_op{};
	};

	template <class DownNextSender>
	struct take_next_sender
	{
		using sender_concept = ::stdexec::sender_tag;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		::std::atomic<::std::size_t>* _remaining;
		::std::atomic<bool>* _broke_by_take;
		::std::optional<DownNextSender> _down_next{};
		bool _break_after{ false };

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<>
		{
			return {};
		}

		template <::stdexec::receiver UpNextRcvr>
		[[nodiscard]] constexpr auto connect(UpNextRcvr up_rcvr) &&
			noexcept(::std::is_nothrow_constructible_v<
				take_next_op<DownNextSender, UpNextRcvr>,
				::std::atomic<::std::size_t>*,
				::std::atomic<bool>*,
				::std::optional<DownNextSender>&&,
				bool,
				UpNextRcvr&&>)
			-> take_next_op<DownNextSender, UpNextRcvr>
		{
			return {
				_remaining,
				_broke_by_take,
				::std::move(_down_next),
				_break_after,
				::std::move(up_rcvr)
			};
		}
	};

	template <class Rcvr>
	struct take_state_base
	{
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
		::std::atomic<::std::size_t> _remaining;
		::std::atomic<bool> _broke_by_take{ false };
	};

	template <class Rcvr>
	struct take_seq_rcvr
	{
		using receiver_concept = ::stdexec::receiver_tag;

		take_state_base<Rcvr>* _state;

		template <::stdexec::sender Item>
			requires requires(Rcvr& r, Item&& item) {
				::exec::set_next(r, ::std::forward<Item>(item));
			}
		[[nodiscard]] constexpr auto set_next(Item&& item) &
			noexcept(noexcept(::exec::set_next(_state->_rcvr, ::std::forward<Item>(item)))
				&& ::std::is_nothrow_move_constructible_v<::exec::next_sender_of_t<Rcvr, Item>>)
			-> take_next_sender<::exec::next_sender_of_t<Rcvr, Item>>
		{
			using down_next_t = ::exec::next_sender_of_t<Rcvr, Item>;
			// 使用原子 CAS 抢占配额，同时兼容顺序与并发（如 exec::merge）的 set_next 调用。
			auto cur = _state->_remaining.load(::std::memory_order_relaxed);
			while (cur > 0)
			{
				if (_state->_remaining.compare_exchange_weak(
						cur,
						cur - 1,
						::std::memory_order_acq_rel,
						::std::memory_order_relaxed))
				{
					bool const is_last = (cur == 1);
					return take_next_sender<down_next_t>{
						&_state->_remaining,
						&_state->_broke_by_take,
						::std::optional<down_next_t>{
							::std::in_place,
							::exec::set_next(_state->_rcvr, ::std::forward<Item>(item))
						},
						is_last
					};
				}
			}
			return take_next_sender<down_next_t>{
				&_state->_remaining,
				&_state->_broke_by_take,
				::std::nullopt,
				true
			};
		}

		constexpr auto set_value() noexcept -> void
		{
			::stdexec::set_value(::std::move(_state->_rcvr));
		}

		template <class Error>
		constexpr auto set_error(Error&& err) noexcept -> void
		{
			::stdexec::set_error(::std::move(_state->_rcvr), ::std::forward<Error>(err));
		}

		constexpr auto set_stopped() noexcept -> void
		{
			// 若上游（如 exec::merge）因 take 主动中断而发出 set_stopped，
			// 且外部 stop_token 未请求取消，则按序列协议转为 set_value 正常结束。
			if (_state->_broke_by_take.load(::std::memory_order_acquire))
			{
				_sequence::set_value_unless_stopped(::std::move(_state->_rcvr));
			}
			else if constexpr (::std::invocable<::stdexec::set_stopped_t, Rcvr>)
			{
				::stdexec::set_stopped(::std::move(_state->_rcvr));
			}
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr>
		{
			return ::stdexec::get_env(_state->_rcvr);
		}
	};

	template <class Seq, class Rcvr>
	struct take_op : take_state_base<Rcvr>
	{
		using operation_state_concept = ::stdexec::operation_state_tag;
		using base_t = take_state_base<Rcvr>;
		using seq_rcvr_t = take_seq_rcvr<Rcvr>;
		using sub_op_t = ::exec::subscribe_result_t<Seq, seq_rcvr_t>;

		constexpr take_op(Seq&& seq, ::std::size_t n, Rcvr&& rcvr)
			noexcept(
				::std::is_nothrow_move_constructible_v<Rcvr>
				&& noexcept(::exec::subscribe(::std::forward<Seq>(seq), seq_rcvr_t{ this })))
			: base_t{ ::std::move(rcvr), n }
			, _sub_op{ ::exec::subscribe(::std::forward<Seq>(seq), seq_rcvr_t{ this }) }
		{}

		take_op(take_op&&) = delete;
		auto operator=(take_op&&) -> take_op& = delete;

		constexpr auto start() & noexcept -> void
		{
			::stdexec::start(_sub_op);
		}

		sub_op_t _sub_op;
	};

	template <class Seq>
	struct take_sender
	{
		using sender_concept = ::exec::sequence_sender_tag;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Seq _seq;
		::std::size_t _count{};

		[[nodiscard]] constexpr auto get_env() const& noexcept -> decltype(auto)
		{
			return ::stdexec::get_env(_seq);
		}

		constexpr auto get_env() const&& = delete;

		template <class Self, class... Env>
		[[nodiscard]] static consteval auto get_item_types()
		{
			return ::exec::get_item_types<_sequence::copy_cvref_t<Self, Seq>, Env...>();
		}

		template <class Self, class Env>
		[[nodiscard]] static consteval auto get_completion_signatures()
		{
			using child_t = _sequence::copy_cvref_t<Self, Seq>;
			if constexpr (::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>)
			{
				return _sequence::sequence_only_completion_signatures<child_t, Env>();
			}
			else
			{
				if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<Env>>)
				{
					return ::stdexec::completion_signatures<::stdexec::set_value_t()>{};
				}
				else
				{
					return ::stdexec::completion_signatures<
						::stdexec::set_value_t(),
						::stdexec::set_stopped_t()>{};
				}
			}
		}

		template <class Self>
			requires (::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>
				&& ::stdexec::sender_in<_sequence::copy_cvref_t<Self, Seq>>)
		[[nodiscard]] static consteval auto get_completion_signatures()
		{
			return _sequence::sequence_only_completion_signatures<_sequence::copy_cvref_t<Self, Seq>>();
		}

		template <class Self, ::stdexec::receiver Rcvr>
			requires (::std::is_rvalue_reference_v<Self&&> || ::std::copy_constructible<Seq>)
				&& (_sequence::subscribable_to<_sequence::copy_cvref_t<Self, Seq>, take_seq_rcvr<Rcvr>>
					|| !::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>)
		[[nodiscard]] constexpr auto subscribe(this Self&& self, Rcvr rcvr)
			noexcept(::std::is_nothrow_constructible_v<
				take_op<_sequence::copy_cvref_t<Self, Seq>, Rcvr>,
				_sequence::copy_cvref_t<Self, Seq>,
				::std::size_t,
				Rcvr&&>)
			-> take_op<_sequence::copy_cvref_t<Self, Seq>, Rcvr>
		{
			return { ::std::forward<Self>(self)._seq, self._count, ::std::move(rcvr) };
		}
	};

	struct take_pipeable : ::stdexec::sender_adaptor_closure<take_pipeable>
	{
		::std::size_t _count{};

		template <::stdexec::sender Seq>
		[[nodiscard]] constexpr auto operator()(Seq&& seq) const
			noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<Seq>, Seq&&>)
			-> take_sender<::std::remove_cvref_t<Seq>>
		{
			return { ::std::forward<Seq>(seq), _count };
		}
	};
}

struct take_t
{
	template <::stdexec::sender Seq>
	[[nodiscard]] constexpr static auto operator()(Seq&& seq, ::std::size_t count)
		noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<Seq>, Seq&&>)
		-> _sequence_take::take_sender<::std::remove_cvref_t<Seq>>
	{
		return { ::std::forward<Seq>(seq), count };
	}

	[[nodiscard]] constexpr static auto operator()(::std::size_t count) noexcept
		-> _sequence_take::take_pipeable
	{
		return { {}, count };
	}
};

inline constexpr take_t take{};

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

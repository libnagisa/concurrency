#pragma once

#include "./common.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 精炼的 take(n) 序列组合子：原子计数天然兼容多槽并行 next_op，复用库内 manual_lifetime。
template <class SeqSender>
struct take_sequence_sender
{
	using sender_concept = ::exec::sequence_sender_tag;

	SeqSender _upstream;
	::std::size_t _limit;

	template <class Env>
	[[nodiscard]] consteval static auto get_item_types(Env const&) noexcept
		-> ::exec::item_types_of_t<SeqSender, Env>
	{
		return {};
	}

	template <class Env>
	[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
		-> ::stdexec::completion_signatures_of_t<SeqSender, Env>
	{
		return {};
	}

	template <class SeqRcvr>
	struct take_state
	{
		using receiver_concept = ::stdexec::receiver_t;

		SeqRcvr _rcvr;
		::std::size_t _limit;
		::std::atomic<::std::size_t> _taken{ 0 };

		template <class InnerNextSender>
		struct counting_next_sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<
				::stdexec::set_value_t(),
				::stdexec::set_stopped_t()>;

			InnerNextSender _inner;
			bool _is_last;

			template <class Env>
			[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
				-> completion_signatures
			{
				return {};
			}

			template <class OuterRcvr>
			struct wrap_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				NAGISA_SEQ_NO_UNIQUE_ADDRESS OuterRcvr _rcvr;
				bool _is_last;

				[[nodiscard]] constexpr auto get_env() const noexcept -> decltype(::stdexec::get_env(_rcvr))
				{
					return ::stdexec::get_env(_rcvr);
				}

				auto set_value() && noexcept -> void
				{
					if (_is_last)
						::stdexec::set_stopped(::std::move(_rcvr));
					else
						::stdexec::set_value(::std::move(_rcvr));
				}

				auto set_stopped() && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(_rcvr));
				}
			};

			template <::stdexec::receiver OuterRcvr>
			[[nodiscard]] auto connect(OuterRcvr&& rcvr) &&
			{
				return ::stdexec::connect(
					::std::move(_inner),
					wrap_rcvr<::std::remove_cvref_t<OuterRcvr>>{ ::std::forward<OuterRcvr>(rcvr), _is_last });
			}
		};

		template <class InnerNextSender>
		struct maybe_next_sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<
				::stdexec::set_value_t(),
				::stdexec::set_stopped_t()>;

			::std::optional<counting_next_sender<InnerNextSender>> _active{};

			template <class Env>
			[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
				-> completion_signatures
			{
				return {};
			}

			template <class OuterRcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				using inner_op_t = ::stdexec::connect_result_t<counting_next_sender<InnerNextSender>, OuterRcvr>;

				manual_lifetime<inner_op_t> _inner_op{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS OuterRcvr _rcvr{};
				bool _has_inner{ false };

				op(::std::optional<counting_next_sender<InnerNextSender>>&& active, OuterRcvr&& rcvr)
					: _rcvr(::std::move(rcvr))
					, _has_inner(active.has_value())
				{
					if (_has_inner)
					{
						_inner_op.construct_from([&]() {
							return ::stdexec::connect(::std::move(*active), ::std::move(_rcvr));
						});
					}
				}

				op(op const&) = delete;
				auto operator=(op const&) -> op& = delete;

				~op() noexcept
				{
					if (_has_inner)
						_inner_op.destroy();
				}

				auto start() & noexcept -> void
				{
					if (_has_inner)
						::stdexec::start(_inner_op.get());
					else
						::stdexec::set_stopped(::std::move(_rcvr));
				}
			};

			template <::stdexec::receiver OuterRcvr>
			[[nodiscard]] auto connect(OuterRcvr&& rcvr) &&
			{
				return op<::std::remove_cvref_t<OuterRcvr>>{ ::std::move(_active), ::std::forward<OuterRcvr>(rcvr) };
			}
		};

		template <::stdexec::sender ItemSender>
		auto set_next(ItemSender&& item)
		{
			using inner_next_t = ::exec::next_sender_of_t<SeqRcvr, ItemSender>;
			auto prev = _taken.load(::std::memory_order_acquire);
			while (true)
			{
				if (prev >= _limit)
					return maybe_next_sender<inner_next_t>{ ::std::nullopt };
				if (_taken.compare_exchange_weak(
						prev, prev + 1u, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
				{
					return maybe_next_sender<inner_next_t>{
						counting_next_sender<inner_next_t>{
							::exec::set_next(_rcvr, ::std::forward<ItemSender>(item)),
							prev + 1u == _limit
						}
					};
				}
			}
		}
	};

	template <class SeqRcvr>
	struct op_state
	{
		using operation_state_concept = ::stdexec::operation_state_t;

		struct proxy_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			take_state<SeqRcvr>* _state;

			[[nodiscard]] constexpr auto get_env() const noexcept -> decltype(::stdexec::get_env(_state->_rcvr))
			{
				return ::stdexec::get_env(_state->_rcvr);
			}

			template <::stdexec::sender ItemSender>
			auto set_next(ItemSender&& item)
			{
				return _state->set_next(::std::forward<ItemSender>(item));
			}

			auto set_value() && noexcept -> void { ::stdexec::set_value(::std::move(_state->_rcvr)); }
			auto set_stopped() && noexcept -> void { ::stdexec::set_stopped(::std::move(_state->_rcvr)); }
			template <class E>
			auto set_error(E&& e) && noexcept -> void { ::stdexec::set_error(::std::move(_state->_rcvr), ::std::forward<E>(e)); }
		};

		using inner_op_t = decltype(::exec::subscribe(::std::declval<SeqSender&&>(), ::std::declval<proxy_rcvr>()));

		take_state<SeqRcvr> _state;
		manual_lifetime<inner_op_t> _inner{};
		SeqSender _upstream;
		bool _active{ false };

		op_state(SeqSender&& upstream, SeqRcvr&& rcvr, ::std::size_t limit)
			: _state{ ::std::move(rcvr), limit, {} }
			, _upstream(::std::move(upstream))
		{}

		op_state(op_state const&) = delete;
		auto operator=(op_state const&) -> op_state& = delete;

		~op_state() noexcept
		{
			if (_active)
				_inner.destroy();
		}

		auto start() & noexcept -> void
		{
			if (_state._limit == 0)
			{
				set_value_unless_stopped(_state._rcvr);
				return;
			}
			_inner.construct_from([&]() {
				return ::exec::subscribe(::std::move(_upstream), proxy_rcvr{ ::std::addressof(_state) });
			});
			_active = true;
			::stdexec::start(_inner.get());
		}
	};

	template <class SeqRcvr>
	auto subscribe(SeqRcvr&& rcvr) && -> op_state<::std::remove_cvref_t<SeqRcvr>>
	{
		return op_state<::std::remove_cvref_t<SeqRcvr>>{
			::std::move(_upstream),
			::std::forward<SeqRcvr>(rcvr),
			_limit
		};
	}
};

struct take_adaptor_closure
{
	::std::size_t _limit;

	template <class SeqSender>
	[[nodiscard]] constexpr auto operator()(SeqSender&& snd) const
		-> take_sequence_sender<::std::remove_cvref_t<SeqSender>>
	{
		return { ::std::forward<SeqSender>(snd), _limit };
	}

	template <class SeqSender>
	[[nodiscard]] friend constexpr auto operator|(SeqSender&& snd, take_adaptor_closure self)
		-> take_sequence_sender<::std::remove_cvref_t<SeqSender>>
	{
		return self(::std::forward<SeqSender>(snd));
	}
};

struct take_t
{
	[[nodiscard]] constexpr auto operator()(::std::size_t limit) const noexcept -> take_adaptor_closure
	{
		return { limit };
	}

	template <class SeqSender>
	[[nodiscard]] constexpr auto operator()(SeqSender&& snd, ::std::size_t limit) const
		-> take_sequence_sender<::std::remove_cvref_t<SeqSender>>
	{
		return { ::std::forward<SeqSender>(snd), limit };
	}
};

inline constexpr take_t take{};

NAGISA_BUILD_LIB_DETAIL_END

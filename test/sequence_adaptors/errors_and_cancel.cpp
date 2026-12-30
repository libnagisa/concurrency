#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <array>
#include <exception>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <vector>

#include <doctest/doctest.h>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/iterate.hpp>
#include <exec/sequence/transform_each.hpp>

#include <nagisa/concurrency/_with_result_of.h>
#include <nagisa/concurrency/sequence/take.h>
#include <nagisa/concurrency/sequence/filter.h>
#include <nagisa/concurrency/sequence/exception.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	struct custom_error
	{
		int code;
	};

	struct failing_item_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just_error(custom_error{ 0 }));
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		int code{};

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { ::stdexec::set_value(::std::move(op->rcvr)); }
				void set_stopped() noexcept
				{
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			int code;
			::std::optional<next_op_t> active_op{};

			void start() & noexcept
			{
				active_op.emplace(nc::details::with_result_of{
					[&]() noexcept {
						return ::stdexec::connect(
							::exec::set_next(rcvr, ::stdexec::just_error(custom_error{ code })),
							next_rcvr{ this });
					}
				});
				::stdexec::start(*active_op);
			}
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), code, ::std::nullopt };
		}
	};

	struct failing_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_types = ::exec::item_types<decltype(::stdexec::just(int{}))>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_error_t(custom_error)>;

		int code{};

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;
			Rcvr rcvr;
			int code;

			void start() & noexcept
			{
				::stdexec::set_error(::std::move(rcvr), custom_error{ code });
			}
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), code };
		}
	};

	struct stopped_item_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just_stopped());
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { ::stdexec::set_value(::std::move(op->rcvr)); }
				void set_stopped() noexcept
				{
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			::std::optional<next_op_t> active_op{};

			void start() & noexcept
			{
				active_op.emplace(nc::details::with_result_of{
					[&]() noexcept {
						return ::stdexec::connect(
							::exec::set_next(rcvr, ::stdexec::just_stopped()),
							next_rcvr{ this });
					}
				});
				::stdexec::start(*active_op);
			}
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), ::std::nullopt };
		}
	};

	struct outcome
	{
		int values{ 0 };
		int stopped{ 0 };
		int custom_err{ 0 };
		bool has_eptr{ false };
	};

	struct probe_receiver
	{
		using receiver_concept = ::stdexec::receiver_tag;
		outcome* out;
		::stdexec::inplace_stop_token token{};

		void set_value() noexcept { ++out->values; }
		void set_stopped() noexcept { ++out->stopped; }
		void set_error(custom_error e) noexcept { out->custom_err = e.code; }
		void set_error(::std::exception_ptr) noexcept { out->has_eptr = true; }

		auto get_env() const noexcept
		{
			return ::stdexec::prop{ ::stdexec::get_stop_token, token };
		}
	};

	struct throwing_next_receiver
	{
		using receiver_concept = ::stdexec::receiver_tag;
		outcome* out;

		template <::stdexec::sender Item>
		auto set_next(Item&&) -> decltype(::stdexec::just())
		{
			throw ::std::runtime_error("set_next boom");
		}

		void set_value() noexcept { ++out->values; }
		void set_stopped() noexcept { ++out->stopped; }
		void set_error(::std::exception_ptr) noexcept { out->has_eptr = true; }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};
}

TEST_CASE("error propagation: item errors and sequence errors through take and filter")
{
	// 单项错误依次穿透 filter -> take -> transform_each | ignore_all_values
	{
		outcome out{};
		auto sndr = failing_item_sequence{ 77 }
			| nc::filter([](auto&&...) noexcept { return true; })
			| nc::take(5)
			| ::exec::transform_each(::stdexec::then([](auto&&...) noexcept {}))
			| ::exec::ignore_all_values();
		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out });
		::stdexec::start(op);
		CHECK(out.values == 0);
		CHECK(out.stopped == 0);
		CHECK(out.custom_err == 77);
	}

	// 序列级错误依次穿透 take -> filter -> transform_each | ignore_all_values
	{
		outcome out{};
		auto sndr = failing_sequence{ 55 }
			| nc::take(3)
			| nc::filter([](int) noexcept { return true; })
			| ::exec::transform_each(::stdexec::then([](int) noexcept {}))
			| ::exec::ignore_all_values();
		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out });
		::stdexec::start(op);
		CHECK(out.values == 0);
		CHECK(out.stopped == 0);
		CHECK(out.custom_err == 55);
	}

	// 单项 set_stopped 穿透 filter -> transform_each | ignore_all_values
	{
		outcome out{};
		auto sndr = stopped_item_sequence{}
			| nc::filter([](auto&&...) noexcept { return true; })
			| ::exec::transform_each(::stdexec::then([](auto&&...) noexcept {}))
			| ::exec::ignore_all_values();
		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out });
		::stdexec::start(op);
		CHECK(out.values == 0);
		CHECK(out.stopped == 1);
	}
}

TEST_CASE("exception safety: throwing predicate in filter and throwing callback in transform_each")
{
	// filter 谓词抛出异常
	{
		::std::vector<int> seen;
		auto sndr = ::exec::iterate(::std::views::iota(0, 10))
			| nc::filter([](int x) -> bool {
				if (x == 3) throw ::std::runtime_error("pred boom");
				return x % 2 == 0;
			}, nc::catch_exceptions)
			| ::exec::transform_each(::stdexec::then([&](int x) { seen.push_back(x); }))
			| ::exec::ignore_all_values();

		CHECK_THROWS_AS(::stdexec::sync_wait(::std::move(sndr)), ::std::runtime_error);
		CHECK(seen == ::std::vector<int>{ 0, 2 });
	}

	// 下游 transform_each(then) 回调抛出异常
	{
		::std::vector<int> seen;
		auto sndr = ::exec::iterate(::std::views::iota(0, 10))
			| nc::take(5)
			| ::exec::transform_each(::stdexec::then([&](int x) {
				if (x == 2) throw ::std::runtime_error("fn boom");
				seen.push_back(x);
			}))
			| ::exec::ignore_all_values();

		CHECK_THROWS_AS(::stdexec::sync_wait(::std::move(sndr)), ::std::runtime_error);
		CHECK(seen == ::std::vector<int>{ 0, 1 });
	}

	// filter 下游的 set_next 抛出异常
	{
		outcome out{};
		auto seq = ::exec::iterate(::std::array{ 1, 2, 3 })
			| nc::filter([](int) noexcept { return true; }, nc::catch_exceptions);
		auto op = ::exec::subscribe(::std::move(seq), throwing_next_receiver{ &out });
		::stdexec::start(op);
		CHECK(out.has_eptr);
		CHECK(out.values == 0);
	}

	// take 下游的 set_next 抛出异常（由上游 iterate 捕获并上抛）
	{
		outcome out{};
		auto seq = ::exec::iterate(::std::array{ 1, 2, 3 }) | nc::take(2);
		auto op = ::exec::subscribe(::std::move(seq), throwing_next_receiver{ &out });
		::stdexec::start(op);
		CHECK(out.has_eptr);
		CHECK(out.values == 0);
	}
}

TEST_CASE("stop_token cancellation: pre-stopped and mid-stream stop")
{
	// 启动前即已请求取消
	{
		::stdexec::inplace_stop_source stop_src;
		stop_src.request_stop();

		outcome out{};
		::std::vector<int> seen;
		auto sndr = ::exec::iterate(::std::views::iota(0, 10))
			| nc::filter([](int x) noexcept { return x % 2 == 0; })
			| nc::take(5)
			| ::exec::transform_each(::stdexec::then([&](int x) { seen.push_back(x); }))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out, stop_src.get_token() });
		::stdexec::start(op);
		CHECK(out.values == 0);
		CHECK(out.stopped == 1);
		CHECK(seen.empty());
	}

	// 在下游回调中途触发取消
	{
		::stdexec::inplace_stop_source stop_src;
		outcome out{};
		::std::vector<int> seen;

		auto sndr = ::exec::iterate(::std::views::iota(0, 10))
			| nc::filter([](int x) noexcept { return x % 2 == 0; })
			| nc::take(10)
			| ::exec::transform_each(::stdexec::then([&](int x) {
				seen.push_back(x);
				if (x == 4) stop_src.request_stop();
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out, stop_src.get_token() });
		::stdexec::start(op);
		CHECK(out.values == 0);
		CHECK(out.stopped == 1);
		CHECK(seen == ::std::vector<int>{ 0, 2, 4 });
	}

	// 未请求 stop_token 时，下游 take 主动中断必须以 set_value 结束而非 set_stopped
	{
		::stdexec::inplace_stop_source stop_src;
		outcome out{};
		::std::vector<int> seen;

		auto sndr = ::exec::iterate(::std::views::iota(0, 10))
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int x) { seen.push_back(x); }))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(sndr), probe_receiver{ &out, stop_src.get_token() });
		::stdexec::start(op);
		CHECK(out.values == 1);
		CHECK(out.stopped == 0);
		CHECK(seen == ::std::vector<int>{ 0, 1, 2 });
	}
}

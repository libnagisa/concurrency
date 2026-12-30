#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/empty_sequence.hpp>
#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/iterate.hpp>
#include <exec/sequence/merge.hpp>
#include <exec/sequence/transform_each.hpp>

#include <nagisa/concurrency/_with_result_of.h>
#include <nagisa/concurrency/sequence/take.h>
#include <nagisa/concurrency/sequence/filter.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 发送只移动类型 std::unique_ptr<int> 的自定义序列
	struct move_only_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just(::std::unique_ptr<int>{}));
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		::std::vector<int> values;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { op->emit_next(); }
				void set_stopped() noexcept
				{
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			::std::vector<int> values;
			::std::size_t idx{ 0 };
			::std::optional<next_op_t> active_op{};

			void emit_next() noexcept
			{
				if (idx >= values.size())
				{
					active_op.reset();
					::stdexec::set_value(::std::move(rcvr));
					return;
				}
				auto ptr = ::std::make_unique<int>(values[idx++]);
				active_op.reset();
				active_op.emplace(::nagisa::concurrency::details::with_result_of{
					[&]() noexcept {
						return ::stdexec::connect(
							::exec::set_next(rcvr, ::stdexec::just(::std::move(ptr))),
							next_rcvr{ this });
					}
				});
				::stdexec::start(*active_op);
			}

			void start() & noexcept { emit_next(); }
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) && -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), ::std::move(values), 0, ::std::nullopt };
		}
	};

	// 发送空值项（stdexec::just()）的自定义序列
	struct void_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just());
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		::std::size_t count{};

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { op->emit_next(); }
				void set_stopped() noexcept
				{
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			::std::size_t remaining;
			::std::optional<next_op_t> active_op{};

			void emit_next() noexcept
			{
				if (remaining == 0)
				{
					active_op.reset();
					::stdexec::set_value(::std::move(rcvr));
					return;
				}
				--remaining;
				active_op.reset();
				active_op.emplace(::nagisa::concurrency::details::with_result_of{
					[&]() noexcept {
						return ::stdexec::connect(
							::exec::set_next(rcvr, ::stdexec::just()),
							next_rcvr{ this });
					}
				});
				::stdexec::start(*active_op);
			}

			void start() & noexcept { emit_next(); }
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), count, ::std::nullopt };
		}
	};

	// 发送多参数项 (int, int) 的自定义序列
	struct pair_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just(int{}, int{}));
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		::std::size_t count{};

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { op->emit_next(); }
				void set_stopped() noexcept
				{
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			::std::size_t cur{ 0 };
			::std::size_t count{};
			::std::optional<next_op_t> active_op{};

			void emit_next() noexcept
			{
				if (cur >= count)
				{
					active_op.reset();
					::stdexec::set_value(::std::move(rcvr));
					return;
				}
				int a = static_cast<int>(cur);
				int b = static_cast<int>(cur * 10);
				++cur;
				active_op.reset();
				active_op.emplace(::nagisa::concurrency::details::with_result_of{
					[&]() noexcept {
						return ::stdexec::connect(
							::exec::set_next(rcvr, ::stdexec::just(a, b)),
							next_rcvr{ this });
					}
				});
				::stdexec::start(*active_op);
			}

			void start() & noexcept { emit_next(); }
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), 0, count, ::std::nullopt };
		}
	};
}

TEST_CASE("take: concept compliance and zero-item break")
{
	auto seq = ::exec::iterate(::std::views::iota(0, 10)) | nc::take(0);
	static_assert(::exec::sequence_sender_in<decltype(seq), ::stdexec::env<>>);

	::std::vector<int> seen;
	auto res = ::stdexec::sync_wait(
		::std::move(seq)
		| ::exec::transform_each(::stdexec::then([&](int v) noexcept { seen.push_back(v); }))
		| ::exec::ignore_all_values());
	REQUIRE(res.has_value());
	CHECK(seen.empty());

	// 对 empty_sequence 执行 take(0)
	int empty_calls = 0;
	auto res2 = ::stdexec::sync_wait(
		::exec::empty_sequence()
		| nc::take(0)
		| ::exec::transform_each(::stdexec::then([&]() noexcept { ++empty_calls; }))
		| ::exec::ignore_all_values());
	REQUIRE(res2.has_value());
	CHECK(empty_calls == 0);

	// 对普通单值 sender 执行 take(0)
	int plain_calls = 0;
	auto res3 = ::stdexec::sync_wait(
		::stdexec::just(42)
		| nc::take(0)
		| ::exec::transform_each(::stdexec::then([&](int) noexcept { ++plain_calls; }))
		| ::exec::ignore_all_values());
	REQUIRE(res3.has_value());
	CHECK(plain_calls == 0);
}

TEST_CASE("take: fewer, equal, and more items than N")
{
	// 项数多于 N
	{
		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::views::iota(1, 10))
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 1, 2, 3 });
	}

	// 项数恰好等于 N
	{
		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::array{ 10, 20, 30 })
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 10, 20, 30 });
	}

	// 项数少于 N
	{
		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::array{ 7, 8 })
			| nc::take(10)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 7, 8 });
	}

	// 对普通单值 sender 执行 take(1)
	{
		int val = 0;
		auto res = ::stdexec::sync_wait(
			::stdexec::just(99)
			| nc::take(1)
			| ::exec::transform_each(::stdexec::then([&](int v) noexcept { val = v; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(val == 99);
	}
}

TEST_CASE("take: breaks immediately after N-th item without requesting (N+1)-th")
{
	// 验证 take(4) 在第 4 项完成后立即中断，不会多解引用第 5 项
	int derefs = 0;
	auto view = ::std::views::iota(0, 100) | ::std::views::transform([&](int x) {
		++derefs;
		return x * 2;
	});
	::std::vector<int> seen;
	auto res = ::stdexec::sync_wait(
		nc::take(::exec::iterate(view), 4)
		| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
		| ::exec::ignore_all_values());
	REQUIRE(res.has_value());
	CHECK(seen == ::std::vector<int>{ 0, 2, 4, 6 });
	CHECK(derefs == 4);
}

TEST_CASE("filter: basic predicates, empty, all-pass, none-pass, plain sender")
{
	// 过滤偶数
	{
		auto seq = ::exec::iterate(::std::views::iota(0, 10))
			| nc::filter([](int x) noexcept { return x % 2 == 0; });
		static_assert(::exec::sequence_sender_in<decltype(seq), ::stdexec::env<>>);

		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 0, 2, 4, 6, 8 });
	}

	// 全部不满足条件
	{
		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::array{ 1, 3, 5 })
			| nc::filter([](int x) noexcept { return x % 2 == 0; })
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen.empty());
	}

	// 空序列
	{
		int calls = 0;
		auto res = ::stdexec::sync_wait(
			::exec::empty_sequence()
			| nc::filter([](auto&&...) noexcept { return true; })
			| ::exec::transform_each(::stdexec::then([&](auto&&...) noexcept { ++calls; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(calls == 0);
	}

	// 普通单值 sender：匹配与不匹配两种情况
	{
		int sum = 0;
		CHECK(::stdexec::sync_wait(
			::stdexec::just(42)
			| nc::filter([](int x) noexcept { return x > 10; })
			| ::exec::transform_each(::stdexec::then([&](int x) noexcept { sum += x; }))
			| ::exec::ignore_all_values()).has_value());
		CHECK(sum == 42);

		CHECK(::stdexec::sync_wait(
			::stdexec::just(5)
			| nc::filter([](int x) noexcept { return x > 10; })
			| ::exec::transform_each(::stdexec::then([&](int x) noexcept { sum += x; }))
			| ::exec::ignore_all_values()).has_value());
		CHECK(sum == 42);
	}
}

TEST_CASE("filter & take: move-only, void, and multi-arg items")
{
	// 只移动类型 unique_ptr<int> 依次经过 filter -> take -> transform_each | ignore_all_values
	{
		::std::vector<int> seen;
		auto res = ::stdexec::sync_wait(
			move_only_sequence{ { 1, 2, 3, 4, 5, 6 } }
			| nc::filter([](::std::unique_ptr<int> const& p) noexcept { return p && (*p % 2 == 0); })
			| nc::take(2)
			| ::exec::transform_each(::stdexec::then([&](::std::unique_ptr<int> p) {
				REQUIRE(p != nullptr);
				seen.push_back(*p);
			}))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 2, 4 });
	}

	// 空值项（void）
	{
		int toggle = 0;
		int accepted = 0;
		auto res = ::stdexec::sync_wait(
			void_sequence{ 6 }
			| nc::filter([&]() noexcept { return (++toggle % 2) == 1; })
			| ::exec::transform_each(::stdexec::then([&]() noexcept { ++accepted; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(toggle == 6);
		CHECK(accepted == 3);
	}

	// 多参数项 (int, int)
	{
		::std::vector<int> sums;
		auto res = ::stdexec::sync_wait(
			pair_sequence{ 5 }
			| nc::filter([](int a, int b) noexcept { return a >= 2 && b <= 30; })
			| ::exec::transform_each(::stdexec::then([&](int a, int b) { sums.push_back(a + b); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(sums == ::std::vector<int>{ 22, 33 });
	}
}

TEST_CASE("filter & take: reusable const& sequence sender")
{
	int count = 0;
	auto seq = ::exec::iterate(::std::array{ 1, 2, 3, 4, 5 })
		| nc::filter([](int x) noexcept { return x % 2 == 1; })
		| nc::take(2);

	static_assert(::exec::sequence_sender_in<decltype(seq), ::stdexec::env<>>);
	auto run_once = [&]() {
		return ::stdexec::sync_wait(
			seq
			| ::exec::transform_each(::stdexec::then([&](int x) noexcept { count += x; }))
			| ::exec::ignore_all_values());
	};
	CHECK(run_once().has_value());
	CHECK(count == 4);
	// 通过 const& 再次订阅并运行，验证可复用性
	CHECK(run_once().has_value());
	CHECK(count == 8);
}

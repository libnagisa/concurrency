#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <array>
#include <atomic>
#include <cstddef>
#include <ranges>
#include <vector>

#include <doctest/doctest.h>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/iterate.hpp>
#include <exec/sequence/merge.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/static_thread_pool.hpp>

#include <nagisa/concurrency/sequence/take.h>
#include <nagisa/concurrency/sequence/filter.h>

namespace nc = ::nagisa::concurrency;

TEST_CASE("pipeable composition: iterate | take | filter and filter | take with transform_each | ignore_all_values")
{
	// 先 take 后 filter
	{
		::std::vector<int> out;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::views::iota(1, 20))
			| nc::take(6)
			| nc::filter([](int x) noexcept { return x % 2 == 0; })
			| ::exec::transform_each(::stdexec::then([&](int x) { out.push_back(x); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(out == ::std::vector<int>{ 2, 4, 6 });
	}

	// 先 filter 后 take
	{
		::std::vector<int> out;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::views::iota(1, 100))
			| nc::filter([](int x) noexcept { return x % 3 == 0; })
			| nc::take(4)
			| ::exec::transform_each(::stdexec::then([&](int x) { out.push_back(x); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(out == ::std::vector<int>{ 3, 6, 9, 12 });
	}

	// 与 exec::transform_each 交替组合
	{
		::std::vector<int> out;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::views::iota(1, 20))
			| nc::filter([](int x) noexcept { return x % 2 == 1; })
			| ::exec::transform_each(::stdexec::then([](int x) noexcept { return x * 10; }))
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int x) { out.push_back(x); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(out == ::std::vector<int>{ 10, 30, 50 });
	}

	// 连续级联 take(5) | take(2)
	{
		::std::vector<int> out;
		auto res = ::stdexec::sync_wait(
			::exec::iterate(::std::views::iota(0, 10))
			| nc::take(5)
			| nc::take(2)
			| ::exec::transform_each(::stdexec::then([&](int x) { out.push_back(x); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(out == ::std::vector<int>{ 0, 1 });
	}

	// 组合后的可复用管道闭包
	{
		auto pipeline = nc::filter([](int x) noexcept { return x > 2; })
			| nc::take(3);

		::std::vector<int> out1;
		CHECK(::stdexec::sync_wait(
			::exec::iterate(::std::array{ 1, 2, 3, 4, 5, 6 })
			| pipeline
			| ::exec::transform_each(::stdexec::then([&](int x) { out1.push_back(x); }))
			| ::exec::ignore_all_values()).has_value());
		CHECK(out1 == ::std::vector<int>{ 3, 4, 5 });

		::std::vector<int> out2;
		CHECK(::stdexec::sync_wait(
			::exec::iterate(::std::array{ 10, 20, 30, 40 })
			| pipeline
			| ::exec::transform_each(::stdexec::then([&](int x) { out2.push_back(x); }))
			| ::exec::ignore_all_values()).has_value());
		CHECK(out2 == ::std::vector<int>{ 10, 20, 30 });
	}
}

TEST_CASE("concurrent merge with filter and take across thread pool")
{
	::exec::static_thread_pool pool{ 4 };
	auto sched = pool.get_scheduler();

	auto make_branch = [&](int base) {
		return ::exec::iterate(::std::views::iota(base, base + 50))
			| ::exec::transform_each(::stdexec::continues_on(sched));
	};

	::std::atomic<int> count{ 0 };
	auto res = ::stdexec::sync_wait(
		::exec::merge(make_branch(0), make_branch(100), make_branch(200))
		| nc::filter([](int x) noexcept { return (x % 2) == 0; })
		| nc::take(15)
		| ::exec::transform_each(::stdexec::then([&](int x) noexcept {
			CHECK((x % 2) == 0);
			count.fetch_add(1, ::std::memory_order_relaxed);
		}))
		| ::exec::ignore_all_values());
	REQUIRE(res.has_value());
	CHECK(count.load() == 15);
}

TEST_CASE("filter and take with exec::ignore_all_values")
{
	int evaluated = 0;
	auto res = ::stdexec::sync_wait(
		::exec::iterate(::std::views::iota(0, 10))
		| nc::filter([&](int x) noexcept {
			++evaluated;
			return x % 2 == 0;
		})
		| nc::take(3)
		| ::exec::ignore_all_values());
	REQUIRE(res.has_value());
	// 依次求值：0（第 1 个匹配）、1（跳过）、2（第 2 个匹配）、3（跳过）、4（第 3 个匹配并立即中断）
	CHECK(evaluated == 5);
}

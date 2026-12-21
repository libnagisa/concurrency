#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "support.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <thread>

using batch_pool = ::nc::batch_resource_pool<int, ::std::vector<int>>;
using batch_permit = batch_pool::permit;

TEST_CASE("try_acquire takes n tokens at once and returns them together")
{
	batch_pool pool{::std::vector<int>{1, 2, 3, 4}};
	auto buffer = ::std::array<int, 3>{};
	auto permit = pool.try_acquire(buffer);
	REQUIRE(permit);
	CHECK(permit->size() == 3);
	CHECK(pool._available() == 1);

	auto other = ::std::array<int, 2>{};
	CHECK_FALSE(pool.try_acquire(other));

	permit.reset();
	CHECK(pool._available() == 4);
	auto all = ::std::array<int, 4>{};
	auto again = pool.try_acquire(all);
	REQUIRE(again);
	auto sorted = all;
	::std::ranges::sort(sorted);
	CHECK(sorted == ::std::array<int, 4>{1, 2, 3, 4});
}

TEST_CASE("a waiter is completed only when enough tokens are back, FIFO")
{
	batch_pool pool{::std::vector<int>{1, 2, 3}};
	auto held_buffer = ::std::array<int, 3>{};
	auto held = pool.try_acquire(held_buffer);
	REQUIRE(held);

	auto big_buffer = ::std::array<int, 3>{};
	auto small_buffer = ::std::array<int, 1>{};
	::std::optional<batch_permit> big{};
	::std::optional<batch_permit> small{};
	auto big_done = completion::pending;
	auto small_done = completion::pending;
	auto op1 = ::stdexec::connect(pool.acquire(big_buffer), capture_receiver<batch_permit>{&big, &big_done});
	auto op2 = ::stdexec::connect(pool.acquire(small_buffer), capture_receiver<batch_permit>{&small, &small_done});
	::stdexec::start(op1);
	::stdexec::start(op2);
	CHECK(big_done == completion::pending);
	CHECK(small_done == completion::pending);

	held.reset();
	CHECK(big_done == completion::value);
	CHECK(small_done == completion::pending);
	REQUIRE(big);
	CHECK(big->size() == 3);

	big.reset();
	CHECK(small_done == completion::value);
	CHECK(pool._available() == 2);
}

TEST_CASE("a small request does not jump ahead of a blocked large one")
{
	batch_pool pool{::std::vector<int>{1, 2}};
	auto held_buffer = ::std::array<int, 1>{};
	auto held = pool.try_acquire(held_buffer);
	REQUIRE(held);

	auto big_buffer = ::std::array<int, 2>{};
	::std::optional<batch_permit> big{};
	auto big_done = completion::pending;
	auto op = ::stdexec::connect(pool.acquire(big_buffer), capture_receiver<batch_permit>{&big, &big_done});
	::stdexec::start(op);
	CHECK(big_done == completion::pending);

	auto small_buffer = ::std::array<int, 1>{};
	CHECK_FALSE(pool.try_acquire(small_buffer));

	held.reset();
	CHECK(big_done == completion::value);
}

TEST_CASE("cancelling a blocked head wakes the waiters behind it")
{
	batch_pool pool{::std::vector<int>{1, 2}};
	auto held_buffer = ::std::array<int, 1>{};
	auto held = pool.try_acquire(held_buffer);
	REQUIRE(held);

	::stdexec::inplace_stop_source source{};
	auto big_buffer = ::std::array<int, 2>{};
	::std::optional<batch_permit> big{};
	auto big_done = completion::pending;
	auto op1 = ::stdexec::connect(pool.acquire(big_buffer),
		capture_receiver<batch_permit, ::stdexec::inplace_stop_token>{&big, &big_done, source.get_token()});
	auto small_buffer = ::std::array<int, 1>{};
	::std::optional<batch_permit> small{};
	auto small_done = completion::pending;
	auto op2 = ::stdexec::connect(pool.acquire(small_buffer), capture_receiver<batch_permit>{&small, &small_done});
	::stdexec::start(op1);
	::stdexec::start(op2);
	CHECK(small_done == completion::pending);

	source.request_stop();
	CHECK(big_done == completion::stopped);
	CHECK(small_done == completion::value);
	CHECK(pool._available() == 0);
}

TEST_CASE("bounded_batch_resource_pool and co_await")
{
	::nc::bounded_batch_resource_pool<int, 4> pool{::std::in_place, ::std::from_range, ::std::vector<int>{1, 2, 3, 4}};
	auto held_buffer = ::std::array<int, 3>{};
	auto held = pool.try_acquire(held_buffer);
	REQUIRE(held);

	auto take = [&pool]() -> await_task<int> {
		auto buffer = ::std::array<int, 2>{};
		auto permit = co_await pool.acquire(buffer);
		co_return static_cast<int>(permit.size());
	};
	auto task = take();
	task.resume();
	CHECK_FALSE(task.done());
	held.reset();
	REQUIRE(task.done());
	CHECK(task.take() == 2);
	CHECK(pool._available() == 4);
}

TEST_CASE("concurrent batch acquire never over-allocates tokens")
{
	constexpr auto token_count = 5;
	constexpr auto thread_count = 4;
	constexpr auto per_thread = 2000;
	auto initial = ::std::vector<int>{};
	for (int i = 0; i < token_count; ++i)
		initial.push_back(i);
	batch_pool pool{::std::move(initial)};
	::std::atomic_int holders[token_count] = {};
	::std::atomic_int violations{0};

	auto worker = [&](int seed) {
		for (int i = 0; i < per_thread; ++i)
		{
			auto buffer = ::std::array<int, 3>{};
			auto out = ::std::span{buffer}.first(static_cast<::std::size_t>((seed + i) % 3 + 1));
			auto result = ::stdexec::sync_wait(pool.acquire(out));
			REQUIRE(result.has_value());
			auto permit = ::std::get<0>(::std::move(*result));
			for (auto id : permit.tokens())
				if (holders[id].fetch_add(1, ::std::memory_order_acq_rel) != 0)
					violations.fetch_add(1, ::std::memory_order_relaxed);
			::std::this_thread::yield();
			for (auto id : permit.tokens())
				holders[id].fetch_sub(1, ::std::memory_order_acq_rel);
		}
	};

	::std::vector<::std::thread> threads{};
	for (int i = 0; i < thread_count; ++i)
		threads.emplace_back(worker, i);
	for (auto& thread : threads)
		thread.join();

	CHECK(violations.load() == 0);
	CHECK(pool._available() == token_count);
}

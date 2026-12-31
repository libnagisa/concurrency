#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <iostream>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <vector>

#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <nagisa/concurrency/sequence.h>

namespace nc = ::nagisa::concurrency;

int main()
{
	// 场景 1：3a 零开销同步直通（emit 返回 void）。
	{
		int sum = 0;
		auto seq = nc::from_inline_callback<::std::span<int const>>([](auto em) {
			::std::array<int, 3> buf{ 1, 2, 3 };
			static_assert(::std::is_void_v<decltype(em.emit(::std::span<int const>{ buf }))>);
			em.emit(::std::span<int const>{ buf });
			em.complete();
		})
			| ::exec::transform_each(::stdexec::then([&](::std::span<int const> s) {
				for (int v : s) sum += v;
			}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		assert(sum == 6);
	}

	// 场景 2：无锁单槽忙时丢弃（emit 返回 bool）。
	{
		int total = 0;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				assert(em.emit(10));
				assert(em.emit(20));
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::drop_when_busy{},
			nc::recursion::direct{})
			| ::exec::transform_each(::stdexec::then([&](int v) { total += v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		assert(total == 30);
	}

	// 场景 3：单槽 + 有界 FIFO（默认 overflow_policy::drop_newest）+ take(4)。
	{
		::std::vector<int> out;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				for (int i = 1; i <= 10; ++i)
					(void)em.emit(i);
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<16, ::std::mutex>{})
			| nc::take(4)
			| ::exec::transform_each(::stdexec::then([&](int v) { out.push_back(v); }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		assert(out.size() == 4 && out.front() == 1 && out.back() == 4);
	}

	// 场景 4：最新值覆写（latest）+ direct_recursion + raw_sync。
	{
		int last = 0;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				(void)em.emit(42);
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::latest<::std::mutex>{},
			nc::recursion::direct{},
			nc::lifecycle::raw_sync{})
			| ::exec::transform_each(::stdexec::then([&](int v) { last = v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		assert(last == 42);
	}

	// 场景 5：3b blocking_wait（emit 返回 bool）。
	{
		::exec::static_thread_pool pool{ 1 };
		int sum = 0;
		::std::jthread producer;
		auto seq = nc::make_push_sequence<::std::span<int const>>(
			[&](auto em) {
				producer = ::std::jthread([em]() mutable {
					::std::array<int, 3> local{ 7, 8, 9 };
					assert(em.emit(::std::span<int const>{ local }));
					em.complete(/*from_callback=*/false);
				});
			},
			nc::slot::single_slot{},
			nc::backpressure::blocking_wait<nc::wait_policy::atomic_wait, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](::std::span<int const> s) {
					for (int v : s) sum += v;
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		producer.join();
		assert(sum == 24);
	}

	// 场景 6：3b blocking_backpressure + fixed_slots<2> 并行槽。
	{
		::std::atomic<int> sum{ 0 };
		::std::jthread producer;
		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				producer = ::std::jthread([em]() mutable {
					for (int i = 1; i <= 5; ++i)
						(void)em.emit(i);
					em.complete(/*from_callback=*/false);
				});
			},
			nc::slot::fixed_slots<2>{},
			nc::backpressure::blocking_backpressure<nc::wait_policy::atomic_wait, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::then([&](int v) { sum.fetch_add(v); }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		producer.join();
		assert(sum.load() == 15);
	}

	// 场景 7：外部静态池 external_slots + drop_oldest 策略类型。
	{
		alignas(::std::max_align_t) ::std::array<::std::byte, 4096> arena{};
		int sum = 0;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				for (int i = 1; i <= 3; ++i)
					(void)em.emit(i);
				em.complete();
			},
			nc::slot::external_slots{ arena, 2 },
			nc::backpressure::bounded_fifo<8, ::std::mutex, nc::queue_overflow::drop_oldest>{})
			| ::exec::transform_each(::stdexec::then([&](int v) { sum += v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		assert(sum == 6);
	}

	::std::cout << "全部 7 个零枚举核心 Policy 场景示例运行通过\n";
	return 0;
}

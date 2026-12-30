// 示例：from_callback 基础用法、标准 stdexec 管道组合与背压策略对比

#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>
#include <utility>
#include <vector>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>
#include <exec/static_thread_pool.hpp>

#include <nagisa/concurrency/sequence/from_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/filter.h>
#include <nagisa/concurrency/sequence/take.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	constexpr void verify(bool cond) noexcept
	{
		if (!cond)
			::std::abort();
	}

	// 场景 1：有限回调流 + 标准 exec::transform_each(stdexec::then(...)) | exec::ignore_all_values()
	void demo_finite_stream()
	{
		bool unregistered = false;
		::std::vector<int> received;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				for (int i = 1; i <= 5; ++i)
				{
					auto const st = emitter.try_emit(i);
					verify(st == nc::emit_status::accepted);
				}
				emitter.set_done();
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<8>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](int v) { received.push_back(v); }))
			| ::exec::ignore_all_values());

		verify(res.has_value());
		verify(unregistered);
		verify(received == ::std::vector<int>{ 1, 2, 3, 4, 5 });
		::std::cout << "[场景 1] 有限流接收完成，共 " << received.size() << " 条，已自动注销。\n";
	}

	// 场景 2：无限推送回调流配合 filter | take | transform_each(then) | ignore_all_values，达到上限后自动中断并注销
	void demo_infinite_stream_pipeline()
	{
		bool unregistered = false;
		::std::vector<int> evens;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				// 模拟外部事件源持续推送（直到 emitter 返回 closed）
				for (int i = 1; i <= 100; ++i)
				{
					if (emitter.try_emit(i) == nc::emit_status::closed)
						break;
				}
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::drop_when_busy{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| nc::filter([](int v) noexcept { return v % 2 == 0; })
			| nc::take(4)
			| ::exec::transform_each(::stdexec::then([&](int v) { evens.push_back(v); }))
			| ::exec::ignore_all_values());

		verify(res.has_value());
		verify(unregistered);
		verify(evens == ::std::vector<int>{ 2, 4, 6, 8 });
		::std::cout << "[场景 2] 无限流 filter|take(4) 结果: 2, 4, 6, 8，已触发下游中断并注销。\n";
	}

	// 场景 3：使用异步工作线程池 + latch 确定性对比三种背压策略（drop_when_busy / latest / bounded_fifo<2, drop_oldest>）
	template <class BackpressurePolicy>
	auto run_backpressure_case(BackpressurePolicy bp) -> ::std::vector<int>
	{
		::exec::static_thread_pool consumer_pool{ 1 };
		::std::vector<int> seen;
		::std::latch item1_active{ 1 };
		::std::latch burst_sent{ 1 };
		::std::jthread producer;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				// 独立生产线程突发推入 5 条数据：第 1 条在异步消费线程上持住 next_op 期间，2/3/4/5 按背压策略处理
				producer = ::std::jthread([emitter, &item1_active, &burst_sent]() {
					emitter.try_emit(1);
					item1_active.wait();
					emitter.try_emit(2);
					emitter.try_emit(3);
					emitter.try_emit(4);
					emitter.try_emit(5);
					emitter.set_done();
					burst_sent.count_down();
				});
				return [&]() noexcept {
					if (producer.joinable())
						producer.join();
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			bp);

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(
				::stdexec::continues_on(consumer_pool.get_scheduler())
				| ::stdexec::then([&](int v) {
					seen.push_back(v);
					if (v == 1)
					{
						item1_active.count_down();
						burst_sent.wait();
					}
				}))
			| ::exec::ignore_all_values());

		verify(res.has_value());
		return seen;
	}

	void demo_backpressure_policies()
	{
		auto const dropped = run_backpressure_case(nc::backpressure::drop_when_busy{});
		auto const latest  = run_backpressure_case(nc::backpressure::latest{});
		auto const ring    = run_backpressure_case(nc::backpressure::bounded_fifo<2, nc::overflow::drop_oldest>{});

		verify(dropped == ::std::vector<int>{ 1 });
		verify(latest  == ::std::vector<int>{ 1, 5 });
		verify(ring    == ::std::vector<int>{ 1, 4, 5 });
		::std::cout << "[场景 3] 背压策略对比通过: drop_when_busy={1}, latest={1,5}, bounded_fifo<2,drop_oldest>={1,4,5}\n";
	}
}

int main()
{
	demo_finite_stream();
	demo_infinite_stream_pipeline();
	demo_backpressure_policies();
	return 0;
}

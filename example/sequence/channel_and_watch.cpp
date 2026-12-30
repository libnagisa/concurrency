#include <nagisa/concurrency/sequence.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/schedulers/std_run_loop.h>
#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <atomic>
#include <cassert>
#include <iostream>
#include <latch>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace nc = ::nagisa::concurrency;

// 示例 1：bounded_channel 的 try_push、异步背压 push()、多生产者并发与标准序列管道消费
static auto demo_bounded_channel_sequence() -> void
{
	::std::cout << "=== 1. bounded_channel: 异步背压 push() + 多生产者 + sync_wait(序列管道) ===\n";

	// 容量仅为 4 的有界通道，多生产者快速推入时自动触发异步背压排队（零堆分配）
	nc::bounded_channel<int, 4, ::std::mutex> ch;

	// 订阅前可先通过 try_push 非阻塞预写入
	auto st0 = ch.try_push(0);
	assert(st0 == nc::emit_status::accepted);

	::std::atomic<int> received_count{ 0 };
	::std::atomic<int> received_sum{ 0 };

	// 消费者线程使用标准 exec::transform_each + exec::ignore_all_values 配合 sync_wait 消费
	::std::jthread consumer{ [&] {
		auto pipeline = ch.as_sequence(nc::catch_exceptions)
			| ::exec::transform_each(::stdexec::then([&](int value) noexcept {
				received_count.fetch_add(1, ::std::memory_order_relaxed);
				received_sum.fetch_add(value, ::std::memory_order_relaxed);
			}))
			| ::exec::ignore_all_values();
		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		assert(res.has_value());
	} };

	// 3 个生产者线程各自异步 push 1..20，队列满时挂起在侵入式等待队列上
	constexpr int kProducers = 3;
	constexpr int kPerProducer = 20;
	{
		::std::vector<::std::jthread> producers;
		producers.reserve(kProducers);
		for (int p = 0; p < kProducers; ++p)
		{
			producers.emplace_back([&] {
				for (int i = 1; i <= kPerProducer; ++i)
				{
					auto [status] = ::stdexec::sync_wait(ch.push(i)).value();
					assert(status == nc::emit_status::accepted);
				}
			});
		}
	} // 所有生产者 jthread 自动 join 完毕

	// 关闭通道：消费者会自动排空所有剩余已缓冲元素后以 set_value() 正常结束
	ch.close();
	consumer.join();

	int const expected_count = 1 + kProducers * kPerProducer;
	int const expected_sum = kProducers * (kPerProducer * (kPerProducer + 1) / 2);
	assert(received_count.load() == expected_count);
	assert(received_sum.load() == expected_sum);

	::std::cout << "  共接收元素 " << received_count.load()
		<< " 个，总和 = " << received_sum.load() << '\n';
}

// 示例 2：bounded_channel 的点对点异步 pop() 与关闭 EOF 语义
static auto demo_channel_pop() -> void
{
	::std::cout << "=== 2. bounded_channel: try_push / 异步 pop() / close() EOF ===\n";

	nc::bounded_channel<int, 2, ::std::mutex> ch;
	assert(ch.try_push(100) == nc::emit_status::accepted);
	assert(ch.try_push(200) == nc::emit_status::accepted);
	assert(ch.try_push(300) == nc::emit_status::dropped); // 缓冲区满时 try_push 非阻塞返回 dropped
	ch.close();

	while (true)
	{
		auto [opt] = ::stdexec::sync_wait(ch.pop()).value();
		if (!opt.has_value())
		{
			::std::cout << "  pop() 收到 nullopt（EOF），通道已排空并关闭\n";
			break;
		}
		::std::cout << "  pop() 取出元素: " << *opt << '\n';
	}
}

// 示例 3：watch<T> 多订阅者观测、忙碌期合并中间更新、以及独立 take(N) 退订（全程使用 sync_wait）
static auto demo_watch_complete() -> void
{
	::std::cout << "=== 3. watch<T>: 多订阅者 + 忙碌期合并更新 + 独立 take(N) 退订 ===\n";

	nc::watch<int, ::std::mutex> state{ 1 };
	nc::std_run_loop slow_loop;

	::std::vector<int> sub_take3_seen;
	::std::vector<int> sub_fast_seen;
	::std::vector<int> sub_slow_seen;

	::std::latch all_attached{ 3 };
	::std::latch take3_finished{ 1 };
	::std::latch slow_first_scheduled{ 1 };

	// 订阅者 1：同步快速消费，使用 take(3) 收到 3 个值后自动退订，不影响其他订阅者
	::std::jthread t_take3{ [&] {
		bool first = true;
		auto pipeline = state.as_sequence(nc::catch_exceptions)
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int v) {
				sub_take3_seen.push_back(v);
				if (first)
				{
					first = false;
					all_attached.count_down();
				}
			}))
			| ::exec::ignore_all_values();
		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		assert(res.has_value());
		take3_finished.count_down();
	} };

	// 订阅者 2：全量观测，持续跟随每次更新直至 close()
	::std::jthread t_fast{ [&] {
		bool first = true;
		auto pipeline = state.as_sequence(nc::catch_exceptions)
			| ::exec::transform_each(::stdexec::then([&](int v) {
				sub_fast_seen.push_back(v);
				if (first)
				{
					first = false;
					all_attached.count_down();
				}
			}))
			| ::exec::ignore_all_values();
		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		assert(res.has_value());
	} };

	// 订阅者 3：慢速异步订阅者（每项在 slow_loop 上执行）。
	// 在 slow_loop.run() 开始前，其首个元素 1 挂起在 next_op 中（忙碌状态），
	// 因此期间连续推送的 2..100 会自动合并为最终值 100！
	::std::jthread t_slow{ [&] {
		bool first = true;
		auto pipeline = state.as_sequence(nc::catch_exceptions)
			| ::exec::transform_each(::stdexec::then([&](int v) {
				if (first)
				{
					first = false;
					all_attached.count_down();
					slow_first_scheduled.count_down();
				}
				return v;
			}) | ::stdexec::continues_on(slow_loop.get_scheduler())
			   | ::stdexec::then([&](int v) {
				sub_slow_seen.push_back(v);
			}))
			| ::exec::ignore_all_values();
		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		assert(res.has_value());
	} };

	// 等待三个订阅者都完成初始值 1 的订阅挂接
	all_attached.wait();
	slow_first_scheduled.wait();

	// 连续推送多次更新：
	// - 订阅者 1 收到 1, 2, 3 后立即通过 take(3) 独立退订
	// - 订阅者 2 收到全部更新
	// - 订阅者 3 因 slow_loop 尚未运行而保持 next_op 忙碌，中间值被自动合并为 100！
	assert(state.set(2));
	assert(state.set(3));
	take3_finished.wait(); // 确认订阅者 1 已独立完成，其他订阅者不受影响

	assert(state.set(4));
	assert(state.set(5));
	assert(state.modify([](int& v) { v = 100; })); // 原地修改并通知

	// 关闭 watch，随后驱动 slow_loop 排空慢速订阅者
	assert(state.close());
	t_take3.join();
	t_fast.join();

	::std::jthread loop_driver{ [&] { slow_loop.run(); } };
	t_slow.join();
	slow_loop.finish();
	loop_driver.join();

	assert((sub_take3_seen == ::std::vector<int>{ 1, 2, 3 }));
	assert(sub_fast_seen.front() == 1 && sub_fast_seen.back() == 100);
	assert((sub_slow_seen == ::std::vector<int>{ 1, 100 }));

	::std::cout << "  take(3) 订阅者观测序列: ";
	for (int v : sub_take3_seen) ::std::cout << v << ' ';
	::std::cout << "\n  快速订阅者观测序列: ";
	for (int v : sub_fast_seen) ::std::cout << v << ' ';
	::std::cout << "\n  慢速合并订阅者观测序列: ";
	for (int v : sub_slow_seen) ::std::cout << v << ' ';
	::std::cout << '\n';
}

auto main() -> int
{
	demo_bounded_channel_sequence();
	demo_channel_pop();
	demo_watch_complete();
	::std::cout << "channel_and_watch 示例全部完成！\n";
	return 0;
}

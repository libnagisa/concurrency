// 示例：零拷贝回调序列源（from_blocking_callback 与 from_inline_callback）
//
// 展示两种零中间缓冲、零拷贝借用视图（std::span<std::byte const>）的回调适配方案：
//   1. from_blocking_callback（方案 3b）：跨异步线程消费栈上缓冲区，生产者线程保持阻塞直到
//      下游 next_op 完全执行并销毁，既提供天然背压又保证借用视图全程有效。
//   2. from_inline_callback（方案 3a）：零缓冲严格同步直通流水线，支持自定义裸机临界区与
//      noexcept_only，适合已知下游完全同步的零开销快路径。

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <thread>
#include <vector>

#include <stdexec/execution.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/sequence/from_blocking_callback.h>
#include <nagisa/concurrency/sequence/from_inline_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/schedulers/std_run_loop.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 裸机 / 中断屏蔽风格自定义临界区（无 std::mutex、全程 noexcept）
	struct demo_irq_critical_section
	{
		::std::atomic<int>* depth{ nullptr };

		template <class Fn>
		auto call_in_critical_section(Fn&& fn) const noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			if (depth)
				depth->fetch_add(1, ::std::memory_order_acquire);
			struct restore_guard
			{
				::std::atomic<int>* p;
				~restore_guard() noexcept
				{
					if (p)
						p->fetch_sub(1, ::std::memory_order_release);
				}
			} guard{ depth };
			return ::std::forward<Fn>(fn)();
		}
	};

	// 示例 1：from_blocking_callback 跨异步线程传递栈上 std::span 零拷贝缓冲区
	auto run_blocking_callback_example() -> void
	{
		// 独立的异步消费者事件循环线程
		nc::std_run_loop consumer_loop{};
		::std::jthread consumer_thread{ [&] { consumer_loop.run(); } };

		::std::jthread capture_thread;
		::std::vector<::std::uint32_t> frame_checksums{};
		::std::atomic<bool> corrupted{ false };

		// 模拟外部采集回调 API：每帧数据只存在于回调栈帧上，emit_and_wait 返回后立即覆写
		auto seq = nc::from_blocking_callback<::std::span<::std::byte const>>(
			[&](auto emitter) {
				capture_thread = ::std::jthread([emitter]() {
					for (int frame_idx = 1; frame_idx <= 8; ++frame_idx)
					{
						::std::array<::std::byte, 32> stack_frame{};
						auto const value = static_cast<::std::byte>(frame_idx);
						for (auto& b : stack_frame)
							b = value;

						// 阻塞等待异步下游处理完毕并销毁 next_op，确保 stack_frame 生命周期安全
						auto const st = emitter.emit_and_wait(::std::span<::std::byte const>{ stack_frame });
						assert(st == nc::emit_status::accepted);
						(void)st;

						// emit_and_wait 返回后立即覆写缓冲区，验证下游已彻底停止读取
						for (auto& b : stack_frame)
							b = ::std::byte{ 0xFF };
					}
					emitter.set_done();
				});

				// 注销动作会 join 采集线程，因此配合 offload_to 将注销卸载到 consumer_loop 线程避免自死锁
				return [&]() {
					if (capture_thread.joinable())
						capture_thread.join();
				};
			},
			nc::with_std_blocking_wait(),
			nc::catch_exceptions,
			nc::unregister_mode::offload_to(consumer_loop.get_scheduler()));

		// 异步下游流水线：切到 consumer_thread 上读取借用视图并计算校验和
		auto pipeline = ::std::move(seq)
			| ::exec::transform_each(
				::stdexec::continues_on(consumer_loop.get_scheduler())
				| ::stdexec::then([&](::std::span<::std::byte const> frame) {
					auto const expected = frame[0];
					::std::uint32_t sum = 0;
					for (auto b : frame)
					{
						if (b != expected)
							corrupted.store(true, ::std::memory_order_release);
						sum += ::std::to_integer<::std::uint32_t>(b);
					}
					frame_checksums.push_back(sum);
				}))
			| ::exec::ignore_all_values();

		auto result = ::stdexec::sync_wait(::std::move(pipeline));
		consumer_loop.finish();
		if (consumer_thread.joinable())
			consumer_thread.join();

		assert(result.has_value());
		assert(!corrupted.load(::std::memory_order_acquire));
		assert(frame_checksums.size() == 8);
		for (int i = 0; i < 8; ++i)
			assert(frame_checksums[i] == static_cast<::std::uint32_t>((i + 1) * 32));

		::std::cout << "[from_blocking_callback] 跨线程零拷贝接收 " << frame_checksums.size()
			<< " 帧，末帧校验和 = " << frame_checksums.back() << '\n';
	}

	// 示例 2：from_inline_callback 零缓冲严格同步直通流水线
	auto run_inline_callback_example() -> void
	{
		::std::atomic<int> irq_depth{ 0 };
		::std::uint32_t total_bytes = 0;
		::std::uint32_t total_sum = 0;
		bool unregistered = false;

		// 零中间缓冲、零堆分配、零拷贝直通同步下游；支持自定义裸机临界区
		auto seq = nc::from_inline_callback<::std::span<::std::byte const>>(
			[&](auto emitter) noexcept {
				for (int pkt = 1; pkt <= 5; ++pkt)
				{
					::std::array<::std::byte, 4> packet{
						static_cast<::std::byte>(pkt),
						static_cast<::std::byte>(pkt * 2),
						static_cast<::std::byte>(pkt * 3),
						static_cast<::std::byte>(pkt * 4),
					};
					auto const st = emitter.emit(::std::span<::std::byte const>{ packet });
					assert(st == nc::emit_status::accepted);
					(void)st;
				}
				emitter.set_done();
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_critical_section(demo_irq_critical_section{ &irq_depth }),
			nc::catch_exceptions);

		auto pipeline = ::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](::std::span<::std::byte const> pkt) noexcept {
				total_bytes += static_cast<::std::uint32_t>(pkt.size());
				for (auto b : pkt)
					total_sum += ::std::to_integer<::std::uint32_t>(b);
			}))
			| ::exec::ignore_all_values();

		auto result = ::stdexec::sync_wait(::std::move(pipeline));
		assert(result.has_value());
		assert(unregistered);
		assert(irq_depth.load(::std::memory_order_acquire) == 0);
		assert(total_bytes == 20);
		assert(total_sum == 150);

		::std::cout << "[from_inline_callback] 同步零拷贝直通处理 " << total_bytes
			<< " 字节，累加和 = " << total_sum << '\n';
	}
}

int main()
{
	run_blocking_callback_example();
	run_inline_callback_example();
	return 0;
}

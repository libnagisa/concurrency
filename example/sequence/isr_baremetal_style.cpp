// 示例：裸机 / ISR 风格零开销用法（纯核心头文件，零 <mutex>、零 <exception>、零堆分配）
// 演示自定义关中断临界区、默认无异常策略（no_exception_policy）、baremetal_run_loop、
// from_callback（offload_when::always）以及 bounded_channel::try_push_from_isr。

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <utility>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/schedulers/baremetal_run_loop.h>
#include <nagisa/concurrency/sequence/from_callback.h>
#include <nagisa/concurrency/sequence/take.h>
#include <nagisa/concurrency/channel.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	constexpr void verify(bool cond) noexcept
	{
		if (!cond)
			::std::abort();
	}

	// 模拟裸机关中断临界区：不依赖 std::mutex，无异常开销，通过 call_in_critical_section 接入
	struct simulated_irq_cs
	{
		::std::atomic<int>* enter_count{ nullptr };

		template <class Fn>
		[[gnu::always_inline]]
		auto call_in_critical_section(Fn&& fn) noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			// 实际 MCU 上此处对应关中断指令与恢复中断状态（如 PRIMASK）
			if (enter_count)
				enter_count->fetch_add(1, ::std::memory_order_relaxed);
			return ::std::forward<Fn>(fn)();
		}
	};

	// 注：裸机单线程环境无 std::thread / stdexec::sync_wait，因此使用轻量 receiver + connect/start
	// 并通过 baremetal_run_loop 手动推进任务循环。
	struct baremetal_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;
		bool* finished;
		auto set_value() && noexcept -> void { *finished = true; }
		auto set_stopped() && noexcept -> void { verify(false); }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	// 场景 1：from_callback + 自定义 ISR 临界区 + 默认无异常策略 + baremetal_run_loop 卸载注销
	void demo_from_callback_isr_style()
	{
		using loop_t = nc::baremetal_run_loop<simulated_irq_cs>;
		loop_t task_loop;

		::std::atomic<int> irq_cs_enters{ 0 };
		bool unreg_ran_in_task = false;
		bool finished = false;
		::std::array<int, 4> samples{};
		::std::size_t sample_count = 0;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) noexcept {
				// 演示在模拟中断中发射 3 个采样点（第 3 条触发 take(3) 中断，
				// 注销动作因 offload_when::always 自动推迟到 baremetal_run_loop 任务上下文执行）
				verify(emitter.try_emit(100) == nc::emit_status::accepted);
				verify(emitter.try_emit(200) == nc::emit_status::accepted);
				verify(emitter.try_emit(300) == nc::emit_status::accepted);
				verify(emitter.try_emit(400) == nc::emit_status::closed);
				return [&]() noexcept { unreg_ran_in_task = true; };
			},
			nc::with_critical_section(simulated_irq_cs{ &irq_cs_enters }),
			nc::backpressure::bounded_fifo<4>{},
			nc::unregister_mode::offload_to<nc::offload_when::always>(task_loop.get_scheduler()));

		// 验证默认核心无异常策略下，完成签名不含 std::exception_ptr
		using sigs_t = decltype(seq.template get_completion_signatures<decltype(seq), ::stdexec::env<>>());
		static_assert(::std::is_same_v<sigs_t, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

		auto work = ::std::move(seq)
			| nc::take(3)
			| ::exec::transform_each(::stdexec::then([&](int v) noexcept { samples[sample_count++] = v; }))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), baremetal_receiver{ &finished });
		::stdexec::start(op);

		// 卸载到 task_loop 的注销任务尚未运行，因此在驱动任务循环前尚未终结
		verify(!unreg_ran_in_task);
		verify(!finished);

		// 在任务侧驱动 baremetal_run_loop 完成注销与终态发送
		task_loop.finish();
		task_loop.run();

		verify(unreg_ran_in_task);
		verify(finished);
		verify(sample_count == 3);
		verify(samples[0] == 100 && samples[1] == 200 && samples[2] == 300);
		verify(irq_cs_enters.load() > 0);
		::std::cout << "[场景 1] 裸机风格 from_callback + offload_when::always 执行成功（临界区进入 "
			<< irq_cs_enters.load() << " 次）。\n";
	}

	// 场景 2：bounded_channel::try_push_from_isr（中断侧仅入队，任务侧按序列消费）
	void demo_channel_try_push_from_isr()
	{
		nc::bounded_channel<int, 4, simulated_irq_cs, nc::overflow::drop_oldest> irq_ch;

		// 模拟硬件中断连续推入 6 个采样值（容量为 4 且 drop_oldest -> 保留最新 4 个：3, 4, 5, 6）
		for (int i = 1; i <= 6; ++i)
			static_cast<void>(irq_ch.try_push_from_isr(i));
		irq_ch.close();

		::std::array<int, 4> consumed{};
		::std::size_t consumed_count = 0;
		bool finished = false;
		auto work = irq_ch.as_sequence()
			| ::exec::transform_each(::stdexec::then([&](int v) noexcept { consumed[consumed_count++] = v; }))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), baremetal_receiver{ &finished });
		::stdexec::start(op);

		verify(finished);
		verify(consumed_count == 4);
		verify(consumed[0] == 3 && consumed[1] == 4 && consumed[2] == 5 && consumed[3] == 6);
		::std::cout << "[场景 2] bounded_channel::try_push_from_isr 零开销消费通过: {3, 4, 5, 6}。\n";
	}
}

int main()
{
	demo_from_callback_isr_style();
	demo_channel_try_push_from_isr();
	return 0;
}

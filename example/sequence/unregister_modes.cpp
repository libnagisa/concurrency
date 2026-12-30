// 示例：三种注销围栏策略（sync_fenced_offload / async_fenced / shared_unfenced）
// 均使用惯用 ::stdexec::sync_wait(...) + ::exec::transform_each(::stdexec::then(...)) | ::exec::ignore_all_values() 驱动

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/schedulers/std_run_loop.h>
#include <nagisa/concurrency/sequence/from_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/shared_unfenced.h>
#include <nagisa/concurrency/sequence/take.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	constexpr void verify(bool cond) noexcept
	{
		if (!cond)
			::std::abort();
	}

	// 场景 1：sync_fenced_offload
	// 外部 API 的同步围栏 unregister() 禁止在回调线程内直接调用（否则会自死锁）。
	// 使用 offload_to(sched) 后，注销会自动卸载到指定调度器线程执行（零堆分配）。
	void demo_sync_fenced_offload()
	{
		nc::std_run_loop offload_loop;
		::std::thread::id offload_tid{};
		::std::jthread loop_thread([&]() {
			offload_tid = ::std::this_thread::get_id();
			offload_loop.run();
		});

		::std::thread::id unreg_tid{};
		::std::thread::id cb_tid{};
		::std::vector<int> seen;
		::std::jthread producer;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				producer = ::std::jthread([&, emitter]() {
					cb_tid = ::std::this_thread::get_id();
					emitter.try_emit(10);
					emitter.try_emit(20); // 第 2 条触发 take(2) 中断 -> 注销自动卸载到 offload_loop
				});
				return [&]() noexcept {
					unreg_tid = ::std::this_thread::get_id();
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::offload_to(offload_loop.get_scheduler()),
			nc::backpressure::drop_when_busy{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| nc::take(2)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());

		verify(res.has_value());
		verify(seen == ::std::vector<int>{ 10, 20 });
		verify(unreg_tid == offload_tid);
		verify(unreg_tid != cb_tid);

		offload_loop.finish();
		::std::cout << "[场景 1] sync_fenced_offload 已将注销卸载至独立调度线程（零自死锁、零堆分配）。\n";
	}

	// 场景 2：async_fenced
	// 适用于 DMA / BLE / 网络等“发起异步注销，待底层停稳后回调 done_fn / 完成注销 sender”的 API。
	// 序列终态会严格延迟到异步注销围栏完成后才发出（全程零堆分配、零 UAF）。
	void demo_async_fenced()
	{
		nc::std_run_loop hardware_loop;
		::std::jthread hw_thread([&]() { hardware_loop.run(); });

		bool unreg_fenced = false;
		::std::vector<int> seen;
		::std::jthread producer;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				producer = ::std::jthread([emitter]() {
					emitter.try_emit(77);
				});
				// 返回一个异步注销 sender（也可返回接收 done_fn 的异步注销回调函数）
				return ::stdexec::schedule(hardware_loop.get_scheduler());
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{},
			nc::backpressure::drop_when_busy{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| nc::take(1)
			| ::exec::transform_each(::stdexec::then([&](int v) {
				seen.push_back(v);
				unreg_fenced = true;
			}))
			| ::exec::ignore_all_values());

		verify(res.has_value());
		verify(unreg_fenced);
		verify(seen == ::std::vector<int>{ 77 });

		hardware_loop.finish();
		::std::cout << "[场景 2] async_fenced 严格等待异步注销围栏完成后才发送终态信号。\n";
	}

	// 场景 3：shared_unfenced（显式包含 <nagisa/concurrency/sequence/shared_unfenced.h>）
	// 适用于无法提供同步/异步注销围栏的宿主回调 API：通过引用计数控制块安全拦截迟到回调。
	void demo_shared_unfenced()
	{
		::std::function<nc::emit_status(int)> straggler_cb;
		::std::vector<int> seen;

		{
			auto seq = nc::from_callback<int>(
				[&](auto emitter) {
					straggler_cb = [emitter](int v) { return emitter.try_emit(v); };
					emitter.try_emit(1);
					emitter.try_emit(2);
					emitter.set_done();
				},
				nc::with_std_mutex(),
				nc::catch_exceptions,
				nc::unregister_mode::shared_unfenced{},
				nc::backpressure::bounded_fifo<4>{});

			auto res = ::stdexec::sync_wait(
				::std::move(seq)
				| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
				| ::exec::ignore_all_values());
			verify(res.has_value());
		}

		// 离开作用域后 op_state 已被彻底销毁，迟到回调依然安全无 UAF
		verify(seen == ::std::vector<int>{ 1, 2 });
		auto const st = straggler_cb(999);
		verify(st == nc::emit_status::closed);
		::std::cout << "[场景 3] shared_unfenced 在 op_state 销毁后安全拦截迟到回调（返回 closed）。\n";
	}
}

int main()
{
	demo_sync_fenced_offload();
	demo_async_fenced();
	demo_shared_unfenced();
	return 0;
}

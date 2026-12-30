#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/schedulers/std_run_loop.h>
#include <nagisa/concurrency/sequence/from_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/shared_unfenced.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 自定义裸机 / ISR 风格临界区（不依赖 std::mutex）
	struct custom_isr_cs
	{
		::std::atomic<int>* enter_count;

		template <class Fn>
		auto call_in_critical_section(Fn&& fn) noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			if (enter_count)
				enter_count->fetch_add(1, ::std::memory_order_relaxed);
			return ::std::forward<Fn>(fn)();
		}
	};

	struct break_after_1_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		int* count;
		::std::atomic<bool>* completed;
		::stdexec::inplace_stop_token tok{};

		template <class ItemSender>
		struct next_sndr
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_stopped_t()>;
			int* count;

			template <class NextRcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				int* count;
				NextRcvr rcvr;
				auto start() & noexcept -> void
				{
					++(*count);
					::stdexec::set_stopped(::std::move(rcvr));
				}
			};

			template <::stdexec::receiver NextRcvr>
			auto connect(NextRcvr rcvr) && noexcept -> op<NextRcvr> { return { count, ::std::move(rcvr) }; }
		};

		template <class ItemSender>
		auto set_next(ItemSender&&) noexcept -> next_sndr<::std::remove_cvref_t<ItemSender>>
		{
			return { count };
		}

		auto set_value() && noexcept -> void { completed->store(true, ::std::memory_order_release); }
		auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
		auto set_stopped() && noexcept -> void { completed->store(true, ::std::memory_order_release); }
		auto get_env() const noexcept { return ::stdexec::prop{ ::stdexec::get_stop_token, tok }; }
	};
}

TEST_CASE("sync_fenced_offload dispatches unregister onto offload scheduler even on token_stop & callback thread")
{
	nc::std_run_loop offload_loop;
	::std::thread::id offload_tid{};
	::std::jthread loop_thread([&]() {
		offload_tid = ::std::this_thread::get_id();
		offload_loop.run();
	});

	SUBCASE("offloads unregister when downstream breaks synchronously on callback thread")
	{
		::std::atomic<bool> unreg_ran{ false };
		::std::thread::id unreg_tid{};
		::std::thread::id cb_tid{};
		::std::atomic<bool> completed{ false };
		int count = 0;

		::std::function<void()> fire_cb;
		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				fire_cb = [emitter]() { emitter.try_emit(42); };
				return [&]() noexcept {
					unreg_tid = ::std::this_thread::get_id();
					unreg_ran.store(true, ::std::memory_order_release);
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::offload_to(offload_loop.get_scheduler()),
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed });
		::stdexec::start(op);

		cb_tid = ::std::this_thread::get_id();
		fire_cb(); // 在回调线程同步触发 set_stopped -> 必须卸载注销到 offload_loop！

		while (!completed.load(::std::memory_order_acquire))
			::std::this_thread::yield();

		CHECK(count == 1);
		CHECK(unreg_ran.load());
		CHECK(unreg_tid == offload_tid);
		CHECK(unreg_tid != cb_tid);
	}

	SUBCASE("offloads unregister when stop_token fires (never_stop_token env on offload scheduler!)")
	{
		::std::atomic<bool> unreg_ran{ false };
		::std::thread::id unreg_tid{};
		::std::atomic<bool> completed{ false };
		int count = 0;

		::stdexec::inplace_stop_source ss;
		auto seq = nc::from_callback<int>(
			[&](auto) {
				return [&]() noexcept {
					unreg_tid = ::std::this_thread::get_id();
					unreg_ran.store(true, ::std::memory_order_release);
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::offload_to(offload_loop.get_scheduler()),
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed, ss.get_token() });
		::stdexec::start(op);

		auto stop_tid = ::std::this_thread::get_id();
		ss.request_stop(); // 触发自 stop_cb -> 即使 token 已取消也必须卸载到 offload_loop！

		while (!completed.load(::std::memory_order_acquire))
			::std::this_thread::yield();

		CHECK(unreg_ran.load());
		CHECK(unreg_tid == offload_tid);
		CHECK(unreg_tid != stop_tid);
	}

	offload_loop.finish();
}

TEST_CASE("async_fenced defers terminal completion until async unregister fence finishes")
{
	SUBCASE("callback-style async_fenced (async completion)")
	{
		::std::function<void()> complete_unreg;
		::std::atomic<bool> completed{ false };
		int count = 0;
		::std::function<void()> fire_cb;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				fire_cb = [emitter]() { emitter.try_emit(1); };
				return [&](auto done_fn) noexcept {
					complete_unreg = [done_fn]() noexcept { done_fn(); };
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{},
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed });
		::stdexec::start(op);

		fire_cb();
		CHECK(!completed.load()); // 必须等待异步注销围栏完成！
		REQUIRE(complete_unreg);
		complete_unreg();
		CHECK(completed.load());
	}

	SUBCASE("callback-style async_fenced (synchronous done_fn inside begin_unregister)")
	{
		::std::atomic<bool> completed{ false };
		int count = 0;
		::std::function<void()> fire_cb;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				fire_cb = [emitter]() { emitter.try_emit(1); };
				return [](auto done_fn) noexcept { done_fn(); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{},
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed });
		::stdexec::start(op);

		fire_cb();
		CHECK(completed.load());
	}

	SUBCASE("sender-style async_fenced (using std_run_loop schedule sender)")
	{
		nc::std_run_loop loop;
		::std::jthread t([&]() { loop.run(); });

		::std::atomic<bool> completed{ false };
		int count = 0;
		::std::function<void()> fire_cb;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				fire_cb = [emitter]() { emitter.try_emit(1); };
				return ::stdexec::schedule(loop.get_scheduler());
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{},
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed });
		::stdexec::start(op);

		fire_cb();
		while (!completed.load(::std::memory_order_acquire))
			::std::this_thread::yield();
		CHECK(count == 1);

		loop.finish();
	}
}

TEST_CASE("shared_unfenced tolerates straggler callbacks after op_state destruction")
{
	::std::function<nc::emit_status(int)> straggler_emit;
	::std::function<void()> straggler_done;
	::std::function<bool()> straggler_stopped;

	{
		::std::vector<int> seen;
		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				straggler_emit = [emitter](int x) { return emitter.try_emit(x); };
				straggler_done = [emitter]() { emitter.set_done(); };
				straggler_stopped = [emitter]() { return emitter.is_stopped(); };
				emitter.try_emit(7);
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
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 7 });
	}
	// op_state 此时已完全销毁，残留回调必须安全观察到 closed 且零 UAF。
	CHECK(straggler_stopped());
	CHECK(straggler_emit(999) == nc::emit_status::closed);
	straggler_done();
}

TEST_CASE("concurrent multi-producer + async consumer + stop_token race preserves single active next_op invariant")
{
	for (int iter = 0; iter < 15; ++iter)
	{
		nc::std_run_loop consumer_loop;
		::std::jthread consumer_thread([&]() { consumer_loop.run(); });

		::std::atomic<int> active_next_ops{ 0 };
		::std::atomic<int> max_overlap{ 0 };
		::std::atomic<int> received{ 0 };
		::std::atomic<bool> stop_producers{ false };
		::std::vector<::std::jthread> producers;
		::stdexec::inplace_stop_source ss;
		::std::atomic<bool> done{ false };

		struct rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			::std::atomic<bool>* done;
			::stdexec::inplace_stop_token tok;
			auto set_value() && noexcept -> void { done->store(true, ::std::memory_order_release); }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
			auto set_stopped() && noexcept -> void { done->store(true, ::std::memory_order_release); }
			auto get_env() const noexcept { return ::stdexec::prop{ ::stdexec::get_stop_token, tok }; }
		};

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				for (int p = 0; p < 3; ++p)
				{
					producers.emplace_back([&, emitter, p]() {
						for (int i = 0; i < 300 && !stop_producers.load(::std::memory_order_relaxed); ++i)
						{
							if (emitter.try_emit(p * 1000 + i) == nc::emit_status::closed)
								break;
						}
					});
				}
				return [&]() noexcept {
					stop_producers.store(true, ::std::memory_order_release);
					for (auto& t : producers)
						if (t.joinable())
							t.join();
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<16, nc::overflow::drop_oldest>{},
			nc::unregister_mode::offload_to(consumer_loop.get_scheduler()));

		auto work = ::std::move(seq)
			| ::exec::transform_each(
				::stdexec::continues_on(consumer_loop.get_scheduler())
				| ::stdexec::then([&](int) {
					int cur = active_next_ops.fetch_add(1, ::std::memory_order_acq_rel) + 1;
					int prev = max_overlap.load(::std::memory_order_relaxed);
					while (cur > prev && !max_overlap.compare_exchange_weak(prev, cur)) {}
					received.fetch_add(1, ::std::memory_order_relaxed);
					active_next_ops.fetch_sub(1, ::std::memory_order_acq_rel);
				}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), rcvr{ &done, ss.get_token() });
		::stdexec::start(op);

		::std::this_thread::sleep_for(::std::chrono::milliseconds(1));
		ss.request_stop();

		while (!done.load(::std::memory_order_acquire))
			::std::this_thread::yield();

		CHECK(max_overlap.load() <= 1);
		CHECK(active_next_ops.load() == 0);
		consumer_loop.finish();
	}
}

TEST_CASE("custom ISR-style critical section + default no_exception_policy elides exception_ptr")
{
	::std::atomic<int> cs_enters{ 0 };
	int count = 0;
	::std::atomic<bool> completed{ false };

	auto seq = nc::from_callback<int>(
		[&](auto emitter) noexcept {
			emitter.try_emit(5);
			emitter.set_done();
		},
		nc::with_critical_section(custom_isr_cs{ &cs_enters }),
		nc::backpressure::bounded_fifo<4>{});

	using sigs_t = decltype(seq.template get_completion_signatures<decltype(seq), ::stdexec::env<>>());
	static_assert(::std::is_same_v<sigs_t, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

	auto op = ::exec::subscribe(::std::move(seq), break_after_1_receiver{ &count, &completed });
	::stdexec::start(op);

	CHECK(completed.load());
	CHECK(count == 1);
	CHECK(cs_enters.load() > 0);
}

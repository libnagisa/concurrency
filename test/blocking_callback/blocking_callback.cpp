#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/sequence/from_blocking_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/shared_unfenced.h>
#include <nagisa/concurrency/schedulers/std_run_loop.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	struct non_copyable_payload
	{
		int id{};
		int checksum{};

		explicit non_copyable_payload(int i, int c) noexcept : id{ i }, checksum{ c } {}
		non_copyable_payload(non_copyable_payload const&) = delete;
		non_copyable_payload(non_copyable_payload&&) = delete;
		auto operator=(non_copyable_payload const&) -> non_copyable_payload& = delete;
		auto operator=(non_copyable_payload&&) -> non_copyable_payload& = delete;
	};

	// 辅助序列接收器：支持可控 stop_token、元素处理器及终态记录。
	enum class term_result { pending, value, error_int, error_exc, stopped };

	struct terminal_tracker
	{
		::std::mutex mtx{};
		::std::condition_variable cv{};
		term_result result{ term_result::pending };
		int err_code{ 0 };
		::std::string exc_msg{};

		auto set(term_result r, int code = 0, ::std::string msg = {}) -> void
		{
			::std::scoped_lock lk{ mtx };
			result = r;
			err_code = code;
			exc_msg = ::std::move(msg);
			cv.notify_all();
		}

		auto wait() -> term_result
		{
			::std::unique_lock lk{ mtx };
			cv.wait(lk, [&] { return result != term_result::pending; });
			return result;
		}
	};

	struct stop_env
	{
		::stdexec::inplace_stop_token st;
		[[nodiscard]] auto query(::stdexec::get_stop_token_t) const noexcept -> ::stdexec::inplace_stop_token
		{
			return st;
		}
	};

	// 简单序列接收器：通过回调生成返回 set_value() 或 set_stopped() 的 next_sender。
	template <class NextFn>
	struct custom_seq_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		terminal_tracker* tracker;
		::stdexec::inplace_stop_token stop_tok;
		NextFn next_fn;

		template <::stdexec::sender Item>
		auto set_next(Item&& item)
		{
			return next_fn(::std::forward<Item>(item));
		}

		auto set_value() && noexcept -> void { tracker->set(term_result::value); }
		auto set_stopped() && noexcept -> void { tracker->set(term_result::stopped); }
		auto set_error(int e) && noexcept -> void { tracker->set(term_result::error_int, e); }
		auto set_error(::std::exception_ptr ep) && noexcept -> void
		{
			try { ::std::rethrow_exception(ep); }
			catch (::std::exception const& ex) { tracker->set(term_result::error_exc, 0, ex.what()); }
			catch (...) { tracker->set(term_result::error_exc, 0, "unknown"); }
		}

		[[nodiscard]] auto get_env() const noexcept -> stop_env { return stop_env{ stop_tok }; }
	};

	// 辅助工具：在独立工作线程运行 run_loop，用于异步下游消费。
	struct worker_loop
	{
		nc::std_run_loop loop{};
		::std::jthread thread;

		worker_loop()
			: thread{ [this] { loop.run(); } }
		{}

		~worker_loop()
		{
			loop.finish();
			if (thread.joinable())
				thread.join();
		}

		auto get_scheduler() noexcept { return loop.get_scheduler(); }
	};

	// 自定义 RTOS 风格 blocking_wait_policy（notifies_under_lock == false，
	// 用于模拟 FreeRTOS 的 TaskHandle_t + ulTaskNotifyTakeIndexed / xTaskNotifyGiveIndexed）。
	struct simulated_rtos_wait_policy
	{
		struct task_slot
		{
			::std::mutex mtx{};
			::std::condition_variable cv{};
			bool notified{ false };

			auto take() noexcept -> void
			{
				::std::unique_lock lk{ mtx };
				cv.wait(lk, [&] { return notified; });
				notified = false;
			}

			auto give() noexcept -> void
			{
				::std::scoped_lock lk{ mtx };
				notified = true;
				cv.notify_one();
			}
		};

		static auto current_task() noexcept -> task_slot*
		{
			thread_local task_slot slot{};
			return &slot;
		}

		struct wait_node_base
		{
			task_slot* task{ nullptr };
		};

		struct wake_token
		{
			task_slot* task{ nullptr };
		};

		static constexpr bool notifies_under_lock = false;

		::std::mutex _cs{};

		simulated_rtos_wait_policy() = default;
		simulated_rtos_wait_policy(simulated_rtos_wait_policy&&) = delete;

		template <class Fn>
		auto with_lock(Fn&& fn) noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			::std::scoped_lock lk{ _cs };
			return ::std::forward<Fn>(fn)();
		}

		auto prepare_wait_locked(wait_node_base& node) noexcept -> void
		{
			node.task = current_task();
		}

		auto mark_ready_locked(wait_node_base& node) noexcept -> wake_token
		{
			return wake_token{ ::std::exchange(node.task, nullptr) };
		}

		auto notify_unlocked(wake_token tok) noexcept -> void
		{
			if (tok.task)
				tok.task->give();
		}

		auto wait(wait_node_base& node) noexcept -> void
		{
			(void)node;
			current_task()->take();
		}
	};

	static_assert(nc::blocking_wait_policy<simulated_rtos_wait_policy>);

	struct maybe_stop_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;
		bool should_stop;

		template <class R>
		struct op
		{
			using operation_state_concept = ::stdexec::operation_state_t;
			R r;
			bool stop;
			auto start() & noexcept -> void
			{
				if (stop) ::stdexec::set_stopped(::std::move(r));
				else ::stdexec::set_value(::std::move(r));
			}
		};

		template <::stdexec::receiver R>
		auto connect(R r) && noexcept -> op<R> { return op<R>{ ::std::move(r), should_stop }; }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	struct throwing_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;
		terminal_tracker* tracker;
		::stdexec::inplace_stop_token st;

		template <::stdexec::sender Item>
		auto set_next(Item&&) -> decltype(::stdexec::just())
		{
			throw ::std::runtime_error("set_next boom");
		}
		auto set_value() && noexcept -> void { tracker->set(term_result::value); }
		auto set_stopped() && noexcept -> void { tracker->set(term_result::stopped); }
		auto set_error(::std::exception_ptr ep) && noexcept -> void
		{
			try { ::std::rethrow_exception(ep); }
			catch (::std::exception const& ex) { tracker->set(term_result::error_exc, 0, ex.what()); }
		}
		auto get_env() const noexcept -> stop_env { return stop_env{ st }; }
	};
}

TEST_CASE("from_blocking_callback: zero-copy std::span stays valid across async downstream thread")
{
	worker_loop consumer_worker{};
	::std::atomic<int> in_flight{ 0 };
	::std::atomic<int> max_in_flight{ 0 };
	::std::atomic<bool> producer_corrupted_buffer{ false };
	::std::vector<::std::uint32_t> checksums{};
	::std::mutex checksum_mtx{};

	::std::jthread producer_thread;
	::std::atomic<bool> unregistered{ false };

	auto seq = nc::from_blocking_callback<::std::span<::std::byte const>>(
		[&](auto emitter) {
			producer_thread = ::std::jthread([emitter, &producer_corrupted_buffer]() {
				for (int i = 0; i < 64; ++i)
				{
					// 栈上局部缓冲区，在 emit_and_wait 返回后立即覆写
					::std::array<::std::byte, 64> stack_buf{};
					auto const fill = static_cast<::std::byte>((i + 1) & 0xFF);
					for (auto& b : stack_buf)
						b = fill;

					auto const st = emitter.emit_and_wait(::std::span<::std::byte const>{ stack_buf });
					CHECK(st == nc::emit_status::accepted);

					// emit_and_wait 返回后立即破坏 stack_buf 内容：
					// 若异步消费者仍在读取该缓冲区，校验和将失败且 TSAN 会捕获数据竞争。
					for (auto& b : stack_buf)
						b = ::std::byte{ 0xAA };
					(void)producer_corrupted_buffer;
				}
				emitter.set_done();
			});
			return [&]() {
				if (producer_thread.joinable())
					producer_thread.join();
				unregistered.store(true, ::std::memory_order_release);
			};
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

	auto pipeline = ::std::move(seq)
		| ::exec::transform_each(
			::stdexec::continues_on(consumer_worker.get_scheduler())
			| ::stdexec::then([&](::std::span<::std::byte const> view) {
				auto const cur = in_flight.fetch_add(1, ::std::memory_order_acq_rel) + 1;
				int prev = max_in_flight.load(::std::memory_order_relaxed);
				while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {}

				// 在借用生产者栈缓冲区期间模拟真实异步处理工作
				::std::uint32_t sum = 0;
				auto const first = view[0];
				for (auto b : view)
				{
					if (b != first)
						producer_corrupted_buffer.store(true, ::std::memory_order_release);
					sum += ::std::to_integer<::std::uint32_t>(b);
				}
				{
					::std::scoped_lock lk{ checksum_mtx };
					checksums.push_back(sum);
				}
				in_flight.fetch_sub(1, ::std::memory_order_acq_rel);
			}))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(pipeline));
	REQUIRE(res.has_value());
	CHECK(unregistered.load(::std::memory_order_acquire));
	CHECK(max_in_flight.load() == 1);
	CHECK_FALSE(producer_corrupted_buffer.load());
	REQUIRE(checksums.size() == 64);
	for (int i = 0; i < 64; ++i)
		CHECK(checksums[i] == static_cast<::std::uint32_t>(((i + 1) & 0xFF) * 64));
}

TEST_CASE("from_blocking_callback: zero-copy non-copyable T const& (via reference_wrapper) across async downstream")
{
	worker_loop consumer_worker{};
	::std::vector<int> seen_ids{};
	::std::jthread producer;

	auto seq = nc::from_blocking_callback<::std::reference_wrapper<non_copyable_payload const>>(
		[&](auto emitter) {
			producer = ::std::jthread([emitter]() {
				for (int i = 1; i <= 16; ++i)
				{
					non_copyable_payload local{ i, i * 10 };
					auto const st = emitter.emit_and_wait(::std::cref(local));
					CHECK(st == nc::emit_status::accepted);
				}
				emitter.set_done();
			});
			return [&]() {
				if (producer.joinable())
					producer.join();
			};
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

	auto pipeline = ::std::move(seq)
		| ::exec::transform_each(
			::stdexec::continues_on(consumer_worker.get_scheduler())
			| ::stdexec::then([&](::std::reference_wrapper<non_copyable_payload const> ref) {
				auto const& p = ref.get();
				CHECK(p.checksum == p.id * 10);
				seen_ids.push_back(p.id);
			}))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(pipeline));
	REQUIRE(res.has_value());
	REQUIRE(seen_ids.size() == 16);
	for (int i = 0; i < 16; ++i)
		CHECK(seen_ids[i] == i + 1);
}

TEST_CASE("from_blocking_callback: multiple concurrent producers serialize strictly through single next_op")
{
	worker_loop consumer_worker{};
	constexpr int num_threads = 4;
	constexpr int per_thread = 50;

	::std::atomic<int> in_flight{ 0 };
	::std::atomic<int> max_in_flight{ 0 };
	::std::atomic<int> total_received{ 0 };
	::std::atomic<int> sum_received{ 0 };
	::std::atomic<int> done_producers{ 0 };
	::std::vector<::std::jthread> producers{};

	auto seq = nc::from_blocking_callback<int>(
		[&](auto emitter) {
			for (int t = 0; t < num_threads; ++t)
			{
				producers.emplace_back([emitter, t, &done_producers]() {
					for (int i = 1; i <= per_thread; ++i)
					{
						auto const st = emitter.emit_and_wait(t * 1000 + i);
						CHECK(st == nc::emit_status::accepted);
					}
					if (done_producers.fetch_add(1, ::std::memory_order_acq_rel) + 1 == num_threads)
						emitter.set_done();
				});
			}
			return [&]() {
				for (auto& th : producers)
					if (th.joinable())
						th.join();
			};
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

	auto pipeline = ::std::move(seq)
		| ::exec::transform_each(
			::stdexec::continues_on(consumer_worker.get_scheduler())
			| ::stdexec::then([&](int v) {
				auto const cur = in_flight.fetch_add(1, ::std::memory_order_acq_rel) + 1;
				int prev = max_in_flight.load(::std::memory_order_relaxed);
				while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {}
				total_received.fetch_add(1, ::std::memory_order_relaxed);
				sum_received.fetch_add(v, ::std::memory_order_relaxed);
				in_flight.fetch_sub(1, ::std::memory_order_acq_rel);
			}))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(pipeline));
	REQUIRE(res.has_value());
	CHECK(max_in_flight.load() == 1);
	CHECK(total_received.load() == num_threads * per_thread);

	int expected_sum = 0;
	for (int t = 0; t < num_threads; ++t)
		for (int i = 1; i <= per_thread; ++i)
			expected_sum += t * 1000 + i;
	CHECK(sum_received.load() == expected_sum);
}

TEST_CASE("from_blocking_callback: stop_token wakes queued producers immediately, keeps active blocked until ~next_op")
{
	worker_loop consumer_worker{};
	::stdexec::inplace_stop_source stop_src{};
	terminal_tracker tracker{};

	::std::latch active_in_consumer{ 1 };
	::std::latch release_consumer{ 1 };
	::std::atomic<bool> active_buf_valid_at_end{ false };
	::std::atomic<bool> active_unblocked{ false };
	::std::atomic<int> queued_closed_count{ 0 };
	::std::atomic<bool> unreg_called{ false };
	::std::atomic<bool> all_producers_done_before_unreg_returns{ false };

	::std::jthread active_producer;
	::std::jthread queued_p1;
	::std::jthread queued_p2;

	auto seq = nc::from_blocking_callback<::std::span<char const>>(
		[&](auto emitter) {
			active_producer = ::std::jthread([emitter, &active_unblocked]() {
				::std::array<char, 8> buf{ 'O', 'K', '!', '!', '1', '2', '3', '4' };
				auto const st = emitter.emit_and_wait(::std::span<char const>{ buf });
				CHECK(st == nc::emit_status::accepted);
				// 返回后立即破坏缓冲区内容
				buf.fill('X');
				active_unblocked.store(true, ::std::memory_order_release);
			});

			// 等待 active_producer 进入 consumer_worker 消费阶段
			active_in_consumer.wait();

			// 启动 2 个排队生产者，使其阻塞在 active_producer 之后
			queued_p1 = ::std::jthread([emitter, &queued_closed_count]() {
				::std::array<char, 4> b{ 'Q', '1', '0', '0' };
				auto const st = emitter.emit_and_wait(::std::span<char const>{ b });
				CHECK(st == nc::emit_status::closed);
				queued_closed_count.fetch_add(1, ::std::memory_order_acq_rel);
			});
			queued_p2 = ::std::jthread([emitter, &queued_closed_count]() {
				::std::array<char, 4> b{ 'Q', '2', '0', '0' };
				auto const st = emitter.emit_and_wait(::std::span<char const>{ b });
				CHECK(st == nc::emit_status::closed);
				queued_closed_count.fetch_add(1, ::std::memory_order_acq_rel);
			});

			return [&]() {
				unreg_called.store(true, ::std::memory_order_release);
				if (active_producer.joinable()) active_producer.join();
				if (queued_p1.joinable()) queued_p1.join();
				if (queued_p2.joinable()) queued_p2.join();
				all_producers_done_before_unreg_returns.store(true, ::std::memory_order_release);
			};
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

	auto rcvr = custom_seq_receiver{
		&tracker,
		stop_src.get_token(),
		[&](auto item_sndr) {
			return ::std::move(item_sndr)
				| ::stdexec::continues_on(consumer_worker.get_scheduler())
				| ::stdexec::then([&](::std::span<char const> s) noexcept {
					active_in_consumer.count_down();
					release_consumer.wait();
					// 缓冲区必须仍保持原始数据（活跃生产者此时必须仍处于阻塞状态）
					bool ok = (s.size() == 8 && s[0] == 'O' && s[1] == 'K' && s[7] == '4');
					active_buf_valid_at_end.store(ok, ::std::memory_order_release);
				});
		}
	};

	auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
	::stdexec::start(op);

	// 稍作等待，确保 queued_p1 与 queued_p2 已排队阻塞在 active_producer 之后
	::std::this_thread::sleep_for(::std::chrono::milliseconds{ 30 });

	// 在 active_producer 仍在消费、queued_p1/p2 正在排队时发起 stop 请求
	stop_src.request_stop();

	// 排队中的生产者必须立即以 emit_status::closed 唤醒，而活跃生产者仍保持阻塞
	auto const deadline = ::std::chrono::steady_clock::now() + ::std::chrono::seconds{ 3 };
	while (queued_closed_count.load(::std::memory_order_acquire) < 2
		&& ::std::chrono::steady_clock::now() < deadline)
	{
		::std::this_thread::sleep_for(::std::chrono::milliseconds{ 5 });
	}
	CHECK(queued_closed_count.load() == 2);
	CHECK_FALSE(active_unblocked.load(::std::memory_order_acquire));

	// 此时放行消费者，让 active_producer 正常完成
	release_consumer.count_down();

	CHECK(tracker.wait() == term_result::stopped);
	CHECK(active_buf_valid_at_end.load());
	CHECK(active_unblocked.load());
	CHECK(unreg_called.load());
	CHECK(all_producers_done_before_unreg_returns.load());
}

TEST_CASE("from_blocking_callback: downstream set_stopped (take-N) with sync_fenced_offload avoids callback-thread self-deadlock")
{
	worker_loop unreg_worker{};
	::stdexec::inplace_stop_source stop_src{};
	terminal_tracker tracker{};

	::std::jthread callback_thread;
	::std::atomic<::std::thread::id> callback_tid{};
	::std::atomic<::std::thread::id> unreg_tid{};
	::std::atomic<int> received{ 0 };
	::std::atomic<int> emitted_accepted{ 0 };
	::std::atomic<int> emitted_closed{ 0 };

	auto seq = nc::from_blocking_callback<int>(
		[&](auto emitter) {
			callback_thread = ::std::jthread([emitter, &callback_tid, &emitted_accepted, &emitted_closed]() {
				callback_tid.store(::std::this_thread::get_id(), ::std::memory_order_release);
				for (int i = 0; i < 10; ++i)
				{
					auto const st = emitter.emit_and_wait(i);
					if (st == nc::emit_status::accepted)
						emitted_accepted.fetch_add(1, ::std::memory_order_relaxed);
					else if (st == nc::emit_status::closed)
					{
						emitted_closed.fetch_add(1, ::std::memory_order_relaxed);
						break;
					}
				}
			});
			return [&]() {
				unreg_tid.store(::std::this_thread::get_id(), ::std::memory_order_release);
				// 若在 callback_thread 内部直接 join 自身将会抛出异常或死锁
				if (callback_thread.joinable())
					callback_thread.join();
			};
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(unreg_worker.get_scheduler()));

	// 同步 take(3) 接收器：在第 3 个元素处直接在 callback_thread 上同步返回 set_stopped()
	auto rcvr = custom_seq_receiver{
		&tracker,
		stop_src.get_token(),
		[&](auto item_sndr) {
			return ::std::move(item_sndr)
				| ::stdexec::let_value([&](int) noexcept {
					auto const n = received.fetch_add(1, ::std::memory_order_acq_rel) + 1;
					return maybe_stop_sender{ n >= 3 };
				});
		}
	};

	auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
	::stdexec::start(op);

	// 未触发 stop_token 的下游主动中断必须通过 set_value_unless_stopped 发射 set_value()
	CHECK(tracker.wait() == term_result::value);
	CHECK(received.load() == 3);
	CHECK(emitted_accepted.load() == 3);
	CHECK(unreg_tid.load() != callback_tid.load());
}

TEST_CASE("from_blocking_callback: finite set_error with drain_then_error vs fail_fast")
{
	SUBCASE("drain_then_error")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_tracker tracker{};
		::std::vector<int> seen{};

		auto seq = nc::from_blocking_callback<int>(
			[](auto emitter) {
				CHECK(emitter.emit_and_wait(10) == nc::emit_status::accepted);
				CHECK(emitter.emit_and_wait(20) == nc::emit_status::accepted);
				emitter.set_error(42);
				CHECK(emitter.emit_and_wait(30) == nc::emit_status::closed);
			},
			nc::with_std_blocking_wait(),
			nc::catch_exceptions,
			nc::error_types<int>{},
			nc::stream_error::drain_then_error{});

		auto rcvr = custom_seq_receiver{
			&tracker,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr) | ::stdexec::then([&](int v) noexcept { seen.push_back(v); });
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(tracker.wait() == term_result::error_int);
		CHECK(tracker.err_code == 42);
		CHECK(seen == ::std::vector<int>{ 10, 20 });
	}

	SUBCASE("fail_fast drops queued producers immediately")
	{
		worker_loop consumer_worker{};
		::stdexec::inplace_stop_source stop_src{};
		terminal_tracker tracker{};
		::std::latch active_in_consumer{ 1 };
		::std::latch release_consumer{ 1 };
		::std::atomic<int> queued_status_closed{ 0 };
		::std::jthread t_active;
		::std::jthread t_queued;

		auto seq = nc::from_blocking_callback<int>(
			[&](auto emitter) {
				t_active = ::std::jthread([emitter]() {
					CHECK(emitter.emit_and_wait(1) == nc::emit_status::accepted);
				});
				active_in_consumer.wait();
				t_queued = ::std::jthread([emitter, &queued_status_closed]() {
					auto const st = emitter.emit_and_wait(2);
					if (st == nc::emit_status::closed)
						queued_status_closed.fetch_add(1, ::std::memory_order_acq_rel);
				});
				::std::this_thread::sleep_for(::std::chrono::milliseconds{ 20 });
				emitter.set_error(99);
				return [&]() {
					if (t_active.joinable()) t_active.join();
					if (t_queued.joinable()) t_queued.join();
				};
			},
			nc::with_std_blocking_wait(),
			nc::catch_exceptions,
			nc::error_types<int>{},
			nc::stream_error::fail_fast{},
			nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

		::std::vector<int> seen{};
		auto rcvr = custom_seq_receiver{
			&tracker,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr)
					| ::stdexec::continues_on(consumer_worker.get_scheduler())
					| ::stdexec::then([&](int v) noexcept {
						seen.push_back(v);
						active_in_consumer.count_down();
						release_consumer.wait();
					});
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		// 在 fail_fast 策略下，排队生产者必须在活跃消费者完成之前立即唤醒
		auto const deadline = ::std::chrono::steady_clock::now() + ::std::chrono::seconds{ 3 };
		while (queued_status_closed.load(::std::memory_order_acquire) < 1
			&& ::std::chrono::steady_clock::now() < deadline)
		{
			::std::this_thread::sleep_for(::std::chrono::milliseconds{ 5 });
		}
		CHECK(queued_status_closed.load() == 1);

		release_consumer.count_down();
		CHECK(tracker.wait() == term_result::error_int);
		CHECK(tracker.err_code == 99);
		CHECK(seen == ::std::vector<int>{ 1 });
	}
}

TEST_CASE("from_blocking_callback: async_fenced and shared_unfenced unregister modes")
{
	SUBCASE("async_fenced callback")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_tracker tracker{};
		::std::atomic<bool> unreg_started{ false };
		::std::jthread async_fence_thread;

		auto seq = nc::from_blocking_callback<int>(
			[&](auto emitter) {
				CHECK(emitter.emit_and_wait(7) == nc::emit_status::accepted);
				emitter.set_done();
				return [&](auto on_done) noexcept {
					unreg_started.store(true, ::std::memory_order_release);
					async_fence_thread = ::std::jthread([on_done]() {
						::std::this_thread::sleep_for(::std::chrono::milliseconds{ 15 });
						on_done();
					});
				};
			},
			nc::with_std_blocking_wait(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{});

		int got = 0;
		auto rcvr = custom_seq_receiver{
			&tracker,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr) | ::stdexec::then([&](int v) noexcept { got = v; });
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(tracker.wait() == term_result::value);
		CHECK(unreg_started.load());
		CHECK(got == 7);
		if (async_fence_thread.joinable())
			async_fence_thread.join();
	}

	SUBCASE("shared_unfenced straggler callback after op_state destruction is safe")
	{
		::std::function<nc::emit_status(int)> straggler_cb;
		{
			auto seq = nc::from_blocking_callback<int>(
				[&](auto emitter) {
					straggler_cb = [emitter](int v) { return emitter.emit_and_wait(v); };
					CHECK(emitter.emit_and_wait(11) == nc::emit_status::accepted);
					emitter.set_done();
				},
				nc::with_std_blocking_wait(),
				nc::catch_exceptions,
				nc::unregister_mode::shared_unfenced{});

			int got = 0;
			auto pipeline = ::std::move(seq)
				| ::exec::transform_each(::stdexec::then([&](int v) { got = v; }))
				| ::exec::ignore_all_values();
			auto res = ::stdexec::sync_wait(::std::move(pipeline));
			REQUIRE(res.has_value());
			CHECK(got == 11);
		}
		// 此时 op_state 已完全销毁，滞留回调必须安全返回 emit_status::closed 且无 UAF
		CHECK(straggler_cb(999) == nc::emit_status::closed);
	}
}

TEST_CASE("from_blocking_callback: set_next exception wakes producer cleanly and emits set_error")
{
	::stdexec::inplace_stop_source stop_src{};
	terminal_tracker tracker{};
	::std::atomic<bool> unreg_called{ false };

	auto seq = nc::from_blocking_callback<int>(
		[&](auto emitter) {
			auto const st = emitter.emit_and_wait(1);
			CHECK(st == nc::emit_status::closed);
			return [&]() { unreg_called.store(true); };
		},
		nc::with_std_blocking_wait(),
		nc::catch_exceptions);

	auto op = ::exec::subscribe(::std::move(seq), throwing_receiver{ &tracker, stop_src.get_token() });
	::stdexec::start(op);

	CHECK(tracker.wait() == term_result::error_exc);
	CHECK(tracker.exc_msg == "set_next boom");
	CHECK(unreg_called.load());
}

TEST_CASE("from_blocking_callback: custom RTOS blocking_wait_policy (notifies_under_lock == false) & void events")
{
	worker_loop consumer_worker{};
	::std::atomic<int> count{ 0 };
	::std::vector<::std::jthread> producers{};
	::std::atomic<int> finished{ 0 };

	auto seq = nc::from_blocking_callback<>(
		[&](auto emitter) {
			for (int t = 0; t < 3; ++t)
			{
				producers.emplace_back([emitter, &finished]() {
					for (int i = 0; i < 20; ++i)
					{
						CHECK(emitter.emit_and_wait() == nc::emit_status::accepted);
					}
					if (finished.fetch_add(1, ::std::memory_order_acq_rel) + 1 == 3)
						emitter.set_done();
				});
			}
			return [&]() {
				for (auto& th : producers)
					if (th.joinable())
						th.join();
			};
		},
		nc::with_blocking_wait<simulated_rtos_wait_policy>(),
		nc::catch_exceptions,
		nc::unregister_mode::offload_to(consumer_worker.get_scheduler()));

	auto pipeline = ::std::move(seq)
		| ::exec::transform_each(
			::stdexec::continues_on(consumer_worker.get_scheduler())
			| ::stdexec::then([&]() { count.fetch_add(1, ::std::memory_order_relaxed); }))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(pipeline));
	REQUIRE(res.has_value());
	CHECK(count.load() == 60);
}

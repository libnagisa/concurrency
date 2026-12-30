#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/sequence/from_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/dynamic_fifo.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 手动异步闸门，用于让测试确定性地保持 next_op 处于活跃状态
	struct manual_gate
	{
		::std::function<void()> resume;
		::std::atomic<bool> ready{ false };

		struct sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

			manual_gate* gate;

			template <class Rcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				manual_gate* gate;
				Rcvr rcvr;

				auto start() & noexcept -> void
				{
					gate->resume = [this]() { ::stdexec::set_value(::std::move(rcvr)); };
					gate->ready.store(true, ::std::memory_order_release);
				}
			};

			template <::stdexec::receiver Rcvr>
			auto connect(Rcvr rcvr) const -> op<Rcvr>
			{
				return op<Rcvr>{ gate, ::std::move(rcvr) };
			}
		};

		auto trigger() -> void
		{
			auto fn = ::std::exchange(resume, nullptr);
			ready.store(false, ::std::memory_order_release);
			REQUIRE(fn);
			fn();
		}
	};
}

TEST_CASE("from_callback basic finite int stream with sync_wait")
{
	bool unregistered = false;
	::std::vector<int> seen;
	::std::jthread producer;

	auto seq = nc::from_callback<int>(
		[&](auto emitter) {
			producer = ::std::jthread([emitter]() {
				for (int i = 1; i <= 5; ++i)
					CHECK(emitter.try_emit(i) == nc::emit_status::accepted);
				emitter.set_done();
			});
			return [&]() noexcept {
				if (producer.joinable() && producer.get_id() != ::std::this_thread::get_id())
					producer.join();
				unregistered = true;
			};
		},
		nc::with_std_mutex(),
		nc::catch_exceptions,
		nc::backpressure::bounded_fifo<8>{});

	static_assert(::exec::sequence_sender<decltype(seq), ::stdexec::env<>>);

	auto work = ::std::move(seq)
		| ::exec::transform_each(::stdexec::then([&](int v) { seen.push_back(v); }))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(work));
	REQUIRE(res.has_value());
	CHECK(unregistered);
	CHECK(seen == ::std::vector<int>{ 1, 2, 3, 4, 5 });
}

TEST_CASE("from_callback backpressure policies: drop_when_busy, latest, bounded_fifo, dynamic_fifo")
{
	SUBCASE("drop_when_busy drops while next_op is active")
	{
		manual_gate gate;
		::std::vector<int> seen;
		bool done = false;

		struct test_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			bool* done;
			auto set_value() && noexcept -> void { *done = true; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void()> done_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				done_fn = [emitter]() { emitter.set_done(); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::drop_when_busy{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), test_rcvr{ &done });
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);
		CHECK(gate.ready.load());
		CHECK(emit_fn(2) == nc::emit_status::dropped);
		CHECK(emit_fn(3) == nc::emit_status::dropped);
		gate.trigger();
		CHECK(emit_fn(4) == nc::emit_status::accepted);
		done_fn();
		CHECK(emit_fn(5) == nc::emit_status::closed);
		gate.trigger();

		CHECK(done);
		CHECK(seen == ::std::vector<int>{ 1, 4 });
	}

	SUBCASE("latest conflates unread items")
	{
		manual_gate gate;
		::std::vector<int> seen;
		bool done = false;

		struct test_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			bool* done;
			auto set_value() && noexcept -> void { *done = true; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void()> done_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				done_fn = [emitter]() { emitter.set_done(); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::latest{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), test_rcvr{ &done });
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);
		CHECK(emit_fn(2) == nc::emit_status::accepted);
		CHECK(emit_fn(3) == nc::emit_status::overwritten);
		CHECK(emit_fn(4) == nc::emit_status::overwritten);
		done_fn();
		gate.trigger(); // 结束 1 -> 启动 4
		CHECK(!done);
		gate.trigger(); // 结束 4 -> EOF
		CHECK(done);
		CHECK(seen == ::std::vector<int>{ 1, 4 });
	}

	SUBCASE("bounded_fifo drop_newest and drop_oldest")
	{
		manual_gate gate;
		::std::vector<int> seen;
		bool done = false;

		struct test_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			bool* done;
			auto set_value() && noexcept -> void { *done = true; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void()> done_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				done_fn = [emitter]() { emitter.set_done(); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<2, nc::overflow::drop_oldest>{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), test_rcvr{ &done });
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);    // 正在执行中
		CHECK(emit_fn(2) == nc::emit_status::accepted);    // 缓冲 [2]
		CHECK(emit_fn(3) == nc::emit_status::accepted);    // 缓冲 [2, 3]
		CHECK(emit_fn(4) == nc::emit_status::overwritten); // 覆写最旧，缓冲 [3, 4]
		done_fn();
		gate.trigger();
		gate.trigger();
		gate.trigger();
		CHECK(done);
		CHECK(seen == ::std::vector<int>{ 1, 3, 4 });
	}

	SUBCASE("dynamic_fifo drop_newest")
	{
		manual_gate gate;
		::std::vector<int> seen;
		bool done = false;

		struct test_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			bool* done;
			auto set_value() && noexcept -> void { *done = true; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void()> done_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				done_fn = [emitter]() { emitter.set_done(); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::dynamic_fifo<nc::overflow::drop_newest>{ 2 });

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), test_rcvr{ &done });
		::stdexec::start(op);

		CHECK(emit_fn(10) == nc::emit_status::accepted);
		CHECK(emit_fn(20) == nc::emit_status::accepted);
		CHECK(emit_fn(30) == nc::emit_status::accepted);
		CHECK(emit_fn(40) == nc::emit_status::dropped);
		done_fn();
		gate.trigger();
		gate.trigger();
		gate.trigger();
		CHECK(done);
		CHECK(seen == ::std::vector<int>{ 10, 20, 30 });
	}
}

TEST_CASE("from_callback move-only, void, multi-arg, initializer_list safety, and per-item errors")
{
	SUBCASE("move-only unique_ptr<int>")
	{
		int sum = 0;
		auto seq = nc::from_callback<::std::unique_ptr<int>>(
			[&](auto emitter) {
				CHECK(emitter.try_emit(::std::make_unique<int>(10)) == nc::emit_status::accepted);
				CHECK(emitter.try_emit(::std::make_unique<int>(32)) == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](::std::unique_ptr<int> p) { sum += *p; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(sum == 42);
	}

	SUBCASE("void events (zero-arg try_emit)")
	{
		int count = 0;
		auto seq = nc::from_callback<>(
			[&](auto emitter) {
				for (int i = 0; i < 4; ++i)
					CHECK(emitter.try_emit() == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&]() { ++count; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(count == 4);
	}

	SUBCASE("multi-arg emission")
	{
		::std::vector<::std::pair<int, ::std::string>> seen;
		auto seq = nc::from_callback<int, ::std::string>(
			[&](auto emitter) {
				CHECK(emitter.try_emit(1, "one") == nc::emit_status::accepted);
				CHECK(emitter.try_emit(2, "two") == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](int a, ::std::string b) { seen.emplace_back(a, ::std::move(b)); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		REQUIRE(seen.size() == 2);
		CHECK(seen[0] == ::std::pair{ 1, ::std::string("one") });
		CHECK(seen[1] == ::std::pair{ 2, ::std::string("two") });
	}

	SUBCASE("parenthesized placement-new avoids std::initializer_list hijacking for std::vector<int>(3, 7)")
	{
		::std::vector<int> received;
		auto seq = nc::from_callback<::std::vector<int>>(
			[&](auto emitter) {
				// 构造 std::vector<int>(3, 7) => {7, 7, 7}，而非 {3, 7}！
				CHECK(emitter.try_emit(::std::size_t{ 3 }, 7) == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<2>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](::std::vector<int> v) { received = ::std::move(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(received == ::std::vector<int>{ 7, 7, 7 });
	}

	SUBCASE("per-item recoverable errors via item_error_types (same type as value int!)")
	{
		::std::vector<int> seen;
		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				CHECK(emitter.try_emit(1) == nc::emit_status::accepted);
				CHECK(emitter.try_emit_error(-99) == nc::emit_status::accepted);
				CHECK(emitter.try_emit(2) == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::item_error_types<int>{},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(
				::stdexec::upon_error([](int err) noexcept { return err; })
				| ::stdexec::then([&](int v) { seen.push_back(v); }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == ::std::vector<int>{ 1, -99, 2 });
	}

	SUBCASE("non-movable RAII unreg guard + order-independent policy tags")
	{
		bool guard_destroyed = false;
		struct non_movable_guard
		{
			bool* flag;
			explicit non_movable_guard(bool* f) noexcept : flag{ f } {}
			non_movable_guard(non_movable_guard&&) = delete;
			~non_movable_guard() noexcept { *flag = true; }
		};

		int seen = 0;
		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emitter.try_emit(7);
				emitter.set_done();
				return non_movable_guard{ &guard_destroyed };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::stream_error::fail_fast{},
			nc::unregister_mode::sync_fenced{},
			nc::backpressure::latest{});

		auto res = ::stdexec::sync_wait(
			::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](int v) { seen = v; }))
			| ::exec::ignore_all_values());
		REQUIRE(res.has_value());
		CHECK(seen == 7);
		CHECK(guard_destroyed);
	}
}

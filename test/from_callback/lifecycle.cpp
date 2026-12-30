#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <atomic>
#include <exception>
#include <functional>
#include <stdexcept>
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
	struct manual_gate
	{
		::std::function<void()> resume;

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
				}
			};

			template <::stdexec::receiver Rcvr>
			auto connect(Rcvr rcvr) const -> op<Rcvr> { return op<Rcvr>{ gate, ::std::move(rcvr) }; }
		};

		auto trigger() -> void
		{
			auto fn = ::std::exchange(resume, nullptr);
			REQUIRE(fn);
			fn();
		}
	};

	// 接收 N 个元素后以 set_stopped 中断的序列接收器，并记录精确的终态信号
	struct break_after_n_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		int limit;
		int count{ 0 };
		::std::vector<int>* seen;
		int* terminal_code; // 1 = 值完成, 2 = 错误, 3 = 取消
		::stdexec::inplace_stop_token stop_tok{};

		struct item_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			break_after_n_receiver* parent;
			auto set_value(int v) && noexcept -> void { parent->seen->push_back(v); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		template <class ItemSender>
		struct next_sndr
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t(), ::stdexec::set_stopped_t()>;

			break_after_n_receiver* parent;
			ItemSender item;

			template <class NextRcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				break_after_n_receiver* parent;
				ItemSender item;
				NextRcvr rcvr;

				auto start() & noexcept -> void
				{
					auto item_op = ::stdexec::connect(::std::move(item), item_rcvr{ parent });
					::stdexec::start(item_op);
					++parent->count;
					if (parent->count >= parent->limit)
						::stdexec::set_stopped(::std::move(rcvr));
					else
						::stdexec::set_value(::std::move(rcvr));
				}
			};

			template <::stdexec::receiver NextRcvr>
			auto connect(NextRcvr rcvr) && -> op<NextRcvr>
			{
				return op<NextRcvr>{ parent, ::std::move(item), ::std::move(rcvr) };
			}
		};

		template <class ItemSender>
		auto set_next(ItemSender&& item) -> next_sndr<::std::remove_cvref_t<ItemSender>>
		{
			return { this, ::std::forward<ItemSender>(item) };
		}

		auto set_value() && noexcept -> void { *terminal_code = 1; }
		auto set_error(::std::exception_ptr) && noexcept -> void { *terminal_code = 2; }
		auto set_error(int) && noexcept -> void { *terminal_code = 2; }
		auto set_stopped() && noexcept -> void { *terminal_code = 3; }

		auto get_env() const noexcept
		{
			return ::stdexec::prop{ ::stdexec::get_stop_token, stop_tok };
		}
	};

	struct throwing_set_next_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		::std::exception_ptr* captured_err;
		bool* got_value;

		template <class ItemSender>
		auto set_next(ItemSender&&) -> decltype(::stdexec::just())
		{
			throw ::std::runtime_error("set_next boom");
		}

		auto set_value() && noexcept -> void { *got_value = true; }
		auto set_error(::std::exception_ptr ep) && noexcept -> void { *captured_err = ep; }
		auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	struct stress_rcvr
	{
		using receiver_concept = ::stdexec::receiver_t;
		manual_gate* gate;
		int* count;
		::std::int64_t* sum;
		bool* done;

		struct item_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			int* out;
			auto set_value(int v) && noexcept -> void { *out = v; }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		template <class ItemSender>
		struct next_sndr
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;
			stress_rcvr* parent;
			ItemSender item;

			template <class NextRcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				stress_rcvr* parent;
				ItemSender item;
				NextRcvr rcvr;

				auto start() & noexcept -> void
				{
					int v = -1;
					auto item_op = ::stdexec::connect(::std::move(item), item_rcvr{ &v });
					::stdexec::start(item_op);
					++(*parent->count);
					*parent->sum += v;
					if (v == 0)
					{
						parent->gate->resume = [this]() { ::stdexec::set_value(::std::move(rcvr)); };
					}
					else
					{
						::stdexec::set_value(::std::move(rcvr)); // 同步完成
					}
				}
			};

			template <::stdexec::receiver NextRcvr>
			auto connect(NextRcvr rcvr) && -> op<NextRcvr> { return { parent, ::std::move(item), ::std::move(rcvr) }; }
		};

		template <class ItemSender>
		auto set_next(ItemSender&& item) -> next_sndr<::std::remove_cvref_t<ItemSender>>
		{
			return { this, ::std::forward<ItemSender>(item) };
		}

		auto set_value() && noexcept -> void { *done = true; }
		auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
		auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};
}

TEST_CASE("callback firing synchronously inside register()")
{
	SUBCASE("drop_when_busy delivers initial sync callback inside register() and defers unreg until register() returns")
	{
		bool unreg_called = false;
		bool reg_returned = false;
		::std::vector<int> seen;
		int terminal_code = 0;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				CHECK(emitter.try_emit(11) == nc::emit_status::accepted);
				CHECK(emitter.try_emit(22) == nc::emit_status::accepted); // 第 2 个元素触发下游中断
				CHECK(!unreg_called); // 仍在 register() 内部时绝不可提前注销！
				reg_returned = true;
				return [&]() noexcept {
					CHECK(reg_returned);
					unreg_called = true;
				};
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::drop_when_busy{});

		auto op = ::exec::subscribe(::std::move(seq), break_after_n_receiver{ 2, 0, &seen, &terminal_code });
		::stdexec::start(op);

		CHECK(unreg_called);
		CHECK(seen == ::std::vector<int>{ 11, 22 });
		CHECK(terminal_code == 1); // 非取消 token 下的下游中断应以 set_value 完成（set_value_unless_stopped 语义）
	}

	SUBCASE("registrar throws AFTER starting an async next_op: waits for next_op before emitting set_error")
	{
		manual_gate gate;
		::std::vector<int> seen;
		bool got_error = false;
		::std::string err_msg;

		struct err_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			bool* got_error;
			::std::string* err_msg;
			auto set_value() && noexcept -> void { FAIL("unexpected value"); }
			auto set_error(::std::exception_ptr ep) && noexcept -> void
			{
				*got_error = true;
				try { ::std::rethrow_exception(ep); }
				catch (::std::exception const& e) { *err_msg = e.what(); }
			}
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				CHECK(emitter.try_emit(99) == nc::emit_status::accepted); // 启动异步 next_op
				throw ::std::runtime_error("register failed");
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), err_rcvr{ &got_error, &err_msg });
		::stdexec::start(op);

		CHECK(seen == ::std::vector<int>{ 99 });
		CHECK(!got_error); // next_op 仍活跃时绝不可提前发送终态错误！
		gate.trigger();
		CHECK(got_error);
		CHECK(err_msg == "register failed");
	}
}

TEST_CASE("100k synchronous next_op drain loop does not overflow stack")
{
	constexpr int N = 100'000;
	int count = 0;
	::std::int64_t sum = 0;
	manual_gate gate;
	bool done = false;

	::std::function<nc::emit_status(int)> emit_fn;
	::std::function<void()> done_fn;

	auto seq = nc::from_callback<int>(
		[&](auto emitter) {
			emit_fn = [emitter](int x) { return emitter.try_emit(x); };
			done_fn = [emitter]() { emitter.set_done(); };
		},
		nc::with_std_mutex(),
		nc::catch_exceptions,
		nc::backpressure::dynamic_fifo<>{ static_cast<::std::size_t>(N) });

	auto op = ::exec::subscribe(::std::move(seq), stress_rcvr{ &gate, &count, &sum, &done });
	::stdexec::start(op);

	CHECK(emit_fn(0) == nc::emit_status::accepted); // 在闸门处暂停
	for (int i = 1; i <= N; ++i)
		REQUIRE(emit_fn(i) == nc::emit_status::accepted);
	done_fn();

	// 放行元素 0 -> 迭代排空循环以 O(1) 栈深排空全部 100,000 个同步完成元素
	gate.trigger();

	CHECK(done);
	CHECK(count == N + 1);
	CHECK(sum == static_cast<::std::int64_t>(N) * (N + 1) / 2);
}

TEST_CASE("finite stream set_error: drain_then_error vs fail_fast")
{
	SUBCASE("drain_then_error delivers buffered items before set_error")
	{
		manual_gate gate;
		::std::vector<int> seen;
		int err_code = 0;

		struct rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			int* err_code;
			auto set_value() && noexcept -> void { FAIL("unexpected value"); }
			auto set_error(int e) && noexcept -> void { *err_code = e; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected eptr"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void(int)> err_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				err_fn = [emitter](int e) { emitter.set_error(e); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{},
			nc::error_types<int>{},
			nc::stream_error::drain_then_error{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), rcvr{ &err_code });
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);
		CHECK(emit_fn(2) == nc::emit_status::accepted);
		CHECK(emit_fn(3) == nc::emit_status::accepted);
		err_fn(404);
		CHECK(emit_fn(4) == nc::emit_status::closed);
		gate.trigger(); // 1 -> 2
		CHECK(err_code == 0);
		gate.trigger(); // 2 -> 3
		CHECK(err_code == 0);
		gate.trigger(); // 3 -> 发送 set_error(404)
		CHECK(err_code == 404);
		CHECK(seen == ::std::vector<int>{ 1, 2, 3 });
	}

	SUBCASE("fail_fast clears buffered items immediately")
	{
		manual_gate gate;
		::std::vector<int> seen;
		int err_code = 0;

		struct rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			int* err_code;
			auto set_value() && noexcept -> void { FAIL("unexpected value"); }
			auto set_error(int e) && noexcept -> void { *err_code = e; }
			auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected eptr"); }
			auto set_stopped() && noexcept -> void { FAIL("unexpected stopped"); }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		::std::function<nc::emit_status(int)> emit_fn;
		::std::function<void(int)> err_fn;

		auto seq = nc::from_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int x) { return emitter.try_emit(x); };
				err_fn = [emitter](int e) { emitter.set_error(e); };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::backpressure::bounded_fifo<4>{},
			nc::error_types<int>{},
			nc::stream_error::fail_fast{});

		auto work = ::std::move(seq)
			| ::exec::transform_each(::stdexec::let_value([&](int v) {
				seen.push_back(v);
				return manual_gate::sender{ &gate };
			}))
			| ::exec::ignore_all_values();

		auto op = ::stdexec::connect(::std::move(work), rcvr{ &err_code });
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);
		CHECK(emit_fn(2) == nc::emit_status::accepted);
		CHECK(emit_fn(3) == nc::emit_status::accepted);
		err_fn(500);
		gate.trigger(); // 结束 1 -> 立即发送 set_error(500)，丢弃 2 与 3
		CHECK(err_code == 500);
		CHECK(seen == ::std::vector<int>{ 1 });
	}
}

TEST_CASE("throwing set_next unregisters cleanly and emits set_error(exception_ptr)")
{
	bool unreg_called = false;
	::std::exception_ptr captured;
	bool got_value = false;

	auto seq = nc::from_callback<int>(
		[&](auto emitter) {
			emitter.try_emit(1);
			return [&]() noexcept { unreg_called = true; };
		},
		nc::with_std_mutex(),
		nc::catch_exceptions,
		nc::backpressure::bounded_fifo<4>{});

	auto op = ::exec::subscribe(::std::move(seq), throwing_set_next_receiver{ &captured, &got_value });
	::stdexec::start(op);

	CHECK(unreg_called);
	CHECK(!got_value);
	REQUIRE(captured != nullptr);
	CHECK_THROWS_AS(::std::rethrow_exception(captured), ::std::runtime_error);
}

TEST_CASE("pre-stopped stop_token fast path never calls registrar")
{
	bool reg_called = false;
	::std::vector<int> seen;
	int terminal_code = 0;

	::stdexec::inplace_stop_source ss;
	ss.request_stop();

	auto seq = nc::from_callback<int>(
		[&](auto) { reg_called = true; },
		nc::with_std_mutex(),
		nc::catch_exceptions,
		nc::backpressure::drop_when_busy{});

	auto op = ::exec::subscribe(::std::move(seq), break_after_n_receiver{ 5, 0, &seen, &terminal_code, ss.get_token() });
	::stdexec::start(op);

	CHECK(!reg_called);
	CHECK(terminal_code == 3); // 预期 set_stopped
}

TEST_CASE("stop_token cancels active stream and clears buffered items")
{
	manual_gate gate;
	::std::vector<int> seen;
	bool stopped = false;
	bool unreg_called = false;

	::stdexec::inplace_stop_source ss;

	struct rcvr
	{
		using receiver_concept = ::stdexec::receiver_t;
		bool* stopped;
		::stdexec::inplace_stop_token tok;
		auto set_value() && noexcept -> void { FAIL("unexpected value"); }
		auto set_error(::std::exception_ptr) && noexcept -> void { FAIL("unexpected error"); }
		auto set_stopped() && noexcept -> void { *stopped = true; }
		auto get_env() const noexcept { return ::stdexec::prop{ ::stdexec::get_stop_token, tok }; }
	};

	::std::function<nc::emit_status(int)> emit_fn;
	auto seq = nc::from_callback<int>(
		[&](auto emitter) {
			emit_fn = [emitter](int x) { return emitter.try_emit(x); };
			return [&]() noexcept { unreg_called = true; };
		},
		nc::with_std_mutex(),
		nc::catch_exceptions,
		nc::backpressure::bounded_fifo<8>{});

	auto work = ::std::move(seq)
		| ::exec::transform_each(::stdexec::let_value([&](int v) {
			seen.push_back(v);
			return manual_gate::sender{ &gate };
		}))
		| ::exec::ignore_all_values();

	auto op = ::stdexec::connect(::std::move(work), rcvr{ &stopped, ss.get_token() });
	::stdexec::start(op);

	CHECK(emit_fn(1) == nc::emit_status::accepted);
	CHECK(emit_fn(2) == nc::emit_status::accepted);
	CHECK(emit_fn(3) == nc::emit_status::accepted);
	ss.request_stop();
	CHECK(!stopped);      // 必须等待活跃 next_op 结束！
	CHECK(!unreg_called); // 必须等待活跃 next_op 结束！
	CHECK(emit_fn(4) == nc::emit_status::closed);
	gate.trigger();
	CHECK(unreg_called);
	CHECK(stopped);
	CHECK(seen == ::std::vector<int>{ 1 });
}

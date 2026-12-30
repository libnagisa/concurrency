#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <doctest/doctest.h>
#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/sequence/from_inline_callback.h>
#include <nagisa/concurrency/sequence/std_support.h>
#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/shared_unfenced.h>
#include <nagisa/concurrency/schedulers/std_run_loop.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	struct non_copyable_sensor
	{
		int channel{};
		int reading{};

		explicit non_copyable_sensor(int ch, int r) noexcept : channel{ ch }, reading{ r } {}
		non_copyable_sensor(non_copyable_sensor const&) = delete;
		non_copyable_sensor(non_copyable_sensor&&) = delete;
	};

	// 裸机 / ISR 风格自定义临界区（无 std::mutex，全程 noexcept）
	struct fake_irq_critical_section
	{
		::std::atomic<int>* irq_depth{ nullptr };

		template <class Fn>
		auto call_in_critical_section(Fn&& fn) const noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			if (irq_depth)
				irq_depth->fetch_add(1, ::std::memory_order_acquire);
			struct restore_t
			{
				::std::atomic<int>* p;
				~restore_t() noexcept
				{
					if (p)
						p->fetch_sub(1, ::std::memory_order_release);
				}
			} guard{ irq_depth };
			return ::std::forward<Fn>(fn)();
		}
	};

	enum class term_result { pending, value, error_int, error_exc, stopped };

	struct terminal_state
	{
		::std::atomic<term_result> result{ term_result::pending };
		int err_code{ 0 };
		::std::string exc_msg{};
	};

	struct stop_env
	{
		::stdexec::inplace_stop_token st;
		[[nodiscard]] auto query(::stdexec::get_stop_token_t) const noexcept -> ::stdexec::inplace_stop_token
		{
			return st;
		}
	};

	template <class NextFn>
	struct sync_seq_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		terminal_state* state;
		::stdexec::inplace_stop_token st;
		NextFn next_fn;

		template <::stdexec::sender Item>
		auto set_next(Item&& item) noexcept(noexcept(next_fn(::std::forward<Item>(item))))
		{
			return next_fn(::std::forward<Item>(item));
		}

		auto set_value() && noexcept -> void { state->result.store(term_result::value, ::std::memory_order_release); }
		auto set_stopped() && noexcept -> void { state->result.store(term_result::stopped, ::std::memory_order_release); }
		auto set_error(int e) && noexcept -> void
		{
			state->err_code = e;
			state->result.store(term_result::error_int, ::std::memory_order_release);
		}
		auto set_error(::std::exception_ptr ep) && noexcept -> void
		{
			try { ::std::rethrow_exception(ep); }
			catch (::std::exception const& ex) { state->exc_msg = ex.what(); }
			catch (...) { state->exc_msg = "unknown"; }
			state->result.store(term_result::error_exc, ::std::memory_order_release);
		}

		[[nodiscard]] auto get_env() const noexcept -> stop_env { return stop_env{ st }; }
	};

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

	struct nothrow_item_rcvr
	{
		using receiver_concept = ::stdexec::receiver_t;
		terminal_state* state;
		int* sum;

		struct item_op_sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;
			int val;
			int* sum;

			template <class R>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				R r;
				int val;
				int* sum;
				auto start() & noexcept -> void
				{
					*sum += val;
					::stdexec::set_value(::std::move(r));
				}
			};
			template <::stdexec::receiver R>
			auto connect(R r) && noexcept -> op<R> { return op<R>{ ::std::move(r), val, sum }; }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		struct grab_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			int* out;
			auto set_value(int v) && noexcept -> void { *out = v; }
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		template <::stdexec::sender Item>
		auto set_next(Item&& item) noexcept -> item_op_sender
		{
			int extracted = 0;
			auto iop = ::stdexec::connect(::std::move(item), grab_rcvr{ &extracted });
			::stdexec::start(iop);
			return item_op_sender{ extracted, sum };
		}

		auto set_value() && noexcept -> void { state->result.store(term_result::value, ::std::memory_order_release); }
		auto set_stopped() && noexcept -> void { state->result.store(term_result::stopped, ::std::memory_order_release); }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};
}

TEST_CASE("from_inline_callback: zero-copy std::span and non-copyable T const& sync pipeline")
{
	SUBCASE("std::span<const std::byte>")
	{
		::std::vector<::std::uint32_t> sums{};
		bool unregistered = false;

		auto seq = nc::from_inline_callback<::std::span<::std::byte const>>(
			[&](auto emitter) {
				for (int i = 1; i <= 10; ++i)
				{
					::std::array<::std::byte, 4> buf{
						static_cast<::std::byte>(i),
						static_cast<::std::byte>(i),
						static_cast<::std::byte>(i),
						static_cast<::std::byte>(i),
					};
					CHECK(emitter.emit(::std::span<::std::byte const>{ buf }) == nc::emit_status::accepted);
				}
				emitter.set_done();
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto pipeline = ::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](::std::span<::std::byte const> s) {
				::std::uint32_t sum = 0;
				for (auto b : s)
					sum += ::std::to_integer<::std::uint32_t>(b);
				sums.push_back(sum);
			}))
			| ::exec::ignore_all_values();

		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		REQUIRE(res.has_value());
		CHECK(unregistered);
		REQUIRE(sums.size() == 10);
		for (int i = 0; i < 10; ++i)
			CHECK(sums[i] == static_cast<::std::uint32_t>((i + 1) * 4));
	}

	SUBCASE("non-copyable T const&")
	{
		int total = 0;
		auto seq = nc::from_inline_callback<non_copyable_sensor const&>(
			[](auto emitter) {
				for (int i = 1; i <= 5; ++i)
				{
					non_copyable_sensor s{ i, i * 100 };
					CHECK(emitter.emit(s) == nc::emit_status::accepted);
				}
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto pipeline = ::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&](non_copyable_sensor const& s) {
				total += s.reading;
			}))
			| ::exec::ignore_all_values();

		REQUIRE(::stdexec::sync_wait(::std::move(pipeline)).has_value());
		CHECK(total == 1500);
	}
}

TEST_CASE("from_inline_callback: void events, multi-arg views, and finite set_error")
{
	SUBCASE("void events")
	{
		int ticks = 0;
		auto seq = nc::from_inline_callback<>(
			[](auto emitter) {
				for (int i = 0; i < 5; ++i)
					CHECK(emitter.emit() == nc::emit_status::accepted);
				emitter.set_done();
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);
		auto pipeline = ::std::move(seq)
			| ::exec::transform_each(::stdexec::then([&]() { ++ticks; }))
			| ::exec::ignore_all_values();
		REQUIRE(::stdexec::sync_wait(::std::move(pipeline)).has_value());
		CHECK(ticks == 5);
	}

	SUBCASE("multi-arg + set_error")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_state state{};
		::std::vector<int> ids{};
		::std::vector<::std::size_t> lens{};

		auto seq = nc::from_inline_callback<int, ::std::span<char const>>(
			[](auto emitter) {
				char const msg[] = "hello";
				CHECK(emitter.emit(1, ::std::span<char const>{ msg, 5 }) == nc::emit_status::accepted);
				emitter.set_error(-7);
				CHECK(emitter.emit(2, ::std::span<char const>{ msg, 5 }) == nc::emit_status::closed);
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::error_types<int>{});

		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr) | ::stdexec::then([&](int id, ::std::span<char const> sp) noexcept {
					ids.push_back(id);
					lens.push_back(sp.size());
				});
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(state.result == term_result::error_int);
		CHECK(state.err_code == -7);
		CHECK(ids == ::std::vector<int>{ 1 });
		CHECK(lens == ::std::vector<::std::size_t>{ 5 });
	}
}

TEST_CASE("from_inline_callback: downstream break (set_value_unless_stopped) & stop_token")
{
	SUBCASE("downstream break without stop_token emits set_value")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_state state{};
		int seen = 0;
		bool unregistered = false;
		::std::function<nc::emit_status(int)> emit_fn;

		auto seq = nc::from_inline_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int v) { return emitter.emit(v); };
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr)
					| ::stdexec::let_value([&](int) noexcept {
						++seen;
						return maybe_stop_sender{ seen >= 2 };
					});
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(emit_fn(10) == nc::emit_status::accepted);
		CHECK(state.result == term_result::pending);
		CHECK(emit_fn(20) == nc::emit_status::accepted);
		CHECK(state.result == term_result::value);
		CHECK(unregistered);
		CHECK(emit_fn(30) == nc::emit_status::closed);
	}

	SUBCASE("stop_token cancel while idle unregisters and emits set_stopped")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_state state{};
		bool unregistered = false;
		::std::function<nc::emit_status(int)> emit_fn;

		auto seq = nc::from_inline_callback<int>(
			[&](auto emitter) {
				emit_fn = [emitter](int v) { return emitter.emit(v); };
				return [&]() noexcept { unregistered = true; };
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[](auto item_sndr) { return ::std::move(item_sndr) | ::stdexec::then([](int) noexcept {}); }
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(emit_fn(1) == nc::emit_status::accepted);
		stop_src.request_stop();
		CHECK(state.result == term_result::stopped);
		CHECK(unregistered);
		CHECK(emit_fn(2) == nc::emit_status::closed);
	}

	SUBCASE("pre-stopped token skips registration")
	{
		::stdexec::inplace_stop_source stop_src{};
		stop_src.request_stop();
		terminal_state state{};
		bool registered = false;

		auto seq = nc::from_inline_callback<int>(
			[&](auto) { registered = true; },
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[](auto item_sndr) { return ::std::move(item_sndr) | ::stdexec::then([](int) noexcept {}); }
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(state.result == term_result::stopped);
		CHECK_FALSE(registered);
	}
}

TEST_CASE("from_inline_callback: custom baremetal critical section, default no_exception_policy, and offload unregister")
{
	::std::atomic<int> irq_depth{ 0 };
	nc::std_run_loop unreg_loop{};
	::std::jthread unreg_thread{ [&] { unreg_loop.run(); } };

	::stdexec::inplace_stop_source stop_src{};
	terminal_state state{};
	::std::atomic<bool> unreg_ran{ false };
	::std::atomic<::std::thread::id> unreg_tid{};
	auto const caller_tid = ::std::this_thread::get_id();

	auto seq = nc::from_inline_callback<int>(
		[&](auto emitter) noexcept {
			CHECK(emitter.emit(100) == nc::emit_status::accepted);
			CHECK(emitter.emit(200) == nc::emit_status::accepted);
			emitter.set_done();
			return [&]() noexcept {
				unreg_tid.store(::std::this_thread::get_id(), ::std::memory_order_release);
				unreg_ran.store(true, ::std::memory_order_release);
			};
		},
		nc::with_critical_section(fake_irq_critical_section{ &irq_depth }),
		nc::unregister_mode::offload_to<nc::offload_when::always>(unreg_loop.get_scheduler()));

	// 编译期校验：核心默认 no_exception_policy 不声明 set_error_t(std::exception_ptr)
	using sigs_t = decltype(decltype(seq)::template get_completion_signatures<decltype(seq), ::stdexec::env<>>());
	static_assert(::std::is_same_v<sigs_t, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

	int sum = 0;
	auto op = ::exec::subscribe(::std::move(seq), nothrow_item_rcvr{ &state, &sum });
	::stdexec::start(op);

	auto const deadline = ::std::chrono::steady_clock::now() + ::std::chrono::seconds{ 3 };
	while (!unreg_ran.load(::std::memory_order_acquire) && ::std::chrono::steady_clock::now() < deadline)
		::std::this_thread::sleep_for(::std::chrono::milliseconds{ 2 });

	unreg_loop.finish();
	if (unreg_thread.joinable())
		unreg_thread.join();

	CHECK(unreg_ran.load());
	CHECK(unreg_tid.load() != caller_tid);
	CHECK(state.result == term_result::value);
	CHECK(sum == 300);
	CHECK(irq_depth.load() == 0);
}

TEST_CASE("from_inline_callback: async_fenced, shared_unfenced, and registrar exception")
{
	SUBCASE("async_fenced sender")
	{
		nc::std_run_loop loop{};
		::std::jthread th{ [&] { loop.run(); } };
		::stdexec::inplace_stop_source stop_src{};
		terminal_state state{};
		::std::atomic<bool> done{ false };

		auto seq = nc::from_inline_callback<int>(
			[&](auto emitter) {
				CHECK(emitter.emit(5) == nc::emit_status::accepted);
				emitter.set_done();
				return ::stdexec::schedule(loop.get_scheduler());
			},
			nc::with_std_mutex(),
			nc::catch_exceptions,
			nc::unregister_mode::async_fenced{});

		int got = 0;
		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[&](auto item_sndr) {
				return ::std::move(item_sndr) | ::stdexec::then([&](int v) noexcept { got = v; });
			}
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		auto const deadline = ::std::chrono::steady_clock::now() + ::std::chrono::seconds{ 3 };
		while (state.result.load(::std::memory_order_acquire) == term_result::pending && ::std::chrono::steady_clock::now() < deadline)
			::std::this_thread::sleep_for(::std::chrono::milliseconds{ 2 });
		done.store(true);
		loop.finish();
		if (th.joinable())
			th.join();

		CHECK(state.result == term_result::value);
		CHECK(got == 5);
	}

	SUBCASE("shared_unfenced straggler safe")
	{
		::std::function<nc::emit_status(int)> straggler;
		{
			auto seq = nc::from_inline_callback<int>(
				[&](auto emitter) {
					straggler = [emitter](int v) { return emitter.emit(v); };
					CHECK(emitter.emit(42) == nc::emit_status::accepted);
					emitter.set_done();
				},
				nc::with_std_mutex(),
				nc::catch_exceptions,
				nc::unregister_mode::shared_unfenced{});
			int got = 0;
			auto p = ::std::move(seq)
				| ::exec::transform_each(::stdexec::then([&](int v) { got = v; }))
				| ::exec::ignore_all_values();
			REQUIRE(::stdexec::sync_wait(::std::move(p)).has_value());
			CHECK(got == 42);
		}
		CHECK(straggler(123) == nc::emit_status::closed);
	}

	SUBCASE("registrar throws -> set_error(std::exception_ptr)")
	{
		::stdexec::inplace_stop_source stop_src{};
		terminal_state state{};

		auto seq = nc::from_inline_callback<int>(
			[](auto) {
				throw ::std::runtime_error("reg fail");
			},
			nc::with_std_mutex(),
			nc::catch_exceptions);

		auto rcvr = sync_seq_receiver{
			&state,
			stop_src.get_token(),
			[](auto item_sndr) { return ::std::move(item_sndr) | ::stdexec::then([](int) noexcept {}); }
		};

		auto op = ::exec::subscribe(::std::move(seq), ::std::move(rcvr));
		::stdexec::start(op);

		CHECK(state.result == term_result::error_exc);
		CHECK(state.exc_msg == "reg fail");
	}
}

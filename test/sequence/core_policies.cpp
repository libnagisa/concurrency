#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <vector>

#include <doctest/doctest.h>

#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <nagisa/concurrency/sequence.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	struct minimal_unstoppable_rcvr
	{
		using receiver_concept = ::stdexec::receiver_t;

		struct next_snd
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

			template <class Env>
			[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
				-> completion_signatures
			{
				return {};
			}

			template <class Rcvr>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				Rcvr _r;
				auto start() & noexcept -> void { ::stdexec::set_value(::std::move(_r)); }
			};

			template <class Rcvr>
			auto connect(Rcvr&& r) && -> op<::std::remove_cvref_t<Rcvr>>
			{
				return { ::std::forward<Rcvr>(r) };
			}
		};

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		template <class Item>
		auto set_next(Item&&) -> next_snd { return {}; }
		auto set_value() && noexcept -> void {}
	};

	struct sync_unreg_handle
	{
		int* count;
		auto unregister() noexcept -> void { ++(*count); }
	};

	struct callable_only_handle
	{
		auto operator()() noexcept -> void {}
	};

	struct not_a_policy {};

	// 自定义返回值 BackpressurePolicy，证明骨架不焊死 emit() 返回类型。
	struct custom_emit_res
	{
		int code;
	};

	struct custom_bp_policy
	{
		using slot_state_type = nc::empty_t;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& drv, Lane const& lane, Args&&... args) -> custom_emit_res
			{
				auto acq = pool.try_acquire();
				if (!acq)
					return { -1 };
				drv.launch(acq.token(), lane, true, ::std::forward<Args>(args)...);
				return { 77 };
			}

			auto complete(Pool& pool, token_type tok, bool) noexcept
				-> ::nagisa::concurrency::details::complete_result<::nagisa::concurrency::details::no_next_item>
			{
				pool.release(tok);
				return { {}, false };
			}

			auto close(Pool&, bool) noexcept -> bool { return true; }
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return {};
		}
	};

	// 自定义溢出淘汰策略：满队列时直接覆盖并统计次数。
	struct counting_drop_oldest
	{
		inline static int overwrites = 0;

		template <class Queue, class... Args>
		static auto push(Queue& q, Args&&... args) -> bool
		{
			if (q.push_overwrite(::std::forward<Args>(args)...))
				++overwrites;
			return true;
		}
	};

	// 静态验证全部外层 Policy / 辅助策略 concept（正例 + 反例）。
	static_assert(nc::concepts::slot_policy<nc::slot::inline_stack>);
	static_assert(nc::concepts::slot_policy<nc::slot::single_slot>);
	static_assert(nc::concepts::slot_policy<nc::slot::fixed_slots<4>>);
	static_assert(nc::concepts::slot_policy<nc::slot::external_slots>);
	static_assert(!nc::concepts::slot_policy<not_a_policy>);

	static_assert(nc::concepts::backpressure_policy<nc::backpressure::direct>);
	static_assert(nc::concepts::backpressure_policy<nc::backpressure::drop_when_busy>);
	static_assert(nc::concepts::backpressure_policy<nc::backpressure::latest<::std::mutex>>);
	static_assert(nc::concepts::backpressure_policy<nc::backpressure::bounded_fifo<8, ::std::mutex>>);
	static_assert(nc::concepts::backpressure_policy<nc::backpressure::blocking_wait<nc::wait_policy::atomic_wait, ::std::mutex>>);
	static_assert(nc::concepts::backpressure_policy<nc::backpressure::blocking_backpressure<nc::wait_policy::atomic_wait, ::std::mutex>>);
	static_assert(nc::concepts::backpressure_policy<custom_bp_policy>);
	static_assert(!nc::concepts::backpressure_policy<not_a_policy>);

	static_assert(nc::concepts::recursion_policy<nc::recursion::direct>);
	static_assert(nc::concepts::recursion_policy<nc::recursion::trampoline_loop>);
	static_assert(!nc::concepts::recursion_policy<not_a_policy>);

	static_assert(nc::concepts::lifecycle_policy<nc::lifecycle::raw_sync>);
	static_assert(nc::concepts::lifecycle_policy<nc::lifecycle::none<>>);
	static_assert(nc::concepts::lifecycle_policy<nc::lifecycle::guarded_sync<>>);
	static_assert(nc::concepts::lifecycle_policy<nc::lifecycle::async_fenced<>>);
	static_assert(!nc::concepts::lifecycle_policy<not_a_policy>);

	static_assert(nc::concepts::offload_condition<nc::offload_on_callback>);
	static_assert(nc::concepts::offload_condition<nc::offload_always>);
	static_assert(nc::concepts::sync_unregister_handle<sync_unreg_handle>);
	static_assert(!nc::concepts::sync_unregister_handle<callable_only_handle>);
}

TEST_CASE("3a 同步直通保持零额外状态开销且 emit 返回 void")
{
	int count = 0;
	auto reg_fn = [&count](auto em) noexcept {
		static_assert(::std::is_void_v<decltype(em.emit(1))>);
		em.emit(1);
		em.complete();
		(void)count;
	};
	auto seq = nc::from_inline_callback<int>(reg_fn);
	using op_t = decltype(::exec::subscribe(::std::move(seq), minimal_unstoppable_rcvr{}));
	static_assert(sizeof(op_t) <= sizeof(void*) * 2);
}

TEST_CASE("自定义 BackpressurePolicy 返回值透传与自定义 overflow_policy")
{
	SUBCASE("自定义 emit 返回结构体")
	{
		int sum = 0;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				auto r = em.emit(21);
				static_assert(::std::same_as<decltype(r), custom_emit_res>);
				CHECK(r.code == 77);
				em.complete();
			},
			nc::slot::inline_stack{},
			custom_bp_policy{},
			nc::recursion::direct{},
			nc::lifecycle::raw_sync{})
			| ::exec::transform_each(::stdexec::then([&](int v) { sum += v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(sum == 21);
	}

	SUBCASE("自定义 overflow_policy")
	{
		counting_drop_oldest::overwrites = 0;
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<bool> started{ false };
		::std::atomic<bool> release{ false };
		::std::vector<int> out;
		::std::mutex out_m;

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				CHECK(em.emit(1));
				while (!started.load(::std::memory_order_acquire)) {}
				CHECK(em.emit(2));
				CHECK(em.emit(3));
				CHECK(em.emit(4));
				release.store(true, ::std::memory_order_release);
				em.complete(/*from_callback=*/false);
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<2, ::std::mutex, counting_drop_oldest>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int v) {
					if (v == 1)
					{
						started.store(true, ::std::memory_order_release);
						while (!release.load(::std::memory_order_acquire)) {}
					}
					::std::scoped_lock lk{ out_m };
					out.push_back(v);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(counting_drop_oldest::overwrites == 1);
		REQUIRE(out.size() == 3);
		CHECK(out[0] == 1);
		CHECK(out[1] == 3);
		CHECK(out[2] == 4);
	}
}

TEST_CASE("stdexec::just 值语义：0 参、多参、move-only 与 span 值传递")
{
	SUBCASE("0 参")
	{
		int ticks = 0;
		auto seq = nc::from_callback<>([](auto em) {
			(void)em.emit();
			(void)em.emit();
			(void)em.emit();
			em.complete();
		})
			| ::exec::transform_each(::stdexec::then([&]() { ++ticks; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(ticks == 3);
	}

	SUBCASE("多参")
	{
		int acc = 0;
		auto seq = nc::make_push_sequence<int, double>(
			[](auto em) {
				(void)em.emit(2, 3.5);
				(void)em.emit(4, 1.5);
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<4, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::then([&](int a, double b) {
				acc += static_cast<int>(a * b);
			}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(acc == 13);
	}

	SUBCASE("move-only unique_ptr")
	{
		int sum = 0;
		auto seq = nc::from_callback<::std::unique_ptr<int>>([](auto em) {
			(void)em.emit(::std::make_unique<int>(10));
			(void)em.emit(::std::make_unique<int>(32));
			em.complete();
		})
			| ::exec::transform_each(::stdexec::then([&](::std::unique_ptr<int> p) {
				sum += *p;
			}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(sum == 42);
	}

	SUBCASE("std::span 按值传递（3a 同步直通）")
	{
		int sum = 0;
		auto seq = nc::from_inline_callback<::std::span<int const>>([](auto em) {
			::std::array<int, 3> buf{ 3, 4, 5 };
			em.emit(::std::span<int const>{ buf });
			em.complete();
		})
			| ::exec::transform_each(::stdexec::then([&](::std::span<int const> s) {
				for (int v : s) sum += v;
			}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(sum == 12);
	}
}

TEST_CASE("无锁 drop_when_busy 支持单槽与多槽 Range")
{
	SUBCASE("单槽异步忙时丢弃")
	{
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<int> received{ 0 };
		::std::atomic<int> dropped{ 0 };
		::std::atomic<bool> started{ false };
		::std::atomic<bool> release{ false };

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				CHECK(em.emit(1));
				while (!started.load(::std::memory_order_acquire)) {}
				if (!em.emit(2))
					dropped.fetch_add(1);
				release.store(true, ::std::memory_order_release);
				em.complete(/*from_callback=*/false);
			},
			nc::slot::single_slot{},
			nc::backpressure::drop_when_busy{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int) {
					started.store(true, ::std::memory_order_release);
					while (!release.load(::std::memory_order_acquire)) {}
					received.fetch_add(1);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(received.load() == 1);
		CHECK(dropped.load() == 1);
	}

	SUBCASE("fixed_slots<4> 无锁多槽并发")
	{
		::exec::static_thread_pool pool{ 4 };
		::std::atomic<int> in_flight{ 0 };
		::std::atomic<int> max_in_flight{ 0 };
		::std::atomic<int> total{ 0 };
		::std::atomic<bool> hold{ true };

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				int accepted = 0;
				int dropped = 0;
				for (int i = 0; i < 6; ++i)
				{
					if (em.emit(i))
						++accepted;
					else
						++dropped;
				}
				CHECK(accepted == 4);
				CHECK(dropped == 2);
				while (in_flight.load(::std::memory_order_acquire) < 2) {}
				hold.store(false, ::std::memory_order_release);
				em.complete(/*from_callback=*/false);
			},
			nc::slot::fixed_slots<4>{},
			nc::backpressure::drop_when_busy{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int) {
					int cur = in_flight.fetch_add(1) + 1;
					int prev_max = max_in_flight.load();
					while (cur > prev_max && !max_in_flight.compare_exchange_weak(prev_max, cur)) {}
					while (hold.load(::std::memory_order_acquire)) {}
					total.fetch_add(1);
					in_flight.fetch_sub(1);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(total.load() == 4);
		CHECK(max_in_flight.load() >= 2);
	}
}

TEST_CASE("latest / bounded_fifo / external_slots / trampoline_loop")
{
	SUBCASE("latest 覆写旧值")
	{
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<bool> started{ false };
		::std::atomic<bool> release{ false };
		::std::vector<int> out;
		::std::mutex out_m;

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				CHECK(em.emit(1));
				while (!started.load(::std::memory_order_acquire)) {}
				CHECK(em.emit(2));
				CHECK(em.emit(3));
				CHECK(em.emit(4));
				release.store(true, ::std::memory_order_release);
				em.complete(/*from_callback=*/false);
			},
			nc::slot::single_slot{},
			nc::backpressure::latest<::std::mutex>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int v) {
					if (v == 1)
					{
						started.store(true, ::std::memory_order_release);
						while (!release.load(::std::memory_order_acquire)) {}
					}
					::std::scoped_lock lk{ out_m };
					out.push_back(v);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		REQUIRE(out.size() == 2);
		CHECK(out[0] == 1);
		CHECK(out[1] == 4);
	}

	SUBCASE("bounded_fifo drop_oldest")
	{
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<bool> started{ false };
		::std::atomic<bool> release{ false };
		::std::vector<int> out;
		::std::mutex out_m;

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				CHECK(em.emit(1));
				while (!started.load(::std::memory_order_acquire)) {}
				CHECK(em.emit(2));
				CHECK(em.emit(3));
				CHECK(em.emit(4));
				release.store(true, ::std::memory_order_release);
				em.complete(/*from_callback=*/false);
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<2, ::std::mutex, nc::queue_overflow::drop_oldest>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int v) {
					if (v == 1)
					{
						started.store(true, ::std::memory_order_release);
						while (!release.load(::std::memory_order_acquire)) {}
					}
					::std::scoped_lock lk{ out_m };
					out.push_back(v);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		REQUIRE(out.size() == 3);
		CHECK(out[0] == 1);
		CHECK(out[1] == 3);
		CHECK(out[2] == 4);
	}

	SUBCASE("external_slots 直接持有外部字节区间")
	{
		alignas(::std::max_align_t) ::std::array<::std::byte, 4096> arena{};
		int sum = 0;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) {
				for (int i = 1; i <= 5; ++i)
					(void)em.emit(i);
				em.complete();
			},
			nc::slot::external_slots{ arena, 3 },
			nc::backpressure::bounded_fifo<8, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::then([&](int v) { sum += v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(sum == 15);
	}

	SUBCASE("trampoline_loop 10000 次同步重入不爆栈")
	{
		int next = 0;
		int count = 0;
		struct holder { void (*emit_more)(void*); void* ctx; };
		holder h{};

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				static thread_local decltype(em)* ptr = nullptr;
				ptr = &em;
				h.ctx = &next;
				h.emit_more = [](void* p) {
					auto* n = static_cast<int*>(p);
					if (*n < 10000)
						(void)ptr->emit(++(*n));
					else
						ptr->complete();
				};
				(void)em.emit(++next);
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<1024, nc::null_mutex>{})
			| ::exec::transform_each(::stdexec::then([&](int) {
				++count;
				h.emit_more(h.ctx);
			}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(count == 10000);
	}
}

TEST_CASE("3b 阻塞交接与 lifecycle 唯一 .unregister() 约定")
{
	SUBCASE("blocking_wait 异步消费完成销毁前生产者不返回")
	{
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<bool> consumer_done{ false };
		::std::atomic<bool> early{ false };
		int sum = 0;
		::std::jthread producer;

		auto seq = nc::make_push_sequence<::std::span<int const>>(
			[&](auto em) {
				producer = ::std::jthread([em, &consumer_done, &early]() mutable {
					::std::array<int, 4> local{ 1, 2, 3, 4 };
					CHECK(em.emit(::std::span<int const>{ local }));
					if (!consumer_done.load(::std::memory_order_acquire))
						early.store(true);
					em.complete(/*from_callback=*/false);
				});
			},
			nc::slot::single_slot{},
			nc::backpressure::blocking_wait<nc::wait_policy::atomic_wait, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](::std::span<int const> s) {
					::std::this_thread::sleep_for(::std::chrono::milliseconds(15));
					for (int v : s) sum += v;
					consumer_done.store(true, ::std::memory_order_release);
				}))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		producer.join();
		CHECK_FALSE(early.load());
		CHECK(sum == 10);
	}

	SUBCASE("blocking_backpressure 满槽阻塞并在取走值后放行")
	{
		::exec::static_thread_pool pool{ 1 };
		::std::atomic<int> sum{ 0 };
		::std::jthread producer;

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				producer = ::std::jthread([em]() mutable {
					for (int i = 1; i <= 10; ++i)
						CHECK(em.emit(i));
					em.complete(/*from_callback=*/false);
				});
			},
			nc::slot::fixed_slots<2>{},
			nc::backpressure::blocking_backpressure<nc::wait_policy::atomic_wait, ::std::mutex>{})
			| ::exec::transform_each(::stdexec::continues_on(pool.get_scheduler())
				| ::stdexec::then([&](int v) { sum.fetch_add(v); }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		producer.join();
		CHECK(sum.load() == 55);
	}

	SUBCASE("guarded_sync 处理注册期间同步 take(1) 提前反注册")
	{
		int unreg_count = 0;
		int got = 0;
		auto seq = nc::from_callback<int>([&](auto em) {
			(void)em.emit(99);
			(void)em.emit(100);
			return sync_unreg_handle{ &unreg_count };
		})
			| nc::take(1)
			| ::exec::transform_each(::stdexec::then([&](int v) { got = v; }))
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(got == 99);
		CHECK(unreg_count == 1);
	}

	SUBCASE("offload_to 直接按值持有调度器并在其他线程执行 unregister()")
	{
		::exec::static_thread_pool unreg_pool{ 1 };
		::std::atomic<bool> other_thread{ false };
		auto const cb_tid = ::std::this_thread::get_id();

		struct handle
		{
			::std::atomic<bool>* flag;
			::std::thread::id cb_id;
			auto unregister() noexcept -> void
			{
				flag->store(::std::this_thread::get_id() != cb_id);
			}
		};

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				(void)em.emit(1);
				return handle{ &other_thread, cb_tid };
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<8, ::std::mutex>{},
			nc::recursion::trampoline_loop{},
			nc::lifecycle::offload_to{ unreg_pool.get_scheduler() })
			| nc::take(1)
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(other_thread.load());
	}

	SUBCASE("async_fenced 等待异步 unregister() sender 完成")
	{
		::exec::static_thread_pool unreg_pool{ 1 };
		::std::atomic<bool> done{ false };

		struct async_handle
		{
			decltype(unreg_pool.get_scheduler()) sched;
			::std::atomic<bool>* flag;
			auto unregister() noexcept
			{
				return ::stdexec::schedule(sched)
					| ::stdexec::then([f = flag]() noexcept {
						f->store(true, ::std::memory_order_release);
					});
			}
		};

		auto seq = nc::make_push_sequence<int>(
			[&](auto em) {
				(void)em.emit(7);
				em.complete();
				return async_handle{ unreg_pool.get_scheduler(), &done };
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<4, ::std::mutex>{},
			nc::recursion::trampoline_loop{},
			nc::lifecycle::async_fenced<>{})
			| ::exec::ignore_all_values();
		::stdexec::sync_wait(::std::move(seq));
		CHECK(done.load(::std::memory_order_acquire));
	}
}

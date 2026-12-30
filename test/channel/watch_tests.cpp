#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "support.h"

#include <nagisa/concurrency/sequence/exception.h>

#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/transform_each.hpp>

using namespace channel_test;

static_assert(::stdexec::sender<decltype(::std::declval<nc::watch<int, ::std::mutex>&>().as_sequence())>);
static_assert(::exec::sequence_sender<decltype(::std::declval<nc::watch<int, ::std::mutex>&>().as_sequence()), ::stdexec::env<>>);
static_assert(::exec::sequence_sender_in<decltype(::std::declval<nc::watch<int, ::std::mutex>&>().as_sequence()), ::stdexec::env<>>);

TEST_CASE("watch: initial value, set, modify, get, version, close")
{
	nc::watch<int, ::std::mutex> w{ 10 };
	REQUIRE(w.get() == 10);
	REQUIRE(w.version() == 1);
	REQUIRE_FALSE(w.is_closed());

	collect_state<int> s_init;
	collect_state<int> s_no_init;

	auto op1 = ::exec::subscribe(w.as_sequence(/*emit_initial=*/true), collect_seq_receiver<int>{ &s_init });
	auto op2 = ::exec::subscribe(w.as_sequence(/*emit_initial=*/false), collect_seq_receiver<int>{ &s_no_init });
	::stdexec::start(op1);
	::stdexec::start(op2);

	REQUIRE(s_init.items == ::std::vector<int>{ 10 });
	REQUIRE(s_no_init.items.empty());

	REQUIRE(w.set(20));
	REQUIRE(w.version() == 2);
	REQUIRE(s_init.items == ::std::vector<int>{ 10, 20 });
	REQUIRE(s_no_init.items == ::std::vector<int>{ 20 });

	// 返回 false 的条件 modify 不递增版本号，也不通知订阅者
	REQUIRE_FALSE(w.modify([](int& v) -> bool {
		if (v == 20)
			return false;
		v = 999;
		return true;
	}));
	REQUIRE(w.version() == 2);
	REQUIRE(s_init.items == ::std::vector<int>{ 10, 20 });

	// 返回 void 的 modify 总是递增版本号并通知订阅者
	REQUIRE(w.modify([](int& v) { v += 5; }));
	REQUIRE(w.get() == 25);
	REQUIRE(w.version() == 3);
	REQUIRE(s_init.items == ::std::vector<int>{ 10, 20, 25 });
	REQUIRE(s_no_init.items == ::std::vector<int>{ 20, 25 });

	REQUIRE(w.close());
	REQUIRE_FALSE(w.close());
	REQUIRE_FALSE(w.set(30));
	REQUIRE(s_init.result.load() == term_result::value);
	REQUIRE(s_no_init.result.load() == term_result::value);
	REQUIRE(s_init.completions.load() == 1);
	REQUIRE(s_no_init.completions.load() == 1);
}

TEST_CASE("watch: conflation while subscriber next_op is busy")
{
	nc::watch<int, ::std::mutex> w{ 1 };

	manual_next_state<int> slow;
	collect_state<int> fast;

	auto op_slow = ::exec::subscribe(w.as_sequence(), manual_next_seq_receiver<int>{ &slow });
	auto op_fast = ::exec::subscribe(w.as_sequence(), collect_seq_receiver<int>{ &fast });
	::stdexec::start(op_slow);
	::stdexec::start(op_fast);

	// 两个订阅者都已收到初始值 1；slow 当前暂停在 next_op(1) 中
	REQUIRE(slow.received == ::std::vector<int>{ 1 });
	REQUIRE(fast.items == ::std::vector<int>{ 1 });

	// 在 slow 忙碌期间连续突发 100 次更新
	for (int i = 2; i <= 101; ++i)
		REQUIRE(w.set(i));

	// fast 立即收到全部更新；slow 仍停留在元素 1
	REQUIRE(fast.items.size() == 101);
	REQUIRE(fast.items.back() == 101);
	REQUIRE(slow.received == ::std::vector<int>{ 1 });

	// 恢复 slow -> 必须将 2..100 合并，仅交付最新值 101！
	REQUIRE(slow.resume(false));
	REQUIRE(slow.received == ::std::vector<int>{ 1, 101 });
	REQUIRE(slow.max_concurrent_next_ops.load() == 1);

	// 在 slow 暂停于 101 期间更新到 102 并关闭 watch
	REQUIRE(w.set(102));
	REQUIRE(w.close());
	REQUIRE(fast.result.load() == term_result::value);
	REQUIRE(slow.result.load() == term_result::pending);

	// 恢复 slow -> 先看到最终值 102，下一次恢复后再触发 EOF！
	REQUIRE(slow.resume(false));
	REQUIRE(slow.received == ::std::vector<int>{ 1, 101, 102 });
	REQUIRE(slow.result.load() == term_result::pending);

	REQUIRE(slow.resume(false));
	REQUIRE(slow.result.load() == term_result::value);
	REQUIRE(slow.completions.load() == 1);
}

TEST_CASE("watch: individual subscriber stop_token and downstream take(N) break do not affect others")
{
	nc::watch<int, ::std::mutex> w{ 1 };

	::stdexec::inplace_stop_source stop1;
	collect_state<int> sub_stopped;
	collect_state<int> sub_take2;
	sub_take2.take_limit = 2;
	collect_state<int> sub_full;

	auto op1 = ::exec::subscribe(
		w.as_sequence(),
		collect_seq_receiver<int, int, ::stdexec::inplace_stop_token>{ &sub_stopped, stop1.get_token() });
	auto op2 = ::exec::subscribe(w.as_sequence(), collect_seq_receiver<int>{ &sub_take2 });
	auto op3 = ::exec::subscribe(w.as_sequence(), collect_seq_receiver<int>{ &sub_full });

	::stdexec::start(op1);
	::stdexec::start(op2);
	::stdexec::start(op3);

	REQUIRE(sub_stopped.items == ::std::vector<int>{ 1 });
	REQUIRE(sub_take2.items == ::std::vector<int>{ 1 });
	REQUIRE(sub_full.items == ::std::vector<int>{ 1 });

	// 更新至 2：sub_take2 达到 take_limit == 2 并以 set_value() 结束
	REQUIRE(w.set(2));
	REQUIRE(sub_take2.items == ::std::vector<int>{ 1, 2 });
	REQUIRE(sub_take2.result.load() == term_result::value);
	REQUIRE(sub_stopped.items == ::std::vector<int>{ 1, 2 });
	REQUIRE(sub_full.items == ::std::vector<int>{ 1, 2 });

	// 通过 stop_token 取消 sub_stopped
	stop1.request_stop();
	REQUIRE(sub_stopped.result.load() == term_result::stopped);

	// sub_full 完全不受影响，继续接收更新！
	REQUIRE(w.set(3));
	REQUIRE(w.set(4));
	REQUIRE(sub_stopped.items == ::std::vector<int>{ 1, 2 });
	REQUIRE(sub_take2.items == ::std::vector<int>{ 1, 2 });
	REQUIRE(sub_full.items == ::std::vector<int>{ 1, 2, 3, 4 });

	w.close();
	REQUIRE(sub_full.result.load() == term_result::value);
}

namespace
{
struct reentrant_watch_rcvr
{
	using receiver_concept = ::stdexec::receiver_t;

	nc::watch<int, baremetal_cs_ref>* w;
	int* seen;
	int* last;
	int limit;
	::std::atomic<term_result>* res;

	template <class ItemSender>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

		reentrant_watch_rcvr* owner;
		ItemSender item;

		template <class NextRcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			struct item_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				op_state* self;

				auto set_value(int v) && noexcept -> void
				{
					++(*self->owner->seen);
					*self->owner->last = v;
					if (v < self->owner->limit)
						(void)self->owner->w->set(v + 1);
					else
						(void)self->owner->w->close();
					::stdexec::set_value(::std::move(self->next_rcvr));
				}

				template <class E>
				auto set_error(E&&) && noexcept -> void { ::std::terminate(); }
				auto set_stopped() && noexcept -> void { ::std::terminate(); }
				[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
			};

			using item_op_t = ::stdexec::connect_result_t<ItemSender, item_rcvr>;

			reentrant_watch_rcvr* owner;
			NextRcvr next_rcvr;
			item_op_t item_op;

			op_state(reentrant_watch_rcvr* o, ItemSender&& it, NextRcvr r) noexcept
				: owner{ o }
				, next_rcvr{ ::std::move(r) }
				, item_op{ ::stdexec::connect(::std::move(it), item_rcvr{ this }) }
			{}

			op_state(op_state&&) = delete;
			auto start() & noexcept -> void { ::stdexec::start(item_op); }
		};

		template <::stdexec::receiver NextRcvr>
		auto connect(NextRcvr r) && noexcept -> op_state<NextRcvr>
		{
			return op_state<NextRcvr>{ owner, ::std::move(item), ::std::move(r) };
		}
	};

	template <class ItemSender>
	auto set_next(ItemSender&& item) noexcept
		-> next_sender<::std::remove_cvref_t<ItemSender>>
	{
		return { this, ::std::forward<ItemSender>(item) };
	}

	auto set_value() && noexcept -> void { res->store(term_result::value, ::std::memory_order_release); }
	template <class E>
	auto set_error(E&&) && noexcept -> void { res->store(term_result::error, ::std::memory_order_release); }
	auto set_stopped() && noexcept -> void { res->store(term_result::stopped, ::std::memory_order_release); }
	[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
};
} // 匿名命名空间结束

TEST_CASE("watch: custom baremetal critical section + noexcept_only + 100k sync stack-overflow test")
{
	::std::atomic<::std::size_t> enters{ 0 };
	baremetal_spin_cs raw_cs;
	raw_cs.enter_count = &enters;

	nc::watch<int, baremetal_cs_ref> w{ ::std::in_place, baremetal_cs_ref{ &raw_cs }, 0 };

	constexpr int kTotal = 100'000;
	int seen_count = 0;
	int last_val = -1;
	::std::atomic<term_result> res{ term_result::pending };

	auto op = ::exec::subscribe(
		w.as_sequence(),
		reentrant_watch_rcvr{ &w, &seen_count, &last_val, kTotal, &res });
	::stdexec::start(op);

	REQUIRE(res.load() == term_result::value);
	REQUIRE(seen_count == kTotal + 1);
	REQUIRE(last_val == kTotal);
	REQUIRE(enters.load() > 0);
}

TEST_CASE("watch: multi-subscriber concurrent updates and stop_token stress (TSAN/ASAN)")
{
	nc::watch<int, ::std::mutex> w{ 0 };
	constexpr int kSubscribers = 4;
	constexpr int kFinalValue = 5000;

	::std::atomic<int> last_seen[kSubscribers]{};
	::std::atomic<bool> monotonic_ok{ true };
	::std::vector<::std::thread> subs;
	subs.reserve(kSubscribers);

	for (int s = 0; s < kSubscribers; ++s)
	{
		last_seen[s].store(-1);
		subs.emplace_back([&, s] {
			int prev = -1;
			auto pipeline = w.as_sequence(nc::catch_exceptions)
				| ::exec::transform_each(::stdexec::then([&, s](int v) noexcept {
					if (v < prev)
						monotonic_ok.store(false, ::std::memory_order_relaxed);
					prev = v;
					last_seen[s].store(v, ::std::memory_order_release);
				}))
				| ::exec::ignore_all_values();
			auto r = ::stdexec::sync_wait(::std::move(pipeline));
			REQUIRE(r.has_value());
		});
	}

	// 额外启动一个中途取消的订阅者
	::stdexec::inplace_stop_source cancel_src;
	::std::thread cancelling_sub{ [&] {
		collect_state<int> st;
		auto op = ::exec::subscribe(
			w.as_sequence(),
			collect_seq_receiver<int, int, ::stdexec::inplace_stop_token>{ &st, cancel_src.get_token() });
		::stdexec::start(op);
		while (st.result.load(::std::memory_order_acquire) == term_result::pending)
		{
			::std::this_thread::yield();
		}
	} };

	for (int i = 1; i <= kFinalValue; ++i)
	{
		REQUIRE(w.set(i));
		if (i == 1000)
			cancel_src.request_stop();
	}
	w.close();

	for (auto& t : subs)
		t.join();
	cancelling_sub.join();

	REQUIRE(monotonic_ok.load());
	for (int s = 0; s < kSubscribers; ++s)
	{
		// 每个未被取消的订阅者在 EOF 前都必须观测到最终值！
		REQUIRE(last_seen[s].load(::std::memory_order_acquire) == kFinalValue);
	}
}

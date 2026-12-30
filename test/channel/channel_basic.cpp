#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "support.h"

#include <nagisa/concurrency/sequence/exception.h>
#include <nagisa/concurrency/sequence/dynamic_fifo.h>

#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/transform_each.hpp>

using namespace channel_test;

static_assert(::stdexec::sender<decltype(::std::declval<nc::bounded_channel<int, 4, ::std::mutex>&>().as_sequence())>);
static_assert(::exec::sequence_sender<decltype(::std::declval<nc::bounded_channel<int, 4, ::std::mutex>&>().as_sequence()), ::stdexec::env<>>);
static_assert(::exec::sequence_sender_in<decltype(::std::declval<nc::bounded_channel<int, 4, ::std::mutex>&>().as_sequence()), ::stdexec::env<>>);
static_assert(::exec::sequence_sender_in<decltype(::std::declval<nc::bounded_channel<void, 4, ::std::mutex>&>().as_sequence()), ::stdexec::env<>>);
static_assert(::stdexec::sender_in<decltype(::std::declval<nc::bounded_channel<int, 4, ::std::mutex>&>().push(1)), ::stdexec::env<>>);
static_assert(::stdexec::sender_in<decltype(::std::declval<nc::bounded_channel<int, 4, ::std::mutex>&>().pop()), ::stdexec::env<>>);
static_assert(::stdexec::sender_in<decltype(::std::declval<nc::bounded_channel<void, 4, ::std::mutex>&>().push()), ::stdexec::env<>>);
static_assert(::stdexec::sender_in<decltype(::std::declval<nc::bounded_channel<void, 4, ::std::mutex>&>().pop()), ::stdexec::env<>>);

TEST_CASE("bounded_channel: try_push pre-buffered + direct handoff + close EOF drain")
{
	nc::bounded_channel<int, 4, ::std::mutex> ch;

	REQUIRE(ch.try_push(10) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(20) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(30) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(40) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(50) == nc::emit_status::dropped);

	collect_state<int> st;
	auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &st });
	::stdexec::start(op);

	REQUIRE(st.items == ::std::vector<int>{ 10, 20, 30, 40 });
	REQUIRE(st.result.load() == term_result::pending);

	// 订阅且空闲时直接交接
	REQUIRE(ch.try_push(50) == nc::emit_status::accepted);
	REQUIRE(ch.try_push_from_isr(60) == nc::emit_status::accepted);
	REQUIRE(st.items == ::std::vector<int>{ 10, 20, 30, 40, 50, 60 });

	REQUIRE(ch.close());
	REQUIRE_FALSE(ch.close()); // 重复关闭幂等
	REQUIRE(ch.try_push(70) == nc::emit_status::closed);
	REQUIRE(st.result.load() == term_result::value);
	REQUIRE(st.completions.load() == 1);
}

TEST_CASE("bounded_channel: drop_oldest and latest_channel and drop_channel")
{
	SUBCASE("bounded_channel drop_oldest")
	{
		nc::bounded_channel<int, 2, ::std::mutex, nc::overflow::drop_oldest> ch;
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(3) == nc::emit_status::overwritten);
		REQUIRE(ch.try_push(4) == nc::emit_status::overwritten);
		ch.close();

		collect_state<int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &st });
		::stdexec::start(op);

		REQUIRE(st.items == ::std::vector<int>{ 3, 4 });
		REQUIRE(st.result.load() == term_result::value);
	}

	SUBCASE("latest_channel conflates while consumer next_op is busy")
	{
		nc::latest_channel<int, ::std::mutex> ch;
		manual_next_state<int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), manual_next_seq_receiver<int>{ &st });
		::stdexec::start(op);

		// 首条元素直接交接 -> 暂停在 next_op 内
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(st.received == ::std::vector<int>{ 1 });

		// 忙碌期间后续推入全部合并为最新值
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(3) == nc::emit_status::overwritten);
		REQUIRE(ch.try_push(4) == nc::emit_status::overwritten);
		ch.close();

		REQUIRE(st.resume(false)); // 完成元素 1 -> 启动合并后的元素 4
		REQUIRE(st.received == ::std::vector<int>{ 1, 4 });
		REQUIRE(st.result.load() == term_result::pending);

		REQUIRE(st.resume(false)); // 完成元素 4 -> 触发 EOF
		REQUIRE(st.result.load() == term_result::value);
		REQUIRE(st.max_concurrent_next_ops.load() == 1);
	}

	SUBCASE("drop_channel drops when busy, hands off when idle")
	{
		nc::drop_channel<int, ::std::mutex> ch;
		REQUIRE(ch.try_push(0) == nc::emit_status::dropped); // 尚无消费者

		manual_next_state<int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), manual_next_seq_receiver<int>{ &st });
		::stdexec::start(op);

		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::dropped); // 消费者忙碌时丢弃
		REQUIRE(st.resume(false));
		REQUIRE(ch.try_push(3) == nc::emit_status::accepted); // 消费者恢复空闲
		ch.close();
		REQUIRE(st.resume(false));
		REQUIRE(st.received == ::std::vector<int>{ 1, 3 });
		REQUIRE(st.result.load() == term_result::value);
	}

	SUBCASE("dynamic_channel")
	{
		nc::basic_channel<int, nc::backpressure::dynamic_fifo<>, ::std::mutex> ch{ ::std::size_t{ 3 } };
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(3) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(4) == nc::emit_status::dropped);
		ch.close();

		collect_state<int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &st });
		::stdexec::start(op);
		REQUIRE(st.items == ::std::vector<int>{ 1, 2, 3 });
		REQUIRE(st.result.load() == term_result::value);
	}
}

TEST_CASE("basic_channel: close_with_error drain_then_error vs fail_fast")
{
	SUBCASE("drain_then_error delivers buffered items first")
	{
		nc::bounded_channel<int, 4, ::std::mutex, nc::overflow::drop_newest, int> ch;
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);
		REQUIRE(ch.close_with_error(404));

		collect_state<int, int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int, int>{ &st });
		::stdexec::start(op);

		REQUIRE(st.items == ::std::vector<int>{ 1, 2 });
		REQUIRE(st.result.load() == term_result::error);
		REQUIRE(st.error.has_value());
		REQUIRE(*st.error == 404);
	}

	SUBCASE("fail_fast discards buffered items and emits error immediately")
	{
		nc::bounded_channel<int, 4, ::std::mutex, nc::overflow::drop_newest, int> ch;
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);
		REQUIRE(ch.close_with_error(500, nc::stream_error::fail_fast{}));

		collect_state<int, int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int, int>{ &st });
		::stdexec::start(op);

		REQUIRE(st.items.empty());
		REQUIRE(st.result.load() == term_result::error);
		REQUIRE(st.error.has_value());
		REQUIRE(*st.error == 500);
	}

	SUBCASE("close_with_error while consumer next_op is busy")
	{
		nc::bounded_channel<int, 4, ::std::mutex, nc::overflow::drop_newest, int> ch;
		manual_next_state<int> st;
		auto op = ::exec::subscribe(ch.as_sequence(), manual_next_seq_receiver<int>{ &st });
		::stdexec::start(op);

		REQUIRE(ch.try_push(10) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(20) == nc::emit_status::accepted);
		REQUIRE(ch.close_with_error(77)); // 默认先排空缓冲再报错误（drain_then_error）

		REQUIRE(st.resume(false)); // 元素 10 完成 -> 启动元素 20
		REQUIRE(st.received == ::std::vector<int>{ 10, 20 });
		REQUIRE(st.result.load() == term_result::pending);

		REQUIRE(st.resume(false)); // 元素 20 完成 -> 发送错误完成信号
		REQUIRE(st.result.load() == term_result::error);
	}
}

TEST_CASE("basic_channel: move-only and void items")
{
	SUBCASE("move-only std::unique_ptr<int>")
	{
		nc::bounded_channel<::std::unique_ptr<int>, 4, ::std::mutex> ch;
		REQUIRE(ch.try_push(::std::make_unique<int>(7)) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(::std::make_unique<int>(8)) == nc::emit_status::accepted);
		ch.close();

		collect_state<::std::unique_ptr<int>> st;
		auto op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<::std::unique_ptr<int>>{ &st });
		::stdexec::start(op);

		REQUIRE(st.items.size() == 2);
		REQUIRE(*st.items[0] == 7);
		REQUIRE(*st.items[1] == 8);
		REQUIRE(st.result.load() == term_result::value);
	}

	SUBCASE("void item channel")
	{
		nc::bounded_channel<void, 4, ::std::mutex> ch;
		REQUIRE(ch.try_push() == nc::emit_status::accepted);
		REQUIRE(ch.try_push() == nc::emit_status::accepted);
		REQUIRE(ch.try_push() == nc::emit_status::accepted);
		ch.close();

		void_collect_state st;
		auto op = ::exec::subscribe(ch.as_sequence(), void_collect_seq_receiver<>{ &st });
		::stdexec::start(op);

		REQUIRE(st.count.load() == 3);
		REQUIRE(st.result.load() == term_result::value);
	}
}

TEST_CASE("basic_channel: close_on_unsubscribe false vs true and stop_token")
{
	SUBCASE("close_on_unsubscribe == false preserves remaining items for next consumer")
	{
		nc::bounded_channel<int, 8, ::std::mutex> ch;
		for (int i = 1; i <= 5; ++i)
			REQUIRE(ch.try_push(i) == nc::emit_status::accepted);

		{
			collect_state<int> st1;
			st1.take_limit = 2;
			auto op1 = ::exec::subscribe(ch.as_sequence(/*close_on_unsubscribe=*/false), collect_seq_receiver<int>{ &st1 });
			::stdexec::start(op1);
			REQUIRE(st1.items == ::std::vector<int>{ 1, 2 });
			// 不可取消 token 下游主动中断时，按 exec::sequence_senders 协议应以 set_value() 结束
			REQUIRE(st1.result.load() == term_result::value);
		}

		REQUIRE_FALSE(ch.is_closed());
		ch.close();

		collect_state<int> st2;
		auto op2 = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &st2 });
		::stdexec::start(op2);
		REQUIRE(st2.items == ::std::vector<int>{ 3, 4, 5 });
		REQUIRE(st2.result.load() == term_result::value);
	}

	SUBCASE("close_on_unsubscribe == true closes channel on downstream break")
	{
		nc::bounded_channel<int, 8, ::std::mutex> ch;
		for (int i = 1; i <= 5; ++i)
			REQUIRE(ch.try_push(i) == nc::emit_status::accepted);

		collect_state<int> st;
		st.take_limit = 2;
		auto op = ::exec::subscribe(ch.as_sequence(/*close_on_unsubscribe=*/true), collect_seq_receiver<int>{ &st });
		::stdexec::start(op);

		REQUIRE(st.items == ::std::vector<int>{ 1, 2 });
		REQUIRE(st.result.load() == term_result::value);
		REQUIRE(ch.is_closed());
		REQUIRE(ch.try_push(99) == nc::emit_status::closed);
	}

	SUBCASE("stop_token cancels idle and busy as_sequence consumer")
	{
		nc::bounded_channel<int, 4, ::std::mutex> ch;
		::stdexec::inplace_stop_source src;
		manual_next_state<int> st;

		auto op = ::exec::subscribe(
			ch.as_sequence(),
			manual_next_seq_receiver<int, ::stdexec::inplace_stop_token>{ &st, src.get_token() });
		::stdexec::start(op);

		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
		REQUIRE(ch.try_push(2) == nc::emit_status::accepted);

		// 在 next_op(1) 仍活跃期间请求取消：必须等 next_op 完成后才能终止！
		src.request_stop();
		REQUIRE(st.result.load() == term_result::pending);

		REQUIRE(st.resume(false)); // 结束 next_op(1) -> 直接触发 set_stopped，不再启动元素 2
		REQUIRE(st.received == ::std::vector<int>{ 1 });
		REQUIRE(st.result.load() == term_result::stopped);
		REQUIRE(st.completions.load() == 1);
	}
}

TEST_CASE("basic_channel: custom baremetal critical section + noexcept_only + exec::ignore_all_values")
{
	::std::atomic<::std::size_t> lock_enters{ 0 };
	baremetal_spin_cs raw_cs;
	raw_cs.enter_count = &lock_enters;

	nc::bounded_channel<int, 4, baremetal_cs_ref> ch{ baremetal_cs_ref{ &raw_cs } };
	REQUIRE(ch.try_push(10) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(20) == nc::emit_status::accepted);
	ch.close();

	// 标准 exec::transform_each | exec::ignore_all_values 管道组合（显式传入 catch_exceptions）
	int sum = 0;
	auto pipeline = ch.as_sequence(nc::catch_exceptions)
		| ::exec::transform_each(::stdexec::then([&](int v) noexcept { sum += v; }))
		| ::exec::ignore_all_values();

	auto res = ::stdexec::sync_wait(::std::move(pipeline));
	REQUIRE(res.has_value());
	REQUIRE(sum == 30);
	REQUIRE(lock_enters.load() > 0);

	// 默认无异常策略（no_exception_policy）配合 noexcept 接收器
	nc::bounded_channel<int, 4, baremetal_cs_ref> ch2{ baremetal_cs_ref{ &raw_cs } };
	REQUIRE(ch2.try_push(5) == nc::emit_status::accepted);
	REQUIRE(ch2.try_push(7) == nc::emit_status::accepted);
	ch2.close();
	collect_state<int> st2;
	auto op2 = ::exec::subscribe(ch2.as_sequence(), collect_seq_receiver<int>{ &st2 });
	::stdexec::start(op2);
	REQUIRE(st2.items == ::std::vector<int>{ 5, 7 });
	REQUIRE(st2.result.load() == term_result::value);
}

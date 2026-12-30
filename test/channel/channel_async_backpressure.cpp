#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "support.h"

using namespace channel_test;

TEST_CASE("basic_channel: async push() backpressure woken by pop() and try_pop()")
{
	nc::bounded_channel<int, 2, ::std::mutex> ch;
	REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(2) == nc::emit_status::accepted);

	single_capture_state<nc::emit_status> p3_st, p4_st;
	auto p3_op = ::stdexec::connect(ch.push(3), single_capture_receiver<nc::emit_status>{ &p3_st });
	auto p4_op = ::stdexec::connect(ch.push(4), single_capture_receiver<nc::emit_status>{ &p4_st });

	::stdexec::start(p3_op);
	::stdexec::start(p4_op);
	REQUIRE(p3_st.result.load() == term_result::pending);
	REQUIRE(p4_st.result.load() == term_result::pending);

	// try_pop() 弹出 1 并从 p3 吸收 3 入队 -> 唤醒 p3！
	auto v1 = ch.try_pop();
	REQUIRE(v1.has_value());
	REQUIRE(*v1 == 1);
	REQUIRE(p3_st.result.load() == term_result::value);
	REQUIRE(*p3_st.value == nc::emit_status::accepted);
	REQUIRE(p4_st.result.load() == term_result::pending);

	// 异步 pop() 弹出 2 并从 p4 吸收 4 入队 -> 唤醒 p4！
	auto v2_res = ::stdexec::sync_wait(ch.pop());
	REQUIRE(v2_res.has_value());
	auto& v2 = ::std::get<0>(*v2_res);
	REQUIRE(v2.has_value());
	REQUIRE(*v2 == 2);
	REQUIRE(p4_st.result.load() == term_result::value);
	REQUIRE(*p4_st.value == nc::emit_status::accepted);

	// 按严格 FIFO 顺序排空剩余的 3、4
	REQUIRE(*ch.try_pop() == 3);
	REQUIRE(*ch.try_pop() == 4);
	REQUIRE_FALSE(ch.try_pop().has_value());
}

TEST_CASE("basic_channel: async push() woken by as_sequence() drain")
{
	nc::bounded_channel<int, 2, ::std::mutex> ch;
	REQUIRE(ch.try_push(1) == nc::emit_status::accepted);
	REQUIRE(ch.try_push(2) == nc::emit_status::accepted);

	single_capture_state<nc::emit_status> p3_st, p4_st;
	auto p3_op = ::stdexec::connect(ch.push(3), single_capture_receiver<nc::emit_status>{ &p3_st });
	auto p4_op = ::stdexec::connect(ch.push(4), single_capture_receiver<nc::emit_status>{ &p4_st });
	::stdexec::start(p3_op);
	::stdexec::start(p4_op);
	REQUIRE(p3_st.result.load() == term_result::pending);
	REQUIRE(p4_st.result.load() == term_result::pending);

	collect_state<int> seq_st;
	auto seq_op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &seq_st });
	::stdexec::start(seq_op);

	REQUIRE(seq_st.items == ::std::vector<int>{ 1, 2, 3, 4 });
	REQUIRE(p3_st.result.load() == term_result::value);
	REQUIRE(*p3_st.value == nc::emit_status::accepted);
	REQUIRE(p4_st.result.load() == term_result::value);
	REQUIRE(*p4_st.value == nc::emit_status::accepted);

	ch.close();
	REQUIRE(seq_st.result.load() == term_result::value);
}

TEST_CASE("drop_channel: 0-capacity rendezvous with async push() and pop()/as_sequence()")
{
	SUBCASE("push() -> pop() rendezvous")
	{
		nc::drop_channel<int, ::std::mutex> ch;
		single_capture_state<nc::emit_status> p_st;
		auto p_op = ::stdexec::connect(ch.push(42), single_capture_receiver<nc::emit_status>{ &p_st });
		::stdexec::start(p_op);
		REQUIRE(p_st.result.load() == term_result::pending);

		auto pop_res = ::stdexec::sync_wait(ch.pop());
		REQUIRE(pop_res.has_value());
		REQUIRE(::std::get<0>(*pop_res) == 42);
		REQUIRE(p_st.result.load() == term_result::value);
		REQUIRE(*p_st.value == nc::emit_status::accepted);
	}

	SUBCASE("push() -> as_sequence() rendezvous")
	{
		nc::drop_channel<int, ::std::mutex> ch;
		single_capture_state<nc::emit_status> p1_st, p2_st;
		auto p1_op = ::stdexec::connect(ch.push(11), single_capture_receiver<nc::emit_status>{ &p1_st });
		auto p2_op = ::stdexec::connect(ch.push(22), single_capture_receiver<nc::emit_status>{ &p2_st });
		::stdexec::start(p1_op);
		::stdexec::start(p2_op);

		collect_state<int> seq_st;
		auto seq_op = ::exec::subscribe(ch.as_sequence(), collect_seq_receiver<int>{ &seq_st });
		::stdexec::start(seq_op);

		REQUIRE(seq_st.items == ::std::vector<int>{ 11, 22 });
		REQUIRE(p1_st.result.load() == term_result::value);
		REQUIRE(p2_st.result.load() == term_result::value);
		ch.close();
		REQUIRE(seq_st.result.load() == term_result::value);
	}
}

TEST_CASE("basic_channel: async push() and pop() cancellation via stop_token")
{
	SUBCASE("push() cancelled while waiting and pre-stopped")
	{
		nc::bounded_channel<int, 1, ::std::mutex> ch;
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);

		// 启动前已取消
		{
			::stdexec::inplace_stop_source src;
			src.request_stop();
			single_capture_state<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token> st;
			auto op = ::stdexec::connect(
				ch.push(2),
				single_capture_receiver<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token>{ &st, src.get_token() });
			::stdexec::start(op);
			REQUIRE(st.result.load() == term_result::stopped);
		}

		// 在等待队列中挂起期间被取消
		{
			::stdexec::inplace_stop_source src;
			single_capture_state<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token> st;
			auto op = ::stdexec::connect(
				ch.push(3),
				single_capture_receiver<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token>{ &st, src.get_token() });
			::stdexec::start(op);
			REQUIRE(st.result.load() == term_result::pending);

			src.request_stop();
			REQUIRE(st.result.load() == term_result::stopped);
			REQUIRE(st.completions.load() == 1);
		}

		// 弹出 1 后不应再看到已取消的元素 3
		REQUIRE(*ch.try_pop() == 1);
		REQUIRE_FALSE(ch.try_pop().has_value());
	}

	SUBCASE("pop() cancelled while waiting, EOF on close, error on close_with_error")
	{
		nc::bounded_channel<int, 2, ::std::mutex, nc::overflow::drop_newest, int> ch;

		// 取消等待中的 pop()
		{
			::stdexec::inplace_stop_source src;
			single_capture_state<::std::optional<int>, int, ::stdexec::inplace_stop_token> st;
			auto op = ::stdexec::connect(
				ch.pop(),
				single_capture_receiver<::std::optional<int>, int, ::stdexec::inplace_stop_token>{ &st, src.get_token() });
			::stdexec::start(op);
			REQUIRE(st.result.load() == term_result::pending);

			src.request_stop();
			REQUIRE(st.result.load() == term_result::stopped);
			REQUIRE(st.completions.load() == 1);
		}

		// 由 try_push 直接唤醒等待中的 pop()
		{
			single_capture_state<::std::optional<int>, int> st;
			auto op = ::stdexec::connect(ch.pop(), single_capture_receiver<::std::optional<int>, int>{ &st });
			::stdexec::start(op);
			REQUIRE(st.result.load() == term_result::pending);

			REQUIRE(ch.try_push(99) == nc::emit_status::accepted);
			REQUIRE(st.result.load() == term_result::value);
			REQUIRE(st.value->has_value());
			REQUIRE(**st.value == 99);
		}

		// 由 close_with_error 唤醒等待中的 pop()
		{
			single_capture_state<::std::optional<int>, int> st;
			auto op = ::stdexec::connect(ch.pop(), single_capture_receiver<::std::optional<int>, int>{ &st });
			::stdexec::start(op);
			REQUIRE(st.result.load() == term_result::pending);

			REQUIRE(ch.close_with_error(123));
			REQUIRE(st.result.load() == term_result::error);
			REQUIRE(*st.error == 123);
		}
	}

	SUBCASE("waiting push() receives emit_status::closed when channel closes")
	{
		nc::bounded_channel<int, 1, ::std::mutex> ch;
		REQUIRE(ch.try_push(1) == nc::emit_status::accepted);

		single_capture_state<nc::emit_status> st;
		auto op = ::stdexec::connect(ch.push(2), single_capture_receiver<nc::emit_status>{ &st });
		::stdexec::start(op);
		REQUIRE(st.result.load() == term_result::pending);

		ch.close();
		REQUIRE(st.result.load() == term_result::value);
		REQUIRE(*st.value == nc::emit_status::closed);
	}
}

TEST_CASE("basic_channel: move-only and void through async push() and pop()")
{
	SUBCASE("move-only std::unique_ptr<int>")
	{
		nc::bounded_channel<::std::unique_ptr<int>, 1, ::std::mutex> ch;
		REQUIRE(ch.try_push(::std::make_unique<int>(100)) == nc::emit_status::accepted);

		single_capture_state<nc::emit_status> p_st;
		auto p_op = ::stdexec::connect(ch.push(::std::make_unique<int>(200)), single_capture_receiver<nc::emit_status>{ &p_st });
		::stdexec::start(p_op);
		REQUIRE(p_st.result.load() == term_result::pending);

		auto r1 = ::stdexec::sync_wait(ch.pop());
		REQUIRE(**::std::get<0>(*r1) == 100);
		REQUIRE(p_st.result.load() == term_result::value);
		REQUIRE(*p_st.value == nc::emit_status::accepted);

		auto r2 = ::stdexec::sync_wait(ch.pop());
		REQUIRE(**::std::get<0>(*r2) == 200);

		ch.close();
		auto r3 = ::stdexec::sync_wait(ch.pop());
		REQUIRE_FALSE(::std::get<0>(*r3).has_value());
	}

	SUBCASE("void channel push() and pop()")
	{
		nc::bounded_channel<void, 1, ::std::mutex> ch;
		REQUIRE(ch.try_push() == nc::emit_status::accepted);

		single_capture_state<nc::emit_status> p_st;
		auto p_op = ::stdexec::connect(ch.push(), single_capture_receiver<nc::emit_status>{ &p_st });
		::stdexec::start(p_op);
		REQUIRE(p_st.result.load() == term_result::pending);

		auto r1 = ::stdexec::sync_wait(ch.pop());
		REQUIRE(::std::get<0>(*r1) == true);
		REQUIRE(p_st.result.load() == term_result::value);

		auto r2 = ::stdexec::sync_wait(ch.pop());
		REQUIRE(::std::get<0>(*r2) == true);

		ch.close();
		auto r3 = ::stdexec::sync_wait(ch.pop());
		REQUIRE(::std::get<0>(*r3) == false);
	}
}

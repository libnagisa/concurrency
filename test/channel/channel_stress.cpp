#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "support.h"

#include <nagisa/concurrency/sequence/exception.h>

#include <exec/sequence/ignore_all_values.hpp>
#include <exec/sequence/transform_each.hpp>

using namespace channel_test;

namespace
{
struct counter_seq_receiver
{
	using receiver_concept = ::stdexec::receiver_t;

	nc::bounded_channel<int, 4, ::std::mutex>* ch;
	int* count;
	::std::int64_t* sum;
	int* next_to_push;
	int limit;
	::std::atomic<term_result>* res;

	template <class ItemSender>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

		counter_seq_receiver* owner;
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
					++(*self->owner->count);
					(*self->owner->sum) += v;
					if (*self->owner->next_to_push <= self->owner->limit)
					{
						(void)self->owner->ch->try_push((*self->owner->next_to_push)++);
					}
					else if (*self->owner->next_to_push == self->owner->limit + 1)
					{
						++(*self->owner->next_to_push);
						self->owner->ch->close();
					}
					::stdexec::set_value(::std::move(self->next_rcvr));
				}

				template <class E>
				auto set_error(E&&) && noexcept -> void { ::std::terminate(); }
				auto set_stopped() && noexcept -> void { ::std::terminate(); }
				[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
			};

			using item_op_t = ::stdexec::connect_result_t<ItemSender, item_rcvr>;

			counter_seq_receiver* owner;
			NextRcvr next_rcvr;
			item_op_t item_op;

			op_state(counter_seq_receiver* o, ItemSender&& it, NextRcvr r) noexcept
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

TEST_CASE("basic_channel: sync next_op 100k-item stack-overflow test (O(1) stack)")
{
	constexpr int kTotal = 100'000;
	nc::bounded_channel<int, 4, ::std::mutex> ch;

	int count = 0;
	::std::int64_t sum = 0;
	int next_to_push = 1;
	::std::atomic<term_result> res{ term_result::pending };

	auto op = ::exec::subscribe(
		ch.as_sequence(),
		counter_seq_receiver{ &ch, &count, &sum, &next_to_push, kTotal, &res });
	::stdexec::start(op);

	REQUIRE(ch.try_push(next_to_push++) == nc::emit_status::accepted);

	REQUIRE(res.load() == term_result::value);
	REQUIRE(count == kTotal);
	REQUIRE(sum == static_cast<::std::int64_t>(kTotal) * (kTotal + 1) / 2);
}

TEST_CASE("basic_channel: multi-producer concurrent stress test with as_sequence()")
{
	constexpr int kProducers = 4;
	constexpr int kPerProducer = 2000;
	nc::bounded_channel<int, 16, ::std::mutex> ch;

	::std::atomic<int> received_count{ 0 };
	::std::atomic<::std::int64_t> received_sum{ 0 };

	::std::thread consumer{ [&] {
		auto pipeline = ch.as_sequence(nc::catch_exceptions)
			| ::exec::transform_each(::stdexec::then([&](int v) noexcept {
				received_count.fetch_add(1, ::std::memory_order_relaxed);
				received_sum.fetch_add(v, ::std::memory_order_relaxed);
			}))
			| ::exec::ignore_all_values();
		auto res = ::stdexec::sync_wait(::std::move(pipeline));
		REQUIRE(res.has_value());
	} };

	::std::vector<::std::thread> producers;
	producers.reserve(kProducers);
	for (int p = 0; p < kProducers; ++p)
	{
		producers.emplace_back([&] {
			for (int i = 1; i <= kPerProducer; ++i)
			{
				auto r = ::stdexec::sync_wait(ch.push(i));
				REQUIRE(r.has_value());
				REQUIRE(::std::get<0>(*r) == nc::emit_status::accepted);
			}
		});
	}

	for (auto& t : producers)
		t.join();
	ch.close();
	consumer.join();

	REQUIRE(received_count.load() == kProducers * kPerProducer);
	auto const expected_sum = static_cast<::std::int64_t>(kProducers) * kPerProducer * (kPerProducer + 1) / 2;
	REQUIRE(received_sum.load() == expected_sum);
}

TEST_CASE("basic_channel: multi-producer multi-consumer async push/pop + concurrent cancel stress")
{
	constexpr int kProducers = 3;
	constexpr int kConsumers = 3;
	constexpr int kPerProducer = 1000;

	nc::bounded_channel<int, 8, ::std::mutex> ch;
	::std::atomic<int> consumed{ 0 };
	::std::atomic<::std::int64_t> sum{ 0 };

	::std::vector<::std::thread> consumers;
	for (int c = 0; c < kConsumers; ++c)
	{
		consumers.emplace_back([&] {
			while (true)
			{
				auto r = ::stdexec::sync_wait(ch.pop());
				REQUIRE(r.has_value());
				auto& opt = ::std::get<0>(*r);
				if (!opt.has_value())
					break;
				consumed.fetch_add(1, ::std::memory_order_relaxed);
				sum.fetch_add(*opt, ::std::memory_order_relaxed);
			}
		});
	}

	::std::vector<::std::thread> producers;
	for (int p = 0; p < kProducers; ++p)
	{
		producers.emplace_back([&] {
			for (int i = 1; i <= kPerProducer; ++i)
			{
				auto r = ::stdexec::sync_wait(ch.push(i));
				REQUIRE(r.has_value());
				REQUIRE(::std::get<0>(*r) == nc::emit_status::accepted);
			}
		});
	}

	for (auto& t : producers)
		t.join();
	ch.close();
	for (auto& t : consumers)
		t.join();

	REQUIRE(consumed.load() == kProducers * kPerProducer);
	REQUIRE(sum.load() == static_cast<::std::int64_t>(kProducers) * kPerProducer * (kPerProducer + 1) / 2);

	// 并发取消与 close/pop 竞态压力测试
	for (int iter = 0; iter < 200; ++iter)
	{
		nc::bounded_channel<int, 1, ::std::mutex> race_ch;
		REQUIRE(race_ch.try_push(0) == nc::emit_status::accepted);

		::stdexec::inplace_stop_source src;
		single_capture_state<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token> p_st;
		auto p_op = ::stdexec::connect(
			race_ch.push(iter),
			single_capture_receiver<nc::emit_status, ::std::exception_ptr, ::stdexec::inplace_stop_token>{ &p_st, src.get_token() });
		::stdexec::start(p_op);

		::std::thread canceller{ [&] { src.request_stop(); } };
		::std::thread drainer{ [&] {
			(void)race_ch.try_pop();
			race_ch.close();
		} };

		canceller.join();
		drainer.join();

		auto const res = p_st.result.load(::std::memory_order_acquire);
		REQUIRE((res == term_result::value || res == term_result::stopped));
		REQUIRE(p_st.completions.load(::std::memory_order_acquire) == 1);
	}
}

#include <array>
#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <utility>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>
#include <exec/sequence/empty_sequence.hpp>
#include <exec/sequence/transform_each.hpp>
#include <exec/sequence/ignore_all_values.hpp>

#include <nagisa/concurrency/sequence/take.h>
#include <nagisa/concurrency/sequence/filter.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 零堆分配、noexcept、支持 -fno-exceptions 的序列 sender
	struct array_sequence
	{
		using sender_concept = ::exec::sequence_sender_tag;
		using item_t = decltype(::stdexec::just(int{}));
		using item_types = ::exec::item_types<item_t>;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

		::std::array<int, 6> data{ 1, 2, 3, 4, 5, 6 };

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_tag;

			struct next_rcvr
			{
				using receiver_concept = ::stdexec::receiver_tag;
				op_state* op;

				void set_value() noexcept { op->emit_next(); }
				void set_stopped() noexcept
				{
					op->destroy_active();
					::nagisa::concurrency::details::_sequence::set_value_unless_stopped(::std::move(op->rcvr));
				}
				auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr> { return ::stdexec::get_env(op->rcvr); }
			};

			using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_t>;
			using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_rcvr>;

			Rcvr rcvr;
			::std::array<int, 6> data;
			::std::size_t idx{ 0 };
			bool active{ false };
			alignas(next_op_t) unsigned char active_buf[sizeof(next_op_t)]{};

			~op_state() noexcept { destroy_active(); }

			void destroy_active() noexcept
			{
				if (active)
				{
					active = false;
					::std::destroy_at(::std::launder(reinterpret_cast<next_op_t*>(active_buf)));
				}
			}

			void emit_next() noexcept
			{
				destroy_active();
				if (idx >= data.size())
				{
					::stdexec::set_value(::std::move(rcvr));
					return;
				}
				int v = data[idx++];
				auto* p = ::std::launder(::new (static_cast<void*>(active_buf)) next_op_t(
					::stdexec::connect(
						::exec::set_next(rcvr, ::stdexec::just(v)),
						next_rcvr{ this })));
				active = true;
				::stdexec::start(*p);
			}

			void start() & noexcept { emit_next(); }
		};

		template <::stdexec::receiver Rcvr>
		auto subscribe(Rcvr rcvr) const noexcept -> op_state<Rcvr>
		{
			return { ::std::move(rcvr), data, 0, false, {} };
		}
	};

	struct done_receiver
	{
		using receiver_concept = ::stdexec::receiver_tag;
		bool* done;

		void set_value() noexcept { *done = true; }
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};
}

int main()
{
#if defined(__cpp_exceptions)
#	error "no_exceptions.cpp must be compiled with -fno-exceptions"
#endif

	// 验证 -fno-exceptions 下的零开销完成签名：仅含 set_value_t()
	int sum = 0;
	auto pipeline = array_sequence{}
		| nc::filter([](int x) noexcept { return (x % 2) == 0; })
		| nc::take(2)
		| ::exec::transform_each(::stdexec::then([&](int x) noexcept { sum += x; }))
		| ::exec::ignore_all_values();

	using sigs_t = ::stdexec::completion_signatures_of_t<decltype(pipeline), ::stdexec::env<>>;
	static_assert(::std::same_as<sigs_t, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

	bool done = false;
	auto op = ::stdexec::connect(::std::move(pipeline), done_receiver{ &done });
	::stdexec::start(op);
	assert(done);
	assert(sum == 6); // 2 + 4

	// 验证 -fno-exceptions 下的 take(0)
	int zero_sum = 0;
	bool zero_done = false;
	auto zero_pipe = array_sequence{}
		| nc::take(0)
		| ::exec::transform_each(::stdexec::then([&](int x) noexcept { zero_sum += x; }))
		| ::exec::ignore_all_values();
	auto zero_op = ::stdexec::connect(::std::move(zero_pipe), done_receiver{ &zero_done });
	::stdexec::start(zero_op);
	assert(zero_done);
	assert(zero_sum == 0);

	// 验证 -fno-exceptions 下的 empty_sequence
	bool empty_done = false;
	auto empty_pipe = ::exec::empty_sequence()
		| nc::filter([](auto&&...) noexcept { return true; })
		| nc::take(3)
		| ::exec::transform_each(::stdexec::then([](auto&&...) noexcept {}))
		| ::exec::ignore_all_values();
	auto empty_op = ::stdexec::connect(::std::move(empty_pipe), done_receiver{ &empty_done });
	::stdexec::start(empty_op);
	assert(empty_done);

	return 0;
}

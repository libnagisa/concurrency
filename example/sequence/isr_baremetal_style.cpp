#include <cassert>

#include <nagisa/concurrency/sequence.h>

namespace nc = ::nagisa::concurrency;

struct irq_lock
{
	constexpr auto lock() noexcept -> void {}
	constexpr auto unlock() noexcept -> void {}
};

struct bare_seq_rcvr
{
	using receiver_concept = ::stdexec::receiver_t;

	int* sum;
	bool* done;

	template <class Item>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;
		Item item;
		int* sum;

		template <class Env>
		[[nodiscard]] consteval static auto get_completion_signatures(Env const&) noexcept
			-> completion_signatures
		{
			return {};
		}

		template <::stdexec::receiver Rcvr>
		struct op
		{
			using operation_state_concept = ::stdexec::operation_state_t;
			Item item;
			int* sum;
			Rcvr rcvr;

			struct item_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				int* sum;
				auto set_value(int v) && noexcept -> void { *sum += v; }
			};

			auto start() & noexcept -> void
			{
				auto iop = ::stdexec::connect(::std::move(item), item_rcvr{ sum });
				::stdexec::start(iop);
				::stdexec::set_value(::std::move(rcvr));
			}
		};

		template <::stdexec::receiver Rcvr>
		auto connect(Rcvr&& r) && -> op<::std::remove_cvref_t<Rcvr>>
		{
			return { ::std::move(item), sum, ::std::forward<Rcvr>(r) };
		}
	};

	[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

	template <::stdexec::sender Item>
	auto set_next(Item&& item) -> next_sender<::std::remove_cvref_t<Item>>
	{
		return { ::std::forward<Item>(item), sum };
	}

	auto set_value() && noexcept -> void { *done = true; }
};

int main()
{
	int sum = 0;
	bool done = false;
	auto seq = nc::make_push_sequence<int>(
		[](auto em) noexcept {
			for (int i = 1; i <= 5; ++i)
				(void)em.emit(i);
			em.complete();
		},
		nc::slot::single_slot{},
		nc::backpressure::bounded_fifo<8, irq_lock>{});
	auto op = ::exec::subscribe(::std::move(seq), bare_seq_rcvr{ &sum, &done });
	::stdexec::start(op);
	assert(done && sum == 15);
	return 0;
}

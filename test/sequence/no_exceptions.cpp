#include <cassert>
#include <type_traits>

#include <nagisa/concurrency/sequence.h>

namespace nc = ::nagisa::concurrency;

struct bare_rcvr
{
	using receiver_concept = ::stdexec::receiver_t;
	int* sum;
	bool* done;

	template <class Item>
	struct next_snd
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

		template <class Rcvr>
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

		template <class Rcvr>
		auto connect(Rcvr&& r) && -> op<::std::remove_cvref_t<Rcvr>>
		{
			return { ::std::move(item), sum, ::std::forward<Rcvr>(r) };
		}
	};

	[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	template <class Item>
	auto set_next(Item&& item) -> next_snd<::std::remove_cvref_t<Item>>
	{
		return { ::std::forward<Item>(item), sum };
	}
	auto set_value() && noexcept -> void { *done = true; }
};

int main()
{
	// 1. 3a 直通在 -fno-exceptions 下工作正常且 emit 返回 void。
	{
		int sum = 0;
		bool done = false;
		auto seq = nc::from_inline_callback<int>([](auto em) noexcept {
			static_assert(::std::is_void_v<decltype(em.emit(4))>);
			em.emit(4);
			em.emit(6);
			em.complete();
		});
		auto op = ::exec::subscribe(::std::move(seq), bare_rcvr{ &sum, &done });
		::stdexec::start(op);
		assert(done && sum == 10);
	}

	// 2. 无锁 drop_when_busy 在 -fno-exceptions 下工作正常（emit 返回 bool）。
	{
		int sum = 0;
		bool done = false;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) noexcept {
				assert(em.emit(1));
				assert(em.emit(2));
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::drop_when_busy{});
		auto op = ::exec::subscribe(::std::move(seq), bare_rcvr{ &sum, &done });
		::stdexec::start(op);
		assert(done && sum == 3);
	}

	// 3. lifecycle::none 在 -fno-exceptions 下工作正常。
	{
		int sum = 0;
		bool done = false;
		auto seq = nc::make_push_sequence<int>(
			[](auto em) noexcept {
				(void)em.emit(5);
				(void)em.emit(7);
				em.complete();
			},
			nc::slot::single_slot{},
			nc::backpressure::bounded_fifo<4, nc::null_mutex>{},
			nc::recursion::trampoline_loop{},
			nc::lifecycle::none<>{});
		auto op = ::exec::subscribe(::std::move(seq), bare_rcvr{ &sum, &done });
		::stdexec::start(op);
		assert(done && sum == 12);
	}

	return 0;
}

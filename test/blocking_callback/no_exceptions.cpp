// 独立 -fno-exceptions 测试：仅包含纯核心头文件（不含 <exception>/<mutex>/<condition_variable>/<memory>），
// 验证 from_inline_callback 与 from_blocking_callback 在裸机/无异常环境下零开销编译与运行。

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>

#include <nagisa/concurrency/sequence/from_inline_callback.h>
#include <nagisa/concurrency/sequence/from_blocking_callback.h>

namespace nc = ::nagisa::concurrency;

namespace
{
	// 裸机 / 中断屏蔽风格自定义临界区（无 <mutex>，全程 noexcept）
	struct irq_cs
	{
		::std::atomic<int>* depth{ nullptr };

		template <class Fn>
		auto call_in_critical_section(Fn&& fn) const noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			if (depth)
				depth->fetch_add(1, ::std::memory_order_acquire);
			struct guard_t
			{
				::std::atomic<int>* p;
				~guard_t() noexcept
				{
					if (p)
						p->fetch_sub(1, ::std::memory_order_release);
				}
			} guard{ depth };
			return ::std::forward<Fn>(fn)();
		}
	};

	// 无标准库依赖的轻量自旋阻塞等待策略（验证纯核心 from_blocking_callback 的零依赖可用性）
	struct freestanding_spin_wait_policy
	{
		struct wait_node_base
		{
			::std::atomic<bool> ready{ false };
		};

		struct wake_token {};

		static constexpr bool notifies_under_lock = true;

		::std::atomic_flag lock_flag{};

		template <class Fn>
		auto with_lock(Fn&& fn) noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			while (lock_flag.test_and_set(::std::memory_order_acquire)) {}
			struct unlock_guard
			{
				::std::atomic_flag* f;
				~unlock_guard() noexcept { f->clear(::std::memory_order_release); }
			} g{ &lock_flag };
			return ::std::forward<Fn>(fn)();
		}

		auto prepare_wait_locked(wait_node_base& node) noexcept -> void
		{
			node.ready.store(false, ::std::memory_order_relaxed);
		}

		auto mark_ready_locked(wait_node_base& node) noexcept -> wake_token
		{
			node.ready.store(true, ::std::memory_order_release);
			return {};
		}

		auto notify_locked() noexcept -> void {}
		auto notify_unlocked(wake_token) noexcept -> void {}

		auto wait(wait_node_base& node) noexcept -> void
		{
			while (!node.ready.load(::std::memory_order_acquire)) {}
		}
	};

	static_assert(nc::blocking_wait_policy<freestanding_spin_wait_policy>);

	struct sync_span_receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		::std::uint32_t* total_sum;
		bool* completed;

		struct item_next_sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

			::std::uint32_t sum;
			::std::uint32_t* total;

			template <class R>
			struct op
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				R r;
				::std::uint32_t sum;
				::std::uint32_t* total;

				auto start() & noexcept -> void
				{
					*total += sum;
					::stdexec::set_value(::std::move(r));
				}
			};

			template <::stdexec::receiver R>
			auto connect(R r) && noexcept -> op<R>
			{
				return op<R>{ ::std::move(r), sum, total };
			}

			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		struct grab_rcvr
		{
			using receiver_concept = ::stdexec::receiver_t;
			::std::uint32_t* out;
			auto set_value(::std::span<::std::byte const> view) && noexcept -> void
			{
				for (auto b : view)
					*out += ::std::to_integer<::std::uint32_t>(b);
			}
			auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
		};

		template <::stdexec::sender Item>
		auto set_next(Item&& item) noexcept -> item_next_sender
		{
			::std::uint32_t s = 0;
			auto iop = ::stdexec::connect(::std::move(item), grab_rcvr{ &s });
			::stdexec::start(iop);
			return item_next_sender{ s, total_sum };
		}

		auto set_value() && noexcept -> void { *completed = true; }
		auto set_stopped() && noexcept -> void {}
		auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};
}

int main()
{
	::std::atomic<int> depth{ 0 };
	::std::uint32_t sum = 0;
	bool completed = false;
	bool unregistered = false;

	auto inline_seq = nc::from_inline_callback<::std::span<::std::byte const>>(
		[&](auto emitter) noexcept {
			for (int i = 1; i <= 4; ++i)
			{
				::std::array<::std::byte, 2> buf{
					static_cast<::std::byte>(i),
					static_cast<::std::byte>(i),
				};
				auto const st = emitter.emit(::std::span<::std::byte const>{ buf });
				assert(st == nc::emit_status::accepted);
				(void)st;
			}
			emitter.set_done();
			return [&]() noexcept { unregistered = true; };
		},
		nc::with_critical_section(irq_cs{ &depth }));

	using inline_sigs = decltype(decltype(inline_seq)::template get_completion_signatures<decltype(inline_seq), ::stdexec::env<>>());
	static_assert(::std::is_same_v<inline_sigs, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

	auto op1 = ::exec::subscribe(::std::move(inline_seq), sync_span_receiver{ &sum, &completed });
	::stdexec::start(op1);

	assert(completed);
	assert(unregistered);
	assert(sum == 20);
	assert(depth.load() == 0);

	// 同时验证纯核心 from_blocking_callback 在 -fno-exceptions 下可零依赖编译与运行
	::std::uint32_t sum2 = 0;
	bool completed2 = false;
	bool unregistered2 = false;

	auto blocking_seq = nc::from_blocking_callback<::std::span<::std::byte const>>(
		[&](auto emitter) noexcept {
			::std::array<::std::byte, 3> buf{
				::std::byte{ 5 }, ::std::byte{ 6 }, ::std::byte{ 7 }
			};
			auto const st = emitter.emit_and_wait(::std::span<::std::byte const>{ buf });
			assert(st == nc::emit_status::accepted);
			(void)st;
			emitter.set_done();
			return [&]() noexcept { unregistered2 = true; };
		},
		nc::with_blocking_wait<freestanding_spin_wait_policy>());

	using blocking_sigs = decltype(decltype(blocking_seq)::template get_completion_signatures<decltype(blocking_seq), ::stdexec::env<>>());
	static_assert(::std::is_same_v<blocking_sigs, ::stdexec::completion_signatures<::stdexec::set_value_t()>>);

	auto op2 = ::exec::subscribe(::std::move(blocking_seq), sync_span_receiver{ &sum2, &completed2 });
	::stdexec::start(op2);

	assert(completed2);
	assert(unregistered2);
	assert(sum2 == 18);

	return 0;
}

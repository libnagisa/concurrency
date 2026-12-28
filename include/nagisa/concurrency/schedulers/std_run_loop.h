#pragma once

#include <thread>

#include <nagisa/concurrency/schedulers/run_loop.h>

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 宿主标准库等待策略：零状态、零额外开销，内存序与等待行为与 stdexec::run_loop 完全一致。
struct std_wait_policy {
	static constexpr auto push_order = ::std::memory_order_acq_rel;
	static constexpr auto pop_order = ::std::memory_order_acquire;

	static constexpr void attach_consumer() noexcept {}
	static constexpr void detach_consumer() noexcept {}

	template <class T>
	static constexpr void wait(::std::atomic<T*>& head) noexcept {
		head.wait(nullptr);
	}

	template <class T>
	static constexpr void notify(::std::atomic<T*>& head) noexcept {
		head.notify_one();
	}

	static void yield() noexcept {
		::std::this_thread::yield();
	}
};

static_assert(run_loop_wait_policy_for<std_wait_policy, int>);
static_assert(!isr_run_loop_wait_policy_for<std_wait_policy, int>);

// 宿主标准库版本：零状态等待策略，内存序、查询行为与性能与 stdexec::run_loop 完全一致。
struct std_run_loop : basic_run_loop<std_run_loop, ::stdexec::env<>, std_wait_policy> {
	using base_type = basic_run_loop<std_run_loop, ::stdexec::env<>, std_wait_policy>;

	std_run_loop() = default;

	struct scheduler : base_type::scheduler_base {
	private:
		friend base_type;

		constexpr explicit scheduler(base_type* loop) noexcept
			: base_type::scheduler_base{loop} {}
	};
};

static_assert(::stdexec::scheduler<std_run_loop::scheduler>);

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::std_wait_policy;
using details::std_run_loop;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

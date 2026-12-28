#pragma once

#include <nagisa/concurrency/call_in_critical_section.h>

#include <nagisa/concurrency/schedulers/run_loop.h>

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 裸机等待策略默认空操作回调（无状态，配合 [[no_unique_address]] 实现零空间开销）。
struct noop_idle {
	constexpr void operator()() const noexcept {}
};

struct noop_wake {
	constexpr void operator()() const noexcept {}
};

struct noop_yield {
	constexpr void operator()() const noexcept {}
};

// 可高度定制的裸机等待策略：
// - CriticalSection：复用 call_in_critical_section，
//   在关中断临界区内完成“检查队列仍为空 -> 执行休眠原语（如 WFI）”，消除丢唤醒窗口。
// - IdleFn：队列为空时在临界区内执行的休眠/等待原语（例如 __WFI）。
// - WakeFn：入队使队列由空转非空时的唤醒原语（例如 __SEV，返回 bool 或 void）。
// - YieldFn：finish() 排空在飞任务时的让出原语。
// - PushOrder / PopOrder：按单核/多核与硬件内存模型按需配置。
template <
	class CriticalSection,
	class IdleFn = noop_idle,
	class WakeFn = noop_wake,
	class YieldFn = noop_yield,
	::std::memory_order PushOrder = ::std::memory_order_acq_rel,
	::std::memory_order PopOrder = ::std::memory_order_acquire>
struct baremetal_wait_policy {
	static constexpr auto push_order = PushOrder;
	static constexpr auto pop_order = PopOrder;

	static_assert(::std::is_nothrow_invocable_v<IdleFn&>, "IdleFn 必须满足 noexcept 可调用");
	static_assert(::std::is_nothrow_invocable_v<WakeFn&>, "WakeFn 必须满足 noexcept 可调用");
	static_assert(::std::is_nothrow_invocable_v<YieldFn&>, "YieldFn 必须满足 noexcept 可调用");

	[[no_unique_address]] CriticalSection _cs{};
	[[no_unique_address]] IdleFn _idle{};
	[[no_unique_address]] WakeFn _wake{};
	[[no_unique_address]] YieldFn _yield{};

	constexpr void attach_consumer() noexcept {}
	constexpr void detach_consumer() noexcept {}

	template <class T>
	constexpr void wait(::std::atomic<T*>& head) noexcept {
		// 借助 call_in_critical_section 将“检查队列为空”与“进入休眠”合并为原子操作，防止丢唤醒。
		auto idle_if_empty = [&]() noexcept {
			if (head.load(pop_order) == nullptr) {
				_idle();
			}
		};
		static_assert(
			noexcept(call_in_critical_section(_cs, idle_if_empty)),
			"CriticalSection 配合 call_in_critical_section 必须满足 noexcept");
		call_in_critical_section(_cs, idle_if_empty);
	}

	template <class T>
	constexpr void notify(::std::atomic<T*>&) noexcept {
		_wake();
	}

	// ISR 专用唤醒入口：通过 always_inline + flatten 展平进调用方所在段（如用户自定义的 IRAM_ATTR 中断函数），不依赖 IRAM_ATTR。
	template <class T>
	[[nodiscard]]
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
#if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#endif
	constexpr auto notify_from_isr(::std::atomic<T*>&) noexcept -> bool {
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			if constexpr (::std::convertible_to<::std::invoke_result_t<WakeFn&>, bool>) {
				return static_cast<bool>(_wake());
			} else {
				_wake();
				return false;
			}
		}
	}

	constexpr void yield() noexcept {
		_yield();
	}
};

// 裸机无锁事件循环：可通过模板参数完全定制临界区、休眠、唤醒、让出原语与内存序。
template <
	class CriticalSection,
	class IdleFn = noop_idle,
	class WakeFn = noop_wake,
	class YieldFn = noop_yield,
	::std::memory_order PushOrder = ::std::memory_order_acq_rel,
	::std::memory_order PopOrder = ::std::memory_order_acquire>
struct baremetal_run_loop
	: basic_run_loop<
		baremetal_run_loop<CriticalSection, IdleFn, WakeFn, YieldFn, PushOrder, PopOrder>,
		::stdexec::env<>,
		baremetal_wait_policy<CriticalSection, IdleFn, WakeFn, YieldFn, PushOrder, PopOrder>> {
	using wait_policy_type = baremetal_wait_policy<CriticalSection, IdleFn, WakeFn, YieldFn, PushOrder, PopOrder>;
	using base_type = basic_run_loop<baremetal_run_loop, ::stdexec::env<>, wait_policy_type>;

	baremetal_run_loop() = default;

	struct scheduler : base_type::scheduler_base {
	private:
		friend base_type;

		constexpr explicit scheduler(base_type* loop) noexcept
			: base_type::scheduler_base{loop} {}
	};
};

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::noop_idle;
using details::noop_wake;
using details::noop_yield;
using details::baremetal_wait_policy;
using details::baremetal_run_loop;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

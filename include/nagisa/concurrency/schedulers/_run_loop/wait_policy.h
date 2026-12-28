#pragma once

#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// run_loop 的最小等待/唤醒策略契约（纯 C++，无 RTOS/ESP/std::thread 依赖）。
// 将队列头原子引用与内存序参数一并交给策略：
// 既能让宿主端零开销完全对齐 stdexec::run_loop，
// 也能让 FreeRTOS 或裸机策略按需定制内存序与唤醒原语。
template <class Policy, class Task>
concept run_loop_wait_policy_for = requires(Policy& policy, ::std::atomic<Task*>& head) {
	{ Policy::push_order } -> ::std::convertible_to<::std::memory_order>;
	{ Policy::pop_order } -> ::std::convertible_to<::std::memory_order>;
	{ policy.attach_consumer() } noexcept;
	{ policy.detach_consumer() } noexcept;
	{ policy.wait(head) } noexcept;
	{ policy.notify(head) } noexcept;
	{ policy.yield() } noexcept;
};

// 支持从中断上下文（ISR）安全唤醒消费者的等待策略契约。
template <class Policy, class Task>
concept isr_run_loop_wait_policy_for = run_loop_wait_policy_for<Policy, Task>
	&& requires(Policy& policy, ::std::atomic<Task*>& head) {
		{ policy.notify_from_isr(head) } noexcept -> ::std::same_as<bool>;
	};

NAGISA_BUILD_LIB_DETAIL_END

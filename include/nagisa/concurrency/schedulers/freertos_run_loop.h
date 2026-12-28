#pragma once

#if __has_include("freertos/FreeRTOS.h")
#	include "freertos/FreeRTOS.h"
#	include "freertos/task.h"
#elif __has_include("FreeRTOS.h")
#	include "FreeRTOS.h"
#	include "task.h"
#else
#	error "freertos_run_loop.h 需要 FreeRTOS 头文件（freertos/FreeRTOS.h 或 FreeRTOS.h）"
#endif

#include <nagisa/concurrency/schedulers/run_loop.h>

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 纯任务间通信的 FreeRTOS 通知等待策略：配合无锁 MPSC 原子栈使用，无需任何自旋锁。
// push/pop 使用 seq_cst，与 attach_consumer() 形成 Dekker 全序，防止丢唤醒。
template <UBaseType_t NotifyIndex>
struct freertos_wait_policy {
	static_assert(
		NotifyIndex < configTASK_NOTIFICATION_ARRAY_ENTRIES,
		"NotifyIndex 超过 configTASK_NOTIFICATION_ARRAY_ENTRIES");

	static constexpr auto push_order = ::std::memory_order_seq_cst;
	static constexpr auto pop_order = ::std::memory_order_seq_cst;

	::std::atomic<TaskHandle_t> _consumer{nullptr};

	static_assert(::std::atomic<TaskHandle_t>::is_always_lock_free);

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void attach_consumer() noexcept {
		_consumer.store(xTaskGetCurrentTaskHandle(), ::std::memory_order_seq_cst);
	}

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void detach_consumer() noexcept {
		_consumer.store(nullptr, ::std::memory_order_release);
	}

	template <class T>
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void wait(::std::atomic<T*>& head) noexcept {
		// 若队列已非空则直接返回，避免无谓阻塞。
		if (head.load(::std::memory_order_acquire) != nullptr) {
			return;
		}
		// pdTRUE：退出时将通知计数清零，等效二值信号量语义。
		ulTaskNotifyTakeIndexed(NotifyIndex, pdTRUE, portMAX_DELAY);
	}

	template <class T>
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void notify(::std::atomic<T*>&) noexcept {
		if (auto consumer = _consumer.load(::std::memory_order_seq_cst); consumer != nullptr) {
			xTaskNotifyGiveIndexed(consumer, NotifyIndex);
		}
	}

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	static void yield() noexcept {
		taskYIELD();
	}
};

// 支持从 ISR 安全唤醒消费者的 FreeRTOS 通知等待策略。
template <UBaseType_t NotifyIndex>
struct freertos_isr_wait_policy {
	static_assert(
		NotifyIndex < configTASK_NOTIFICATION_ARRAY_ENTRIES,
		"NotifyIndex 超过 configTASK_NOTIFICATION_ARRAY_ENTRIES");

	static constexpr auto push_order = ::std::memory_order_seq_cst;
	static constexpr auto pop_order = ::std::memory_order_seq_cst;

	::std::atomic<TaskHandle_t> _consumer{nullptr};

	static_assert(::std::atomic<TaskHandle_t>::is_always_lock_free);

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void attach_consumer() noexcept {
		_consumer.store(xTaskGetCurrentTaskHandle(), ::std::memory_order_seq_cst);
	}

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void detach_consumer() noexcept {
		_consumer.store(nullptr, ::std::memory_order_release);
	}

	template <class T>
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void wait(::std::atomic<T*>& head) noexcept {
		if (head.load(::std::memory_order_acquire) != nullptr) {
			return;
		}
		ulTaskNotifyTakeIndexed(NotifyIndex, pdTRUE, portMAX_DELAY);
	}

	template <class T>
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	void notify(::std::atomic<T*>&) noexcept {
		if (auto consumer = _consumer.load(::std::memory_order_seq_cst); consumer != nullptr) {
			if (xPortInIsrContext()) [[unlikely]] {
				BaseType_t higher_prio_woken = pdFALSE;
				vTaskNotifyGiveIndexedFromISR(consumer, NotifyIndex, &higher_prio_woken);
				if (higher_prio_woken == pdTRUE) {
					portYIELD_FROM_ISR();
				}
			} else {
				xTaskNotifyGiveIndexed(consumer, NotifyIndex);
			}
		}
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
	bool notify_from_isr(::std::atomic<T*>&) noexcept {
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			auto consumer = _consumer.load(::std::memory_order_seq_cst);
			if (consumer == nullptr) [[unlikely]] {
				return false;
			}
			BaseType_t higher_prio_woken = pdFALSE;
			vTaskNotifyGiveIndexedFromISR(consumer, NotifyIndex, &higher_prio_woken);
			return higher_prio_woken == pdTRUE;
		}
	}

#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	static void yield() noexcept {
		taskYIELD();
	}
};

static_assert(run_loop_wait_policy_for<freertos_wait_policy<0>, int>);
static_assert(!isr_run_loop_wait_policy_for<freertos_wait_policy<0>, int>);
static_assert(isr_run_loop_wait_policy_for<freertos_isr_wait_policy<0>, int>);

// 纯任务间通信的 FreeRTOS 无锁事件循环。
template <UBaseType_t NotifyIndex = 0>
struct freertos_run_loop
	: basic_run_loop<freertos_run_loop<NotifyIndex>, ::stdexec::env<>, freertos_wait_policy<NotifyIndex>> {
	using base_type = basic_run_loop<freertos_run_loop<NotifyIndex>, ::stdexec::env<>, freertos_wait_policy<NotifyIndex>>;

	freertos_run_loop() = default;

	struct scheduler : base_type::scheduler_base {
	private:
		friend base_type;

		constexpr explicit scheduler(base_type* loop) noexcept
			: base_type::scheduler_base{loop} {}
	};
};

// 支持从 ISR 安全投递并唤醒消费者的 FreeRTOS 无锁事件循环。
template <UBaseType_t NotifyIndex = 0>
struct freertos_isr_run_loop
	: basic_run_loop<freertos_isr_run_loop<NotifyIndex>, ::stdexec::env<>, freertos_isr_wait_policy<NotifyIndex>> {
	using base_type = basic_run_loop<freertos_isr_run_loop<NotifyIndex>, ::stdexec::env<>, freertos_isr_wait_policy<NotifyIndex>>;

	freertos_isr_run_loop() = default;

	struct scheduler : base_type::scheduler_base {
	private:
		friend base_type;

		constexpr explicit scheduler(base_type* loop) noexcept
			: base_type::scheduler_base{loop} {}
	};
};

static_assert(::stdexec::scheduler<freertos_run_loop<0>::scheduler>);
static_assert(::stdexec::scheduler<freertos_isr_run_loop<0>::scheduler>);

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::freertos_wait_policy;
using details::freertos_isr_wait_policy;
using details::freertos_run_loop;
using details::freertos_isr_run_loop;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

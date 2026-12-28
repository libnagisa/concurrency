#pragma once

#include "./intrusive_queue.h"
#include "./wait_policy.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 无锁 MPSC 原子侵入式栈：多生产者头插，消费者 pop_all() 整批摘出并原地翻转恢复 FIFO 顺序。
// 内存序与等待/唤醒原语全部由 WaitPolicy 参数化注入，核心零平台依赖。
template <auto NextPtr, class WaitPolicy>
class atomic_intrusive_queue;

template <class T, T* T::* NextPtr, class WaitPolicy>
	requires run_loop_wait_policy_for<WaitPolicy, T>
class alignas(64) atomic_intrusive_queue<NextPtr, WaitPolicy> {
public:
	static_assert(::std::atomic<T*>::is_always_lock_free);

	constexpr void attach_consumer() noexcept {
		_wait_policy.attach_consumer();
	}

	constexpr void detach_consumer() noexcept {
		_wait_policy.detach_consumer();
	}

	constexpr void yield() noexcept {
		_wait_policy.yield();
	}

	// 内存序由 WaitPolicy::push_order 决定。
	constexpr auto push(T* node) noexcept -> bool {
		assert(node != nullptr);
		T* old_head = _head.load(::std::memory_order_relaxed);
		do {
			node->*NextPtr = old_head;
		} while (!_head.compare_exchange_weak(
			old_head, node, WaitPolicy::push_order, ::std::memory_order_relaxed));

		// 仅在队列由空变为非空时唤醒消费者，避免重复通知。
		if (old_head != nullptr) {
			return false;
		}

		_wait_policy.notify(_head);
		return true;
	}

	// ISR 专用入队入口：返回是否需要调用方执行任务切换（portYIELD_FROM_ISR）。
	// 通过 always_inline + flatten 展平进调用方所在段（例如用户自定义的 IRAM_ATTR 中断函数），不依赖 IRAM_ATTR。
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
#if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#endif
	constexpr auto push_from_isr(T* node) noexcept -> bool
		requires isr_run_loop_wait_policy_for<WaitPolicy, T> {
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			T* old_head = _head.load(::std::memory_order_relaxed);
			do {
				node->*NextPtr = old_head;
			} while (!_head.compare_exchange_weak(
				old_head, node, WaitPolicy::push_order, ::std::memory_order_relaxed));

			if (old_head != nullptr) {
				return false;
			}

			return _wait_policy.notify_from_isr(_head);
		}
	}

	constexpr void wait_for_item() noexcept {
		_wait_policy.wait(_head);
	}

	[[nodiscard]]
	constexpr auto pop_all() noexcept -> intrusive_queue<NextPtr> {
		auto* const list = _head.exchange(nullptr, WaitPolicy::pop_order);
		return intrusive_queue<NextPtr>::make_reversed(list);
	}

private:
	::std::atomic<T*> _head{nullptr};
	[[no_unique_address]] WaitPolicy _wait_policy{};
};

NAGISA_BUILD_LIB_DETAIL_END

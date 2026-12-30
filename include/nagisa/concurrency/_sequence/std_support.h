#pragma once

// 可选扩展：宿主标准库同步原语支持（std::mutex / std::condition_variable）
// 对应 schedulers/std_run_loop.h 的分层思路：核心序列头文件不包含 <mutex> 与
// <condition_variable>，宿主环境按需包含 <nagisa/concurrency/sequence/std_support.h>
// 即可直接使用 with_std_mutex() 与 std_blocking_wait_policy / with_std_blocking_wait()。

#include <condition_variable>
#include <mutex>

#include "./policies.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// 便捷临界区策略：在 op_state 内原地默认构造 ::std::mutex
	[[nodiscard]] constexpr auto with_std_mutex() noexcept -> critical_section_type<::std::mutex>
	{
		return {};
	}

	// 宿主默认阻塞等待策略（用于 from_blocking_callback）：
	// 使用 op_state（或控制块）拥有的 std::mutex + std::condition_variable，
	// notifies_under_lock == true 确保所有通知均在持锁期间完成，绝不在解锁后触碰栈上 wait_node。
	struct std_blocking_wait_policy
	{
		struct wait_node_base
		{
			bool _done{ false };
		};

		struct wake_token {};

		static constexpr bool notifies_under_lock = true;

		::std::mutex _mtx{};
		::std::condition_variable _cv{};

		std_blocking_wait_policy() = default;
		std_blocking_wait_policy(std_blocking_wait_policy&&) = delete;
		std_blocking_wait_policy(std_blocking_wait_policy const&) = delete;
		auto operator=(std_blocking_wait_policy&&) -> std_blocking_wait_policy& = delete;
		auto operator=(std_blocking_wait_policy const&) -> std_blocking_wait_policy& = delete;

		template <class Fn>
		auto with_lock(Fn&& fn) noexcept(noexcept(::std::forward<Fn>(fn)())) -> decltype(auto)
		{
			::std::scoped_lock lk{ _mtx };
			return ::std::forward<Fn>(fn)();
		}

		auto prepare_wait_locked(wait_node_base& node) noexcept -> void
		{
			node._done = false;
		}

		auto mark_ready_locked(wait_node_base& node) noexcept -> wake_token
		{
			node._done = true;
			return {};
		}

		auto notify_locked() noexcept -> void
		{
			_cv.notify_all();
		}

		auto notify_unlocked(wake_token) noexcept -> void {}

		auto wait(wait_node_base& node) noexcept -> void
		{
			::std::unique_lock lk{ _mtx };
			_cv.wait(lk, [&]() noexcept { return node._done; });
		}
	};

	static_assert(blocking_wait_policy<std_blocking_wait_policy>);

	// 便捷阻塞等待策略：在 op_state 内原地默认构造 std_blocking_wait_policy
	[[nodiscard]] constexpr auto with_std_blocking_wait() noexcept -> blocking_wait_type<std_blocking_wait_policy>
	{
		return {};
	}
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

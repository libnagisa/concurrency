#pragma once

#include <concepts>
#include <iterator>
#include <type_traits>
#include <utility>

#include <nagisa/concurrency/call_in_critical_section.h>
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace requeue_policy
{
	struct immediate
	{
		template <basic_lockable Mutex, class Q>
		[[nodiscard]] constexpr static auto get_queue(Mutex&, Q& q) noexcept -> Q&
		{
			return q;
		}

		template <basic_lockable Mutex, class Q>
		[[nodiscard]] constexpr static auto pop(Mutex& mutex, Q& q)
			noexcept(
				nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(q))
				&& noexcept(q.pop_front())) -> typename Q::pointer
		{
			return call_in_critical_section(mutex, [&]() noexcept(
				noexcept(::std::empty(q)) && noexcept(q.pop_front())) -> typename Q::pointer {
				if (!::std::empty(q))
				{
					auto task = q.pop_front();
					task->pending = false;
					return task;
				}
				return nullptr;
			});
		}

		template <basic_lockable Mutex, class Q, ::std::predicate<typename Q::pointer> F>
		[[nodiscard]] constexpr static auto pop_if(Mutex& mutex, Q& q, F&& f)
			noexcept(
				nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(q))
				&& noexcept(q.pop_front())
				&& noexcept(q.push_front(::std::declval<typename Q::pointer>()))
				&& ::std::is_nothrow_invocable_r_v<bool, F, typename Q::pointer>) -> typename Q::pointer
		{
			auto task = call_in_critical_section(mutex, [&]() noexcept(
				noexcept(::std::empty(q)) && noexcept(q.pop_front())) -> typename Q::pointer {
				if (!::std::empty(q))
				{
					auto t = q.pop_front();
					t->pending = false;
					return t;
				}
				return nullptr;
			});
			if (task && !::std::forward<F>(f)(task))
			{
				call_in_critical_section(mutex, [&]() noexcept(noexcept(q.push_front(task))) {
					task->pending = true;
					q.push_front(task);
				});
			}
			return task;
		}
	};

	struct deferred
	{
		// 隐含约束：依赖 Q（如 intrusive_list）默认构造为空且可平凡移动。
		template <basic_lockable Mutex, class Q>
		[[nodiscard]] constexpr static auto get_queue(Mutex& mutex, Q& q)
			noexcept(nothrow_basic_lockable<Mutex> && ::std::is_nothrow_default_constructible_v<Q> && ::std::is_nothrow_move_constructible_v<Q>) -> Q
		{
			return call_in_critical_section(mutex, [&]() noexcept(
				::std::is_nothrow_default_constructible_v<Q> && ::std::is_nothrow_move_constructible_v<Q>) -> Q {
				return ::std::exchange(q, {});
			});
		}

		template <basic_lockable Mutex, class Q>
		[[nodiscard]] constexpr static auto pop(Mutex& mutex, Q& q)
			noexcept(
				nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(q))
				&& noexcept(q.pop_front())) -> typename Q::pointer
		{
			if (!::std::empty(q))
			{
				auto task = q.pop_front();
				call_in_critical_section(mutex, [&]() noexcept { task->pending = false; });
				return task;
			}
			return nullptr;
		}

		template <basic_lockable Mutex, class Q, ::std::predicate<typename Q::pointer> F>
		[[nodiscard]] constexpr static auto pop_if(Mutex& mutex, Q& q, F&& f, Q& defer_q)
			noexcept(
				nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(q))
				&& noexcept(q.pop_front())
				&& noexcept(defer_q.push_back(::std::declval<typename Q::pointer>()))
				&& ::std::is_nothrow_invocable_r_v<bool, F, typename Q::pointer>) -> typename Q::pointer
		{
			if (!::std::empty(q))
			{
				auto task = q.pop_front();
				call_in_critical_section(mutex, [&]() noexcept { task->pending = false; });
				if (!::std::forward<F>(f)(task))
				{
					call_in_critical_section(mutex, [&]() noexcept(noexcept(defer_q.push_back(task))) {
						task->pending = true;
						defer_q.push_back(task);
					});
				}
				return task;
			}
			return nullptr;
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

#include <nagisa/build_lib/destruct.h>

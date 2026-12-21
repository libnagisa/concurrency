#pragma once

#include <concepts>
#include <type_traits>
#include <utility>
#if __has_include(<mutex>)
#	include <mutex>
#endif

#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

template <class Mutex>
concept basic_lockable = requires(Mutex& mutex)
{
	mutex.lock();
	mutex.unlock();
};

template <class Mutex>
concept nothrow_basic_lockable = basic_lockable<Mutex> && requires(Mutex& mutex)
{
	{ mutex.lock() } noexcept;
	{ mutex.unlock() } noexcept;
};

inline constexpr struct call_in_critical_section_t
{
#if __has_cpp_attribute(gnu::always_inline) && __has_cpp_attribute(gnu::flatten)
	[[gnu::always_inline, gnu::flatten]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
	constexpr
#if defined(__cpp_static_call_operator)
	static
#endif
	auto operator()(basic_lockable auto&& mutex, ::std::invocable auto&& f, ::std::predicate auto&&... pred)
#if !defined(__cpp_static_call_operator)
	const
#endif
		noexcept(
			nothrow_basic_lockable<::std::remove_reference_t<decltype(mutex)>>
			&& ::std::is_nothrow_invocable_v<decltype(f)>
			&& (... && ::std::is_nothrow_invocable_v<decltype(pred)&>))
		-> decltype(::std::forward<decltype(f)>(f)())
		requires(sizeof...(pred) < 2)
	{
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
#if __has_include(<mutex>)
			while (true)
			{
				[[maybe_unused]] ::std::lock_guard lock{ mutex };
				if ((... && pred()))
					return ::std::forward<decltype(f)>(f)();
			}
#else
			while (true)
			{
				mutex.lock();
				struct unlock_guard
				{
					::std::remove_reference_t<decltype(mutex)>& _mutex;
					constexpr ~unlock_guard() noexcept(noexcept(_mutex.unlock())) { _mutex.unlock(); }
				} guard{ mutex };
				if ((... && pred()))
					return ::std::forward<decltype(f)>(f)();
			}
#endif
		}
	}
} call_in_critical_section{};

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::basic_lockable;
using details::nothrow_basic_lockable;
using details::call_in_critical_section_t;
using details::call_in_critical_section;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

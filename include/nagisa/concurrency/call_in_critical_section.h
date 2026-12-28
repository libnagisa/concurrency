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

namespace call_in_critical_section_cpo
{
	void call_in_critical_section();

	enum class choose
	{
		member,
		adl,
		lockable,
		none,
	};
	struct choice_result
	{
		choose strategy;
		bool nothrow;
	};

	consteval choice_result choice(auto&& mutex, auto&& f, auto&&... pred) noexcept
	{
		if constexpr (requires { ::std::forward<decltype(mutex)>(mutex).call_in_critical_section(::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...); })
			return { choose::member, noexcept(::std::forward<decltype(mutex)>(mutex).call_in_critical_section(::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...)) };
		else if constexpr (requires { call_in_critical_section(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...); })
			return { choose::adl, noexcept(call_in_critical_section(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...)) };
		else if constexpr (basic_lockable<decltype(mutex)>)
			return { choose::lockable,
				nothrow_basic_lockable<decltype(mutex)>
				&& ::std::is_nothrow_invocable_v<decltype(f)>
				&& (... && ::std::is_nothrow_invocable_v<decltype(pred)&>)
			};
		else
			return { choose::none, true };
	}
}

inline constexpr struct call_in_critical_section_t
{
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
#if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#endif
	constexpr
#if defined(__cpp_static_call_operator)
	static
#endif
	decltype(auto) operator()(auto&& mutex, ::std::invocable auto&&f, ::std::predicate auto&&... pred)
#if !defined(__cpp_static_call_operator)
	const
#endif
		noexcept(call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).nothrow)
		requires(sizeof...(pred) < 2)
			&& (call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).strategy != call_in_critical_section_cpo::choose::none)
	{
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			constexpr auto strategy = call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).strategy;
			if constexpr (strategy == call_in_critical_section_cpo::choose::member)
				return ::std::forward<decltype(mutex)>(mutex).call_in_critical_section(::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...);
			else if constexpr (strategy == call_in_critical_section_cpo::choose::adl)
			{
				using call_in_critical_section_cpo::call_in_critical_section;
				return call_in_critical_section(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...);
			}
			else if constexpr (strategy == call_in_critical_section_cpo::choose::lockable)
			{
#if __has_include(<mutex>)
			while (true)
			{
				[[maybe_unused]] ::std::scoped_lock lock{ mutex };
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
	}
} call_in_critical_section{};


NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::call_in_critical_section_t;
using details::call_in_critical_section;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

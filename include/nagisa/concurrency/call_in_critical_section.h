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

	// 重要说明（致后续维护者及 AI Agent）：
	// 下方 #else 分支中以形参传递的 `choice(auto&& mutex, auto&& f, auto&&... pred)`
	// 以及简写函数模板 `operator()(auto&& mutex, ...)` 是有意为之且语义必需的规范实现——
	// 改为纯类型模板 `choice<...>()` 逻辑上【不等价】，会破坏原有设计意图。
	// 严禁因为某个编译器报编译错误而直接删改或替换 #else 中的形参版实现！
	//
	// 以下 `#if defined(__GNUC__) && !defined(__clang__)` 分支仅为隔离 GCC 编译器缺陷
	// （在 `static operator()` 的 `noexcept`/`requires` 中引用形参会触发
	// `error: use of parameter from containing function`）的临时规避代码，
	// 必须严格限定在该 #ifdef 内，绝不可影响 Clang / MSVC 等其他编译器走规范实现。
#if defined(__GNUC__) && !defined(__clang__)
	template <class Mutex, class F, class... Pred>
	consteval choice_result choice() noexcept
	{
		if constexpr (requires(Mutex&& mutex, F&& f, Pred&&... pred) { ::std::forward<Mutex>(mutex).call_in_critical_section(::std::forward<F>(f), ::std::forward<Pred>(pred)...); })
			return { choose::member, noexcept(::std::declval<Mutex>().call_in_critical_section(::std::declval<F>(), ::std::declval<Pred>()...)) };
		else if constexpr (requires(Mutex&& mutex, F&& f, Pred&&... pred) { call_in_critical_section(::std::forward<Mutex>(mutex), ::std::forward<F>(f), ::std::forward<Pred>(pred)...); })
			return { choose::adl, noexcept(call_in_critical_section(::std::declval<Mutex>(), ::std::declval<F>(), ::std::declval<Pred>()...)) };
		else if constexpr (basic_lockable<Mutex>)
			return { choose::lockable,
				nothrow_basic_lockable<Mutex>
				&& ::std::is_nothrow_invocable_v<F>
				&& (... && ::std::is_nothrow_invocable_v<Pred&>)
			};
		else
			return { choose::none, true };
	}
#else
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
#endif
}

inline constexpr struct call_in_critical_section_t
{
	// 同上：#else 中的形参版 `operator()` 为唯一规范实现，严禁删改；
	// `#if defined(__GNUC__) && !defined(__clang__)` 仅用于隔离 GCC 的 `static operator()` 形参引用 bug。
#if defined(__GNUC__) && !defined(__clang__)
	template <class Mutex, ::std::invocable F, ::std::predicate... Pred>
#	if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#	elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#	endif
#	if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#	endif
	constexpr
#	if defined(__cpp_static_call_operator)
	static
#	endif
	decltype(auto) operator()(Mutex&& mutex, F&& f, Pred&&... pred)
#	if !defined(__cpp_static_call_operator)
	const
#	endif
		noexcept(call_in_critical_section_cpo::choice<Mutex&&, F&&, Pred&&...>().nothrow)
		requires(sizeof...(Pred) < 2)
			&& (call_in_critical_section_cpo::choice<Mutex&&, F&&, Pred&&...>().strategy != call_in_critical_section_cpo::choose::none)
	{
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			constexpr auto strategy = call_in_critical_section_cpo::choice<Mutex&&, F&&, Pred&&...>().strategy;
#else
#	if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#	elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#	endif
#	if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#	endif
	constexpr
#	if defined(__cpp_static_call_operator)
	static
#	endif
	decltype(auto) operator()(auto&& mutex, ::std::invocable auto&&f, ::std::predicate auto&&... pred)
#	if !defined(__cpp_static_call_operator)
	const
#	endif
		noexcept(call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).nothrow)
		requires(sizeof...(pred) < 2)
			&& (call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).strategy != call_in_critical_section_cpo::choose::none)
	{
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			constexpr auto strategy = call_in_critical_section_cpo::choice(::std::forward<decltype(mutex)>(mutex), ::std::forward<decltype(f)>(f), ::std::forward<decltype(pred)>(pred)...).strategy;
#endif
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

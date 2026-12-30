#pragma once

// 可选扩展：C++ 异常捕获策略（std_exception_policy / catch_exceptions）
// 使用方在支持异常的环境中按需显式包含 <nagisa/concurrency/sequence/exception.h>，
// 并将 nc::catch_exceptions 作为策略传入序列组件，即可捕获 registrar / set_next /
// connect / pop / 谓词 / 回调抛出的异常并转为 set_error(std::exception_ptr)。

#include <exception>

#include "./policies.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	struct std_exception_policy
	{
		static constexpr bool enabled = true;
		using extra_error_list = type_list<::std::exception_ptr>;

		// 执行 fn()；若编译期已保证 noexcept 则零开销直调，否则在 try/catch 中捕获异常
		// 并交由 on_error(std::current_exception()) 处理。返回 true 表示未抛异常。
		template <class Fn, class OnError>
		static constexpr auto guard_bool(Fn&& fn, OnError&& on_error) noexcept -> bool
		{
			if constexpr (::std::is_nothrow_invocable_v<Fn&&>)
			{
				::std::forward<Fn>(fn)();
				return true;
			}
			else
			{
				try
				{
					::std::forward<Fn>(fn)();
					return true;
				}
				catch (...)
				{
					::std::forward<OnError>(on_error)(::std::current_exception());
					return false;
				}
			}
		}

		// 执行 fn() 并在抛异常时调用 on_error(std::current_exception())。
		template <class Fn, class OnError>
		static constexpr auto guard_void(Fn&& fn, OnError&& on_error) noexcept -> void
		{
			if constexpr (::std::is_nothrow_invocable_v<Fn&&>)
			{
				::std::forward<Fn>(fn)();
			}
			else
			{
				try
				{
					::std::forward<Fn>(fn)();
				}
				catch (...)
				{
					::std::forward<OnError>(on_error)(::std::current_exception());
				}
			}
		}
	};

	// 便捷策略标签：传入序列数据源或适配器以启用 C++ 异常捕获
	inline constexpr std_exception_policy catch_exceptions{};

	template <>
	inline constexpr bool is_exception_policy_v<std_exception_policy> = true;
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

#pragma once

#include <type_traits>

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

template <class F>
struct with_result_of : F
{
	using R = ::std::invoke_result_t<F>;

	// NOLINTNEXTLINE(google-explicit-constructor)
	constexpr operator R() const noexcept(noexcept(static_cast<F const&>(*this)()))
	{
		return static_cast<F const&>(*this)();
	}

	// NOLINTNEXTLINE(google-explicit-constructor)
	constexpr operator R() noexcept(noexcept(static_cast<F&>(*this)()))
	{
		return static_cast<F&>(*this)();
	}
};

template <class F>
with_result_of(F) -> with_result_of<F>;

NAGISA_BUILD_LIB_DETAIL_END

#include <nagisa/build_lib/destruct.h>

#pragma once

#include "./token.h"

#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

template <class C, class Token>
concept available_container =
	resource_token<Token> &&
	requires(C & c, C const& cc, Token t) {
		c.push_back(::std::move(t));
		{ ::std::move(c.back()) } -> ::std::convertible_to<Token>;
		c.back() = ::std::move(t);
		c.pop_back();
		{ ::std::ranges::empty(cc) } -> ::std::convertible_to<bool>;
	};

// 批量池要在锁内判断 "现在够不够 n 个"，所以还需要 O(1) 的 size()。
template <class C, class Token>
concept sized_available_container =
	available_container<C, Token> &&
	requires(C const& cc) {
		{ ::std::ranges::size(cc) } -> ::std::integral;
	};

NAGISA_BUILD_LIB_DETAIL_END
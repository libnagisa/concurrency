#pragma once

#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 配合 [[no_unique_address]] / [[msvc::no_unique_address]] 实现零字节占位。
struct empty_t {};

#ifdef _MSC_VER
#	define NAGISA_SEQ_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#	define NAGISA_SEQ_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

// ============================================================================
// 流错误与已缓冲积压数据的交互标签
// ============================================================================
namespace stream_error
{
	struct drain_then_error {}; // 先播完缓冲中已接受的数据，再报告首个错误。
	struct fail_fast {};        // 收到错误立刻丢弃缓冲，等活跃 next_op 销毁后立即报告错误。
}

// ============================================================================
// 轻量类型列表（用于 ErrorList 等）
// ============================================================================

template <class... Ts>
struct type_list {};

// ============================================================================
// 基础工具：空锁、不可停止环境、续发项、环形缓冲、错误槽与完成签名
// ============================================================================

// 零字节空锁：满足 basic_lockable / nothrow_basic_lockable，单线程场景零开销接入 call_in_critical_section。
struct null_mutex
{
	constexpr auto lock() noexcept -> void {}
	constexpr auto unlock() noexcept -> void {}
};

// 供 offload receiver 使用的不可停止环境，避免转发已停止 token 导致 schedule() 同步短路自死锁。
struct unstoppable_env {};

// 无缓冲策略返回的静态空续发项：operator bool() 为 consteval false，让外层续发循环编译期消失。
struct no_next_item
{
	[[nodiscard]] constexpr explicit operator bool() const noexcept { return false; }

	template <class Token, class Lane>
	constexpr auto start_on(Token, Lane const&) && noexcept -> void {}
};

// 按值携带一组参数的续发项，start_on 时经 std::apply 无损展开为原始多参调用 lane.start(tok, xs...)。
template <class Tuple>
struct tuple_next_item
{
	::std::optional<Tuple> _value{};

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return _value.has_value(); }

	template <class Token, class Lane>
	auto start_on(Token tok, Lane const& lane) && -> void
	{
		::std::apply([&](auto&... xs) {
			lane.start(tok, ::std::move(xs)...);
		}, *_value);
	}
};

// 固定容量零堆分配环形缓冲：直接复用库内 manual_lifetime<T>。
template <class T, ::std::size_t Capacity>
class fixed_ring_buffer
{
	static_assert(Capacity >= 1, "fixed_ring_buffer 容量必须至少为 1");

	::std::array<manual_lifetime<T>, Capacity> _data{};
	::std::size_t _head{ 0 };
	::std::size_t _tail{ 0 };
	::std::size_t _size{ 0 };

public:
	static constexpr ::std::size_t capacity = Capacity;

	constexpr fixed_ring_buffer() noexcept = default;
	fixed_ring_buffer(fixed_ring_buffer const&) = delete;
	auto operator=(fixed_ring_buffer const&) -> fixed_ring_buffer& = delete;

	constexpr ~fixed_ring_buffer() noexcept
	{
		clear();
	}

	[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _size == 0; }
	[[nodiscard]] constexpr auto full() const noexcept -> bool { return _size == Capacity; }
	[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _size; }

	template <class... Args>
	constexpr auto try_push(Args&&... args)
		noexcept(::std::is_nothrow_constructible_v<T, Args&&...>) -> bool
	{
		if (full())
			return false;
		_data[_tail].construct(::std::forward<Args>(args)...);
		_tail = (_tail + 1) % Capacity;
		++_size;
		return true;
	}

	template <class... Args>
	constexpr auto push_overwrite(Args&&... args)
		noexcept(::std::is_nothrow_constructible_v<T, Args&&...>) -> bool
	{
		bool overwritten = false;
		if (full())
		{
			_data[_head].destroy();
			_head = (_head + 1) % Capacity;
			--_size;
			overwritten = true;
		}
		_data[_tail].construct(::std::forward<Args>(args)...);
		_tail = (_tail + 1) % Capacity;
		++_size;
		return overwritten;
	}

	[[nodiscard]] constexpr auto pop()
		noexcept(::std::is_nothrow_move_constructible_v<T>) -> T
	{
		T out(::std::move(_data[_head].get()));
		_data[_head].destroy();
		_head = (_head + 1) % Capacity;
		--_size;
		return out;
	}

	constexpr auto clear() noexcept -> void
	{
		while (_size > 0)
		{
			_data[_head].destroy();
			_head = (_head + 1) % Capacity;
			--_size;
		}
		_head = 0;
		_tail = 0;
	}
};

// 错误存储：空错误列表时特化为 0 字节空类。
template <class ErrorList>
struct error_storage;

template <>
struct error_storage<type_list<>>
{
	static constexpr bool has_errors = false;

	template <class E>
	constexpr auto store(E&&) noexcept -> void {}

	template <class Rcvr>
	constexpr auto emit_error(Rcvr&) noexcept -> void {}
};

template <class... Es>
struct error_storage<type_list<Es...>>
{
	static constexpr bool has_errors = true;

	::std::optional<::std::variant<Es...>> _err{};

	template <class E>
	constexpr auto store(E&& e) noexcept -> void
	{
		if (!_err.has_value())
			_err.emplace(::std::in_place_type<::std::decay_t<E>>, ::std::forward<E>(e));
	}

	template <class Rcvr>
	constexpr auto emit_error(Rcvr& rcvr) noexcept -> void
	{
		if (_err.has_value())
		{
			::std::visit([&](auto& err) noexcept {
				::stdexec::set_error(::std::move(rcvr), ::std::move(err));
			}, *_err);
		}
	}
};

template <bool HasStop, class ErrList>
struct seq_sigs_builder;

template <class... Es>
struct seq_sigs_builder<false, type_list<Es...>>
{
	using type = ::stdexec::completion_signatures<
		::stdexec::set_value_t(),
		::stdexec::set_error_t(Es)...>;
};

template <class... Es>
struct seq_sigs_builder<true, type_list<Es...>>
{
	using type = ::stdexec::completion_signatures<
		::stdexec::set_value_t(),
		::stdexec::set_stopped_t(),
		::stdexec::set_error_t(Es)...>;
};

template <class SeqRcvrEnv, class ErrorList>
using make_sequence_completion_signatures = typename seq_sigs_builder<
	!::stdexec::unstoppable_token<::stdexec::stop_token_of_t<SeqRcvrEnv>>,
	ErrorList>::type;

// 下游主动 break 属于序列正常结束（set_value），仅当外部 stop_token 也已请求停止时才发 set_stopped。
template <class SeqRcvr>
constexpr auto set_value_unless_stopped(SeqRcvr& rcvr) noexcept -> void
{
	if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<SeqRcvr>>>)
	{
		::stdexec::set_value(::std::move(rcvr));
	}
	else
	{
		if (::stdexec::get_stop_token(::stdexec::get_env(rcvr)).stop_requested())
			::stdexec::set_stopped(::std::move(rcvr));
		else
			::stdexec::set_value(::std::move(rcvr));
	}
}

NAGISA_BUILD_LIB_DETAIL_END

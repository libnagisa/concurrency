#pragma once

#include "./common.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 申请结果：静态恒成功（inline_stack 专用，让抢槽分支编译期折叠为直线代码）。
struct always_acquired
{
	[[nodiscard]] constexpr explicit operator bool() const noexcept { return true; }
	[[nodiscard]] constexpr static auto token() noexcept -> empty_t { return {}; }
};

// 申请结果：运行期可选 token。
template <class Token>
struct maybe_acquired
{
	bool _ok{ false };
	NAGISA_SEQ_NO_UNIQUE_ADDRESS Token _tok{};

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return _ok; }
	[[nodiscard]] constexpr auto token() const noexcept -> Token { return _tok; }
};

// 轻量连续槽位区间视图，满足 std::ranges::forward_range。
template <class Entry>
struct slot_span
{
	Entry* _data{ nullptr };
	::std::size_t _size{ 0 };

	[[nodiscard]] constexpr auto begin() const noexcept -> Entry* { return _data; }
	[[nodiscard]] constexpr auto end() const noexcept -> Entry* { return _data + _size; }
	[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _size; }
	[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _size == 0; }
};

// 多槽并行池的兄弟取消基类：单槽时 0 字节空类；多槽时仅在 upstream env 可停止时挂接 sibling token，
// 避免在 unstoppable_token（如 sync_wait）下向 ignore_all_values 暴露不在其 variant 中的 set_stopped_t。
template <bool MultiSlot>
struct pool_sibling_stop
{
	template <class SeqRcvrEnv>
	using next_env_type = SeqRcvrEnv;

	constexpr static auto cancel_siblings() noexcept -> void {}

	template <class SeqRcvrEnv>
	[[nodiscard]] constexpr static auto make_next_env(SeqRcvrEnv const& env) noexcept -> SeqRcvrEnv
	{
		return env;
	}
};

template <>
struct pool_sibling_stop<true>
{
	::stdexec::inplace_stop_source _sibling_stop{};

	template <class SeqRcvrEnv>
	struct combined_env
	{
		SeqRcvrEnv _upstream;
		::stdexec::inplace_stop_token _sibling_token;

		[[nodiscard]] constexpr auto query(::stdexec::get_stop_token_t) const noexcept
			-> ::stdexec::inplace_stop_token
		{
			return _sibling_token;
		}

		template <class Query, class... Args>
			requires (!::std::same_as<::std::remove_cvref_t<Query>, ::stdexec::get_stop_token_t>)
				&& requires(SeqRcvrEnv const& e, Query q, Args&&... args) {
					e.query(q, ::std::forward<Args>(args)...);
				}
		[[nodiscard]] constexpr auto query(Query q, Args&&... args) const noexcept -> decltype(auto)
		{
			return _upstream.query(q, ::std::forward<Args>(args)...);
		}
	};

	template <class SeqRcvrEnv>
	using next_env_type = ::std::conditional_t<
		::stdexec::unstoppable_token<::stdexec::stop_token_of_t<SeqRcvrEnv>>,
		SeqRcvrEnv,
		combined_env<SeqRcvrEnv>>;

	auto cancel_siblings() noexcept -> void
	{
		_sibling_stop.request_stop();
	}

	template <class SeqRcvrEnv>
	[[nodiscard]] constexpr auto make_next_env(SeqRcvrEnv const& env) const noexcept
		-> next_env_type<SeqRcvrEnv>
	{
		if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<SeqRcvrEnv>>)
			return env;
		else
			return combined_env<SeqRcvrEnv>{ env, _sibling_stop.get_token() };
	}
};

namespace slot
{
	// 3a 栈直通策略：不驻留任何 NextOp（0 字节），与驻留池走完全相同的 slot_pool 路径。
	struct inline_stack
	{
		static constexpr bool is_single = true;

		template <class SeqRcvrEnv>
		using next_env_type = SeqRcvrEnv;

		template <class NextOp, class DrvSlotState, class BpSlotState>
		struct pool
		{
			using token_type = empty_t;

			NAGISA_SEQ_NO_UNIQUE_ADDRESS DrvSlotState _drv{};

			constexpr pool() noexcept = default;

			[[nodiscard]] constexpr static auto try_acquire() noexcept -> always_acquired { return {}; }
			constexpr static auto release(token_type) noexcept -> void {}
			[[nodiscard]] constexpr static auto has_active() noexcept -> bool { return false; }

			template <class NextSender, class NextRcvr>
			static auto start(token_type, NextSender&& snd, NextRcvr&& rcvr) -> void
			{
				auto op = ::stdexec::connect(::std::forward<NextSender>(snd), ::std::forward<NextRcvr>(rcvr));
				::stdexec::start(op);
			}

			constexpr static auto destroy(token_type) noexcept -> void {}
			[[nodiscard]] constexpr auto driver_state(token_type) noexcept -> DrvSlotState& { return _drv; }
			constexpr static auto cancel_siblings() noexcept -> void {}

			template <class SeqRcvrEnv>
			[[nodiscard]] constexpr static auto make_next_env(SeqRcvrEnv const& env) noexcept -> SeqRcvrEnv
			{
				return env;
			}
		};

		template <class NextOp, class DrvSlotState, class BpSlotState>
		[[nodiscard]] constexpr auto make_pool() const noexcept -> pool<NextOp, DrvSlotState, BpSlotState>
		{
			return pool<NextOp, DrvSlotState, BpSlotState>{};
		}
	};

	// 单槽串行策略：无链表指针，直接复用 manual_lifetime<NextOp> + bool。
	struct single_slot
	{
		static constexpr bool is_single = true;

		template <class SeqRcvrEnv>
		using next_env_type = SeqRcvrEnv;

		template <class NextOp, class DrvSlotState, class BpSlotState>
		struct pool
		{
			using token_type = empty_t;

			struct entry
			{
				manual_lifetime<NextOp> op{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS DrvSlotState drv{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS BpSlotState bp{};
			};

			entry _entry{};
			bool _active{ false };

			constexpr pool() noexcept = default;

			[[nodiscard]] constexpr auto try_acquire() noexcept -> maybe_acquired<token_type>
			{
				if (_active)
					return { false, {} };
				_active = true;
				return { true, {} };
			}

			constexpr auto release(token_type) noexcept -> void { _active = false; }
			[[nodiscard]] constexpr auto has_active() const noexcept -> bool { return _active; }

			template <class NextSender, class NextRcvr>
			auto start(token_type, NextSender&& snd, NextRcvr&& rcvr) -> void
			{
				auto& ref = _entry.op.construct_from([&]() {
					return ::stdexec::connect(::std::forward<NextSender>(snd), ::std::forward<NextRcvr>(rcvr));
				});
				::stdexec::start(ref);
			}

			auto destroy(token_type) noexcept -> void { _entry.op.destroy(); }

			[[nodiscard]] constexpr auto driver_state(token_type) noexcept -> DrvSlotState& { return _entry.drv; }
			[[nodiscard]] constexpr auto bp_state(token_type) noexcept -> BpSlotState& { return _entry.bp; }
			[[nodiscard]] constexpr auto slots() noexcept -> slot_span<entry> { return { ::std::addressof(_entry), 1 }; }
			[[nodiscard]] constexpr static auto capacity() noexcept -> ::std::size_t { return 1; }
			[[nodiscard]] constexpr static auto token_of(entry&) noexcept -> token_type { return {}; }
			constexpr static auto cancel_siblings() noexcept -> void {}

			template <class SeqRcvrEnv>
			[[nodiscard]] constexpr static auto make_next_env(SeqRcvrEnv const& env) noexcept -> SeqRcvrEnv
			{
				return env;
			}
		};

		template <class NextOp, class DrvSlotState, class BpSlotState>
		[[nodiscard]] constexpr auto make_pool() const noexcept -> pool<NextOp, DrvSlotState, BpSlotState>
		{
			return pool<NextOp, DrvSlotState, BpSlotState>{};
		}
	};

	// 固定 N 槽并行策略：链表指针 prev/next 完全私有封装在内部 entry 中。
	template <::std::size_t N>
	struct fixed_slots
	{
		static_assert(N >= 1, "fixed_slots 槽位数量必须至少为 1");

		static constexpr bool is_single = (N == 1);

		template <class SeqRcvrEnv>
		using next_env_type = typename pool_sibling_stop<(N > 1)>::template next_env_type<SeqRcvrEnv>;

		template <class NextOp, class DrvSlotState, class BpSlotState>
		struct pool : pool_sibling_stop<(N > 1)>
		{
			using token_type = void*;

			struct entry
			{
				entry* prev{ nullptr };
				entry* next{ nullptr };
				manual_lifetime<NextOp> op{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS DrvSlotState drv{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS BpSlotState bp{};
			};

			::std::array<entry, N> _entries{};
			::NAGISA_NS::dsal::intrusive_list<entry> _free_list{};
			::std::size_t _active_count{ 0 };
			bool _initialized{ false };

			constexpr pool() noexcept = default;

			constexpr auto ensure_init() noexcept -> void
			{
				if (_initialized)
					return;
				_initialized = true;
				for (auto& e : _entries)
					_free_list.push_back(::std::addressof(e));
			}

			[[nodiscard]] auto try_acquire() noexcept -> maybe_acquired<token_type>
			{
				ensure_init();
				if (_free_list.empty())
					return { false, nullptr };
				auto* e = _free_list.pop_front();
				++_active_count;
				return { true, static_cast<void*>(e) };
			}

			auto release(token_type tok) noexcept -> void
			{
				_free_list.push_back(static_cast<entry*>(tok));
				--_active_count;
			}

			[[nodiscard]] constexpr auto has_active() const noexcept -> bool { return _active_count != 0; }

			template <class NextSender, class NextRcvr>
			auto start(token_type tok, NextSender&& snd, NextRcvr&& rcvr) -> void
			{
				auto* e = static_cast<entry*>(tok);
				auto& ref = e->op.construct_from([&]() {
					return ::stdexec::connect(::std::forward<NextSender>(snd), ::std::forward<NextRcvr>(rcvr));
				});
				::stdexec::start(ref);
			}

			auto destroy(token_type tok) noexcept -> void { static_cast<entry*>(tok)->op.destroy(); }

			[[nodiscard]] constexpr auto driver_state(token_type tok) noexcept -> DrvSlotState&
			{
				return static_cast<entry*>(tok)->drv;
			}

			[[nodiscard]] constexpr auto bp_state(token_type tok) noexcept -> BpSlotState&
			{
				return static_cast<entry*>(tok)->bp;
			}

			[[nodiscard]] constexpr auto slots() noexcept -> slot_span<entry> { return { _entries.data(), N }; }
			[[nodiscard]] constexpr auto capacity() const noexcept -> ::std::size_t { return N; }
			[[nodiscard]] constexpr static auto token_of(entry& e) noexcept -> token_type
			{
				return static_cast<void*>(::std::addressof(e));
			}
		};

		template <class NextOp, class DrvSlotState, class BpSlotState>
		[[nodiscard]] constexpr auto make_pool() const noexcept -> pool<NextOp, DrvSlotState, BpSlotState>
		{
			return pool<NextOp, DrvSlotState, BpSlotState>{};
		}
	};

	// 外部预分配静态池策略：像 Allocator 一样直接持有外部字节区间，无需额外的 config_type。
	struct external_slots
	{
		static constexpr bool is_single = false;

		template <class SeqRcvrEnv>
		using next_env_type = typename pool_sibling_stop<true>::template next_env_type<SeqRcvrEnv>;

		::std::byte* _data{ nullptr };
		::std::size_t _bytes{ 0 };
		::std::size_t _max_slots{ 0 };

		constexpr external_slots() noexcept = default;

		template <::std::size_t N>
		constexpr explicit external_slots(
			::std::array<::std::byte, N>& buf,
			::std::size_t max_slot_count = 0) noexcept
			: _data{ buf.data() }
			, _bytes{ N }
			, _max_slots{ max_slot_count }
		{}

		constexpr external_slots(
			::std::byte* ptr,
			::std::size_t byte_count,
			::std::size_t max_slot_count = 0) noexcept
			: _data{ ptr }
			, _bytes{ byte_count }
			, _max_slots{ max_slot_count }
		{}

		template <class NextOp, class DrvSlotState, class BpSlotState>
		struct pool : pool_sibling_stop<true>
		{
			using token_type = void*;

			struct entry
			{
				entry* prev{ nullptr };
				entry* next{ nullptr };
				manual_lifetime<NextOp> op{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS DrvSlotState drv{};
				NAGISA_SEQ_NO_UNIQUE_ADDRESS BpSlotState bp{};
			};

			entry* _data{ nullptr };
			::std::size_t _count{ 0 };
			::NAGISA_NS::dsal::intrusive_list<entry> _free_list{};
			::std::size_t _active_count{ 0 };

			explicit pool(::std::byte* ptr, ::std::size_t bytes, ::std::size_t max_slots) noexcept
			{
				if (ptr == nullptr || bytes == 0)
					return;
				auto const addr = reinterpret_cast<::std::uintptr_t>(ptr);
				auto const align = alignof(entry);
				auto const aligned = (addr + align - 1u) & ~(static_cast<::std::uintptr_t>(align) - 1u);
				auto const offset = static_cast<::std::size_t>(aligned - addr);
				if (offset >= bytes)
					return;
				auto count = (bytes - offset) / sizeof(entry);
				if (max_slots != 0 && count > max_slots)
					count = max_slots;
				if (count == 0)
					return;
				_data = reinterpret_cast<entry*>(ptr + offset);
				_count = count;
				for (::std::size_t i = 0; i < _count; ++i)
				{
					auto* e = ::new (static_cast<void*>(_data + i)) entry{};
					_free_list.push_back(e);
				}
			}

			pool(pool const&) = delete;
			auto operator=(pool const&) -> pool& = delete;

			~pool() noexcept
			{
				for (::std::size_t i = 0; i < _count; ++i)
					(_data + i)->~entry();
			}

			[[nodiscard]] auto try_acquire() noexcept -> maybe_acquired<token_type>
			{
				if (_free_list.empty())
					return { false, nullptr };
				auto* e = _free_list.pop_front();
				++_active_count;
				return { true, static_cast<void*>(e) };
			}

			auto release(token_type tok) noexcept -> void
			{
				_free_list.push_back(static_cast<entry*>(tok));
				--_active_count;
			}

			[[nodiscard]] constexpr auto has_active() const noexcept -> bool { return _active_count != 0; }

			template <class NextSender, class NextRcvr>
			auto start(token_type tok, NextSender&& snd, NextRcvr&& rcvr) -> void
			{
				auto* e = static_cast<entry*>(tok);
				auto& ref = e->op.construct_from([&]() {
					return ::stdexec::connect(::std::forward<NextSender>(snd), ::std::forward<NextRcvr>(rcvr));
				});
				::stdexec::start(ref);
			}

			auto destroy(token_type tok) noexcept -> void { static_cast<entry*>(tok)->op.destroy(); }

			[[nodiscard]] constexpr auto driver_state(token_type tok) noexcept -> DrvSlotState&
			{
				return static_cast<entry*>(tok)->drv;
			}

			[[nodiscard]] constexpr auto bp_state(token_type tok) noexcept -> BpSlotState&
			{
				return static_cast<entry*>(tok)->bp;
			}

			[[nodiscard]] constexpr auto slots() noexcept -> slot_span<entry> { return { _data, _count }; }
			[[nodiscard]] constexpr auto capacity() const noexcept -> ::std::size_t { return _count; }
			[[nodiscard]] constexpr static auto token_of(entry& e) noexcept -> token_type
			{
				return static_cast<void*>(::std::addressof(e));
			}
		};

		template <class NextOp, class DrvSlotState, class BpSlotState>
		[[nodiscard]] constexpr auto make_pool() const noexcept -> pool<NextOp, DrvSlotState, BpSlotState>
		{
			return pool<NextOp, DrvSlotState, BpSlotState>{ _data, _bytes, _max_slots };
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

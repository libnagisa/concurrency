#pragma once

#include "./common.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace recursion
{
	// 直接驱动：0 字节、0 原子、0 循环。
	// 直接使用标准 ::stdexec::set_value_t / ::stdexec::set_stopped_t 完成标签。
	struct direct
	{
		using slot_state_type = empty_t;

		template <class Token, class Lane, class... Args>
		auto launch(Token tok, Lane const& lane, bool, Args&&... args) const -> void
		{
			lane.start(tok, ::std::forward<Args>(args)...);
		}

		template <class Token, class Lane, class Tag>
			requires (::std::same_as<Tag, ::stdexec::set_value_t> || ::std::same_as<Tag, ::stdexec::set_stopped_t>)
		auto finish(Token tok, Lane const& lane, Tag tag) const noexcept -> void
		{
			auto next = lane.advance(tok, tag, /*from_callback=*/false);
			if constexpr (!::std::same_as<decltype(next), no_next_item>)
			{
				if (next)
					::std::move(next).start_on(tok, lane);
			}
		}
	};

	// 每槽独立无锁跳板循环：仅在每个槽位内增加 1 字节原子状态。
	// 同时消除同步完成递归爆栈（无需 thread_local，ISR 安全）与跨线程提前析构 op_state 的 UAF。
	struct trampoline_loop
	{
		static constexpr ::std::uint8_t state_idle         = 0;
		static constexpr ::std::uint8_t state_launching    = 1; // start() 尚未返回；期间到达的 finish() 仅写回结果并退出。
		static constexpr ::std::uint8_t state_running      = 2; // start() 已返回，等待异步 finish()。
		static constexpr ::std::uint8_t state_done_value   = 3; // start() 返回前完成：set_value。
		static constexpr ::std::uint8_t state_done_stopped = 4; // start() 返回前完成：set_stopped。

		struct slot_state_type
		{
			::std::atomic<::std::uint8_t> state{ state_idle };
		};

		template <class Token, class Lane, class... Args>
		auto launch(Token tok, Lane const& lane, bool from_callback, Args&&... args) const -> void
		{
			auto& st = lane.driver_state(tok).state;
			st.store(state_launching, ::std::memory_order_relaxed);
			lane.start(tok, ::std::forward<Args>(args)...);
			auto expected = state_launching;
			if (!st.compare_exchange_strong(
					expected,
					state_running,
					::std::memory_order_acq_rel,
					::std::memory_order_acquire))
			{
				drive_loop(tok, lane, from_callback, expected == state_done_value);
			}
		}

		template <class Token, class Lane, class Tag>
			requires (::std::same_as<Tag, ::stdexec::set_value_t> || ::std::same_as<Tag, ::stdexec::set_stopped_t>)
		auto finish(Token tok, Lane const& lane, Tag) const noexcept -> void
		{
			constexpr bool is_value = ::std::same_as<Tag, ::stdexec::set_value_t>;
			constexpr auto done_st = is_value ? state_done_value : state_done_stopped;
			// release 确保 pool.destroy(tok) 先行发生，被外层 launch 的 CAS acquire 观察到。
			if (lane.driver_state(tok).state.exchange(done_st, ::std::memory_order_acq_rel) == state_launching)
				return;
			drive_loop(tok, lane, /*from_callback=*/false, is_value);
		}

	private:
		template <class Token, class Lane>
		static auto drive_loop(Token tok, Lane const& lane, bool from_callback, bool is_value) noexcept -> void
		{
			while (true)
			{
				auto next = is_value
					? lane.advance(tok, ::stdexec::set_value, from_callback)
					: lane.advance(tok, ::stdexec::set_stopped, from_callback);
				if constexpr (::std::same_as<decltype(next), no_next_item>)
				{
					return;
				}
				else
				{
					// advance 返回空后 op_state 可能已被终结销毁，绝不再访问任何状态。
					if (!next)
						return;
					auto& st = lane.driver_state(tok).state;
					st.store(state_launching, ::std::memory_order_relaxed);
					::std::move(next).start_on(tok, lane);
					auto expected = state_launching;
					if (st.compare_exchange_strong(
							expected,
							state_running,
							::std::memory_order_acq_rel,
							::std::memory_order_acquire))
					{
						return;
					}
					is_value = (expected == state_done_value);
				}
			}
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

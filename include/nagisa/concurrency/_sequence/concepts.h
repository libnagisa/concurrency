#pragma once

#include "./common.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// ============================================================================
// 一、内层运行时对象与辅助策略的严格 C++26 Concept（零公共枚举）
// ============================================================================

// 反注册句柄唯一约定（成员函数 .unregister()，严禁兼容 h() 造成语义分叉）。
template <class H>
concept sync_unregister_handle = requires(H& h)
{
	{ h.unregister() } -> ::std::same_as<void>;
};

template <class H>
concept async_unregister_handle = requires(H& h)
{
	{ h.unregister() } -> ::stdexec::sender;
};

template <class H>
concept valid_sync_reg_result = ::std::is_void_v<H> || sync_unregister_handle<H>;

// 溢出淘汰策略：取代焊死的 overflow 枚举，用户可自由扩展第 3 种淘汰规则。
template <class P, class Queue, class... Args>
concept overflow_policy = requires(Queue& q, Args&&... args)
{
	{ P::push(q, ::std::forward<Args>(args)...) } -> ::std::convertible_to<bool>;
};

// 卸载条件策略：取代焊死的 offload_when 枚举。
template <class P>
concept offload_condition = requires(bool from_cb)
{
	{ P::should_offload(from_cb) } noexcept -> ::std::same_as<bool>;
};

// 槽位申请结果：可布尔判定是否申请成功，并提供对应的 token_type。
template <class R, class Token>
concept slot_acquire_result = requires(R const r)
{
	{ static_cast<bool>(r) } noexcept;
	{ r.token() } noexcept -> ::std::same_as<Token>;
};

// 槽位池运行态概念。
template <class Pool, class NextSender, class NextRcvr, class DrvSlotState>
concept slot_pool = requires(Pool& pool, typename Pool::token_type tok, NextSender&& snd, NextRcvr&& rcvr)
{
	typename Pool::token_type;
	{ pool.try_acquire() } noexcept -> slot_acquire_result<typename Pool::token_type>;
	{ pool.release(tok) } noexcept;
	{ pool.has_active() } noexcept -> ::std::same_as<bool>;
	pool.start(tok, ::std::forward<NextSender>(snd), ::std::forward<NextRcvr>(rcvr));
	{ pool.destroy(tok) } noexcept;
	{ pool.driver_state(tok) } noexcept -> ::std::same_as<DrvSlotState&>;
	{ pool.cancel_siblings() } noexcept;
};

// 可遍历槽位区间（供无锁多槽背压策略直接遍历槽位状态）。
template <class Pool>
concept range_slot_pool = requires(Pool& pool)
{
	{ pool.slots() } -> ::std::ranges::forward_range;
};

// 续发项：由 controller::complete() 返回，支持将缓冲参数无损展开回原始 Args...。
template <class Item, class Token, class Lane>
concept next_item = requires(Item&& item, Token tok, Lane const& lane)
{
	{ static_cast<bool>(item) } noexcept;
	::std::move(item).start_on(tok, lane);
};

// 骨架传给 Driver 的按值槽位句柄：直接复用 stdexec 完成标签 set_value_t / set_stopped_t。
template <class Lane, class Token, class DrvSlotState, class... Args>
concept lane_handle = requires(
	Lane const& lane,
	Token tok,
	bool from_cb,
	Args&&... args)
{
	{ lane.driver_state(tok) } noexcept -> ::std::same_as<DrvSlotState&>;
	lane.start(tok, ::std::forward<Args>(args)...);
	{ lane.advance(tok, ::stdexec::set_value, from_cb) } noexcept -> next_item<Token, Lane>;
	{ lane.advance(tok, ::stdexec::set_stopped, from_cb) } noexcept -> next_item<Token, Lane>;
};

// 递归驱动接口：仅 launch 与 finish（按 stdexec 完成标签分派）。
template <class Driver, class Token, class Lane, class... Args>
concept recursion_driver = requires(
	Driver& drv,
	Token tok,
	Lane const& lane,
	bool from_cb,
	Args&&... args)
{
	drv.launch(tok, lane, from_cb, ::std::forward<Args>(args)...);
	{ drv.finish(tok, lane, ::stdexec::set_value) } noexcept;
	{ drv.finish(tok, lane, ::stdexec::set_stopped) } noexcept;
};

// controller::complete() 返回的结果对象。
template <class Res, class Token, class Lane>
concept complete_outcome = requires(Res& res)
{
	{ res.next } -> next_item<Token, Lane>;
	{ res.became_quiescent } -> ::std::convertible_to<bool>;
};

// 背压控制器运行态概念：submit 返回类型完全自由（void / bool / 自定义类型均可）。
template <class Controller, class Pool, class Driver, class Lane, class... Args>
concept backpressure_controller = requires(
	Controller& ctrl,
	Pool& pool,
	Driver const& drv,
	Lane const& lane,
	typename Pool::token_type tok,
	bool allow_drain,
	bool discard,
	Args&&... args)
{
	ctrl.submit(pool, drv, lane, ::std::forward<Args>(args)...);
	ctrl.complete(pool, tok, allow_drain);
	{ ctrl.close(pool, discard) } noexcept -> ::std::same_as<bool>;
};

// 骨架传给 LifecyclePolicy 的按值终结句柄。
template <class Handle>
concept terminal_handle = requires(Handle const& h)
{
	{ h.unregister() } noexcept;
	{ h.emit_terminal() } noexcept;
};

// 生命周期状态运行态概念：直接接收原始事件，内部如何合并优先级由各策略自治。
template <class State, class TermHandle, class SeqRcvr>
concept lifecycle_state = requires(
	State& st,
	TermHandle const& h,
	SeqRcvr& rcvr,
	bool from_cb)
{
	{ st.begin_register() } noexcept;
	{ st.end_register(h) } noexcept;
	{ st.on_eof() } noexcept -> ::std::same_as<bool>;
	{ st.on_downstream_break() } noexcept -> ::std::same_as<bool>;
	{ st.on_stop_requested() } noexcept -> ::std::same_as<bool>;
	{ st.allow_drain() } noexcept -> ::std::same_as<bool>;
	{ st.on_close_requested(h, from_cb) } noexcept;
	{ st.on_quiescent(h, from_cb) } noexcept;
	{ st.emit_terminal(rcvr) } noexcept;
};

// ============================================================================
// 二、外层 4 个 Policy 本身的 C++26 Concept（直接约束 sender 与工厂模板参数）
// ============================================================================

namespace concept_archetypes
{
	struct slot_policy_probe
	{
		static constexpr bool is_single = true;
	};

	template <class BpSlotState>
	struct pool_probe
	{
		using token_type = empty_t;
		struct acquire_res
		{
			[[nodiscard]] constexpr explicit operator bool() const noexcept { return true; }
			[[nodiscard]] constexpr static auto token() noexcept -> empty_t { return {}; }
		};
		struct entry
		{
			NAGISA_SEQ_NO_UNIQUE_ADDRESS BpSlotState bp{};
		};
		entry _e{};
		[[nodiscard]] constexpr static auto try_acquire() noexcept -> acquire_res { return {}; }
		constexpr static auto release(token_type) noexcept -> void {}
		[[nodiscard]] constexpr static auto has_active() noexcept -> bool { return false; }
		[[nodiscard]] constexpr auto bp_state(token_type) noexcept -> BpSlotState& { return _e.bp; }
		[[nodiscard]] constexpr auto slots() noexcept -> entry* { return &_e; }
		[[nodiscard]] constexpr static auto capacity() noexcept -> ::std::size_t { return 1; }
		[[nodiscard]] constexpr static auto token_of(entry&) noexcept -> token_type { return {}; }
	};

	template <class DrvSlotState>
	struct lane_probe
	{
		DrvSlotState* _st;
		[[nodiscard]] auto driver_state(empty_t) const noexcept -> DrvSlotState& { return *_st; }
		template <class... Args>
		auto start(empty_t, Args&&...) const -> void {}
		auto advance(empty_t, ::stdexec::set_value_t, bool) const noexcept -> no_next_item { return {}; }
		auto advance(empty_t, ::stdexec::set_stopped_t, bool) const noexcept -> no_next_item { return {}; }
	};

	struct term_handle_probe
	{
		auto unregister() const noexcept -> void {}
		auto emit_terminal() const noexcept -> void {}
	};

	struct async_reg_handle_probe
	{
		auto unregister() -> decltype(::stdexec::just()) { return ::stdexec::just(); }
	};
}

// 定制点 1：SlotPolicy 本身（按值存储在 sender 中）。
template <class P>
concept slot_policy =
	::std::move_constructible<P>
	&& requires(P const& p)
	{
		typename P::template next_env_type<::stdexec::env<>>;
		{ P::is_single } -> ::std::convertible_to<bool>;
		{ p.template make_pool<empty_t, empty_t, empty_t>() };
		typename decltype(p.template make_pool<empty_t, empty_t, empty_t>())::token_type;
	};

// 定制点 2：BackpressurePolicy 本身（按值存储在 sender 中，负责生成 controller）。
template <class P>
concept backpressure_policy =
	::std::move_constructible<P>
	&& requires(P const& p)
	{
		typename P::slot_state_type;
		{ p.template make_controller<
			::std::tuple<int>,
			concept_archetypes::slot_policy_probe,
			concept_archetypes::pool_probe<typename P::slot_state_type>>() };
	};

// 定制点 3：RecursionPolicy 本身（直接内嵌在 op_state 中，满足 recursion_driver）。
template <class P>
concept recursion_policy =
	::std::move_constructible<P>
	&& requires
	{
		typename P::slot_state_type;
	}
	&& recursion_driver<
		P,
		empty_t,
		concept_archetypes::lane_probe<typename P::slot_state_type>,
		int>;

// 定制点 4：LifecyclePolicy 本身（按值存储在 sender 中，负责生成 state）。
template <class P>
concept lifecycle_policy =
	::std::move_constructible<P>
	&& requires(P const& p)
	{
		typename P::error_list;
		{ P::has_handle } -> ::std::convertible_to<bool>;
	}
	&& (
		requires(P const& p) { p.template make_state<concept_archetypes::term_handle_probe, void>(); }
		|| requires(P const& p) { p.template make_state<concept_archetypes::term_handle_probe, concept_archetypes::async_reg_handle_probe>(); }
	);

NAGISA_BUILD_LIB_DETAIL_END

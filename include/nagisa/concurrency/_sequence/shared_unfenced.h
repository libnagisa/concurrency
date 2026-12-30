#pragma once

// 可选扩展：无围栏注销的引用计数控制块策略（unregister_mode::shared_unfenced）
// 适用于外部回调 API 无法提供同步或异步注销围栏的宿主场景：
// 将锁资源与 detached 解绑标志放入堆上 std::shared_ptr 控制块中，
// 即使 op_state 在终态发出后被立即销毁，迟到回调也能安全观察到 detached 并返回 closed。

#include <memory>

#include "./policies.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	namespace unregister_mode
	{
		// 无围栏引用计数注销策略（宿主环境，单次堆分配控制块）：
		// 用法：nc::unregister_mode::shared_unfenced{}
		struct shared_unfenced {};
	}

	template <>
	inline constexpr bool is_unregister_policy_v<unregister_mode::shared_unfenced> = true;

	// 特化 unregister_storage_traits：所有回调数据源（from_callback / from_blocking_callback /
	// from_inline_callback）自动复用此共享控制块实现，无需在核心头文件中编写 #if 或重复分支！
	template <class ResourcePolicy, class OpState>
	struct unregister_storage_traits<unregister_mode::shared_unfenced, ResourcePolicy, OpState>
	{
		static constexpr bool is_shared = true;
		using resource_type = typename ResourcePolicy::type;

		struct control_block : resource_member_box<ResourcePolicy>
		{
			OpState* op{ nullptr };
			bool detached{ false };

			explicit control_block(ResourcePolicy p, OpState* owner)
				noexcept(::std::is_nothrow_constructible_v<resource_member_box<ResourcePolicy>, ResourcePolicy&&>)
				: resource_member_box<ResourcePolicy>(::std::move(p))
				, op{ owner }
			{}
		};

		using handle_type = ::std::shared_ptr<control_block>;

		struct storage_type
		{
			::std::shared_ptr<control_block> cb;

			storage_type(ResourcePolicy p, OpState* owner)
				: cb(::std::make_shared<control_block>(::std::move(p), owner))
			{}

			[[nodiscard]] auto resource() noexcept -> resource_type& { return cb->resource; }
		};

		[[nodiscard]] static auto make_handle(storage_type& st, OpState*) noexcept -> handle_type
		{
			return st.cb;
		}

		// 在锁内将控制块与 op_state 彻底解绑；此后任何迟到回调均不会再触碰 op_state
		static auto detach_locked(storage_type& st) noexcept -> void
		{
			st.cb->detached = true;
			st.cb->op = nullptr;
		}

		// 通过共享控制块加锁访问 op_state：若已解绑则调用 on_detached()，绝不解引用悬垂指针
		template <class LockFn, class OnLive, class OnDetached>
		static auto lock_from_handle(
			handle_type const& h,
			LockFn&& lock_fn,
			OnLive&& on_live,
			OnDetached&& on_detached)
			noexcept(noexcept(lock_fn(h->resource, ::std::declval<void(*)() noexcept>()))
				&& ::std::is_nothrow_invocable_v<OnLive&, OpState&>
				&& ::std::is_nothrow_invocable_v<OnDetached&>) -> decltype(auto)
		{
			auto cb = h; // 在整个锁作用域期间固定控制块生命周期
			return lock_fn(cb->resource, [&]() noexcept(
				::std::is_nothrow_invocable_v<OnLive&, OpState&>
				&& ::std::is_nothrow_invocable_v<OnDetached&>) -> decltype(auto) {
				if (cb->detached || cb->op == nullptr)
					return on_detached();
				return on_live(*cb->op);
			});
		}

		// 返回一份局部 shared_ptr 副本，确保外部回调在整个函数执行期间固定住控制块
		using pin_guard = ::std::shared_ptr<control_block>;
		[[nodiscard]] static auto pin(handle_type const& h) noexcept -> pin_guard { return h; }
	};
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

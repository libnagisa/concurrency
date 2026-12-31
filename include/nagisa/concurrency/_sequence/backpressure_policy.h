#pragma once

#include "./common.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// ============================================================================
// 溢出淘汰策略（取代焊死的 overflow 枚举，用户可自由扩展自定义淘汰规则）
// ============================================================================
namespace queue_overflow
{
	struct drop_newest
	{
		template <class Queue, class... Args>
		[[nodiscard]] constexpr static auto push(Queue& q, Args&&... args)
			noexcept(noexcept(q.try_push(::std::forward<Args>(args)...))) -> bool
		{
			return q.try_push(::std::forward<Args>(args)...);
		}
	};

	struct drop_oldest
	{
		template <class Queue, class... Args>
		[[nodiscard]] constexpr static auto push(Queue& q, Args&&... args)
			noexcept(noexcept(q.push_overwrite(::std::forward<Args>(args)...))) -> bool
		{
			(void)q.push_overwrite(::std::forward<Args>(args)...);
			return true;
		}
	};
}

// ============================================================================
// 等待原语（纯 freestanding，返回 bool：true 表示正常交接/完成，false 表示因关闭退出）
// ============================================================================
namespace wait_policy
{
	struct spin
	{
		struct context {};

		struct node_state
		{
			::std::atomic<bool> done{ false };
		};

		static constexpr auto mark_done(node_state& ns) noexcept -> void
		{
			ns.done.store(true, ::std::memory_order_release);
		}

		template <class Mutex, class Node>
		static auto wait(context&, Mutex&, Node& node) noexcept -> bool
		{
			while (!node.wait_state.done.load(::std::memory_order_acquire))
			{}
			return !node.closed;
		}
	};

	// 纯 <atomic> 阻塞等待：把唤醒纪元放在 controller 内而非栈上 wait_node，消除锁外 notify 的 UAF。
	struct atomic_wait
	{
		struct context
		{
			::std::atomic<::std::uint64_t> epoch{ 0 };
		};

		struct node_state
		{
			bool done{ false };
		};

		static constexpr auto mark_done(node_state& ns) noexcept -> void
		{
			ns.done = true;
		}

		template <class Mutex, class Node>
		static auto wait(context& ctx, Mutex& mutex, Node& node) noexcept -> bool
		{
			while (true)
			{
				struct poll_result
				{
					bool done;
					bool closed;
					::std::uint64_t snap;
				};
				auto const res = call_in_critical_section(mutex, [&]() noexcept -> poll_result {
					return { node.wait_state.done, node.closed, ctx.epoch.load(::std::memory_order_relaxed) };
				});
				if (res.done)
					return !res.closed;
				ctx.epoch.wait(res.snap, ::std::memory_order_acquire);
			}
		}

		static auto bump_in_lock(context& ctx) noexcept -> void
		{
			ctx.epoch.fetch_add(1, ::std::memory_order_release);
		}

		static auto notify_outside_lock(context& ctx) noexcept -> void
		{
			ctx.epoch.notify_all();
		}
	};
}

template <class NextItem>
struct complete_result
{
	NAGISA_SEQ_NO_UNIQUE_ADDRESS NextItem next{};
	bool became_quiescent{ false };
};

// ============================================================================
// 定制点 2：BackpressurePolicy
// 各策略 submit() 自由定义自己的返回类型（void / bool / 自定义结果），绝不焊死在公共枚举里。
// ============================================================================
namespace backpressure
{
	// 3a 零同步直通：0 字节、无锁、无缓冲，submit() 返回 void。
	struct direct
	{
		using slot_state_type = empty_t;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> void
			{
				auto acq = pool.try_acquire();
				if (acq)
					driver.launch(acq.token(), lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
			}

			[[nodiscard]] constexpr auto complete(Pool& pool, token_type tok, bool) noexcept
				-> complete_result<no_next_item>
			{
				pool.release(tok);
				return { no_next_item{}, false };
			}

			[[nodiscard]] constexpr auto close(Pool&, bool) noexcept -> bool
			{
				return true;
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};

	// 无锁忙时丢弃：无需任何 Mutex；submit() 返回是否成功发射（bool）。
	struct drop_when_busy
	{
		struct slot_state_type
		{
			::std::atomic<bool> busy{ false };
		};

		template <class StoredTuple, class SlotPolicy, class Pool, bool IsSingle = SlotPolicy::is_single>
		struct controller;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller<StoredTuple, SlotPolicy, Pool, true>
		{
			using token_type = typename Pool::token_type;

			static constexpr ::std::uint8_t bit_active    = 1u << 0;
			static constexpr ::std::uint8_t bit_closed    = 1u << 1;
			static constexpr ::std::uint8_t bit_quiescent = 1u << 2;

			::std::atomic<::std::uint8_t> _state{ 0 };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool&, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					if (st & (bit_closed | bit_active))
						return false;
					if (_state.compare_exchange_weak(
							st,
							static_cast<::std::uint8_t>(st | bit_active),
							::std::memory_order_acq_rel,
							::std::memory_order_acquire))
					{
						driver.launch(token_type{}, lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
						return true;
					}
				}
			}

			[[nodiscard]] auto complete(Pool&, token_type, bool) noexcept -> complete_result<no_next_item>
			{
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					bool const become_q = (st & bit_closed) && !(st & bit_quiescent);
					auto next = static_cast<::std::uint8_t>(st & ~bit_active);
					if (become_q)
						next = static_cast<::std::uint8_t>(next | bit_quiescent);
					if (_state.compare_exchange_weak(
							st, next, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
					{
						return { no_next_item{}, become_q };
					}
				}
			}

			[[nodiscard]] auto close(Pool&, bool) noexcept -> bool
			{
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					bool const become_q = !(st & bit_active) && !(st & bit_quiescent);
					auto next = static_cast<::std::uint8_t>(st | bit_closed);
					if (become_q)
						next = static_cast<::std::uint8_t>(next | bit_quiescent);
					if (_state.compare_exchange_weak(
							st, next, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
					{
						return become_q;
					}
				}
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller<StoredTuple, SlotPolicy, Pool, false>
		{
			using token_type = typename Pool::token_type;

			static constexpr ::std::size_t bit_closed    = ::std::size_t{ 1 } << (sizeof(::std::size_t) * 8u - 1u);
			static constexpr ::std::size_t bit_quiescent = ::std::size_t{ 1 } << (sizeof(::std::size_t) * 8u - 2u);
			static constexpr ::std::size_t count_mask    = bit_quiescent - 1u;

			::std::atomic<::std::size_t> _state{ 0 };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				auto const cap = pool.capacity();
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					if ((st & bit_closed) || (st & count_mask) >= cap)
						return false;
					if (_state.compare_exchange_weak(
							st, st + 1u, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
						break;
				}
				token_type tok{};
				bool found = false;
				while (!found)
				{
					for (auto& entry : pool.slots())
					{
						if (!entry.bp.busy.exchange(true, ::std::memory_order_acq_rel))
						{
							tok = Pool::token_of(entry);
							found = true;
							break;
						}
					}
				}
				driver.launch(tok, lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
				return true;
			}

			[[nodiscard]] auto complete(Pool& pool, token_type tok, bool) noexcept -> complete_result<no_next_item>
			{
				pool.bp_state(tok).busy.store(false, ::std::memory_order_release);
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					auto const next_count = (st & count_mask) - 1u;
					bool const become_q = (next_count == 0u) && (st & bit_closed) && !(st & bit_quiescent);
					auto next = (st & ~count_mask) | next_count;
					if (become_q)
						next |= bit_quiescent;
					if (_state.compare_exchange_weak(
							st, next, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
					{
						return { no_next_item{}, become_q };
					}
				}
			}

			[[nodiscard]] auto close(Pool&, bool) noexcept -> bool
			{
				auto st = _state.load(::std::memory_order_acquire);
				while (true)
				{
					bool const become_q = ((st & count_mask) == 0u) && !(st & bit_quiescent);
					auto next = st | bit_closed;
					if (become_q)
						next |= bit_quiescent;
					if (_state.compare_exchange_weak(
							st, next, ::std::memory_order_acq_rel, ::std::memory_order_acquire))
					{
						return become_q;
					}
				}
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};

	// 最新值覆写：保留 1 份缓冲项，槽满时覆盖旧值；submit() 返回是否被接收（未关闭为 true）。
	template <class Mutex = null_mutex>
	struct latest
	{
		using slot_state_type = empty_t;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;
			using stored_tuple = StoredTuple;
			using next_item_t = tuple_next_item<stored_tuple>;

			NAGISA_SEQ_NO_UNIQUE_ADDRESS Mutex _mutex{};
			::std::optional<stored_tuple> _pending{};
			bool _closed{ false };
			bool _quiescent_emitted{ false };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				struct decision
				{
					bool claimed{ false };
					NAGISA_SEQ_NO_UNIQUE_ADDRESS token_type tok{};
					bool accepted{ false };
				};
				auto const d = call_in_critical_section(_mutex, [&]() -> decision {
					if (_closed)
						return { false, {}, false };
					if (auto acq = pool.try_acquire())
						return { true, acq.token(), true };
					_pending.emplace(::std::forward<Args>(args)...);
					return { false, {}, true };
				});
				if (d.claimed)
					driver.launch(d.tok, lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
				return d.accepted;
			}

			[[nodiscard]] auto complete(Pool& pool, token_type tok, bool allow_drain) noexcept
				-> complete_result<next_item_t>
			{
				return call_in_critical_section(_mutex, [&]() noexcept -> complete_result<next_item_t> {
					if (allow_drain && _pending.has_value())
					{
						next_item_t out{};
						out._value.emplace(::std::move(*_pending));
						_pending.reset();
						return { ::std::move(out), false };
					}
					pool.release(tok);
					bool const become_q = _closed && !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return { next_item_t{}, become_q };
				});
			}

			[[nodiscard]] auto close(Pool& pool, bool discard_pending) noexcept -> bool
			{
				return call_in_critical_section(_mutex, [&]() noexcept -> bool {
					_closed = true;
					if (discard_pending)
						_pending.reset();
					bool const become_q = !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return become_q;
				});
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};

	// 固定容量 FIFO 环形队列：溢出淘汰行为由独立的 OverflowPolicy 策略类型定制，零枚举硬编码。
	template <::std::size_t Capacity, class Mutex = null_mutex, class OverflowPolicy = queue_overflow::drop_newest>
	struct bounded_fifo
	{
		static_assert(Capacity >= 1, "bounded_fifo 容量必须至少为 1");

		using slot_state_type = empty_t;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;
			using stored_tuple = StoredTuple;
			using next_item_t = tuple_next_item<stored_tuple>;

			NAGISA_SEQ_NO_UNIQUE_ADDRESS Mutex _mutex{};
			fixed_ring_buffer<stored_tuple, Capacity> _queue{};
			bool _closed{ false };
			bool _quiescent_emitted{ false };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				struct decision
				{
					bool claimed{ false };
					NAGISA_SEQ_NO_UNIQUE_ADDRESS token_type tok{};
					bool accepted{ false };
				};
				auto const d = call_in_critical_section(_mutex, [&]() -> decision {
					if (_closed)
						return { false, {}, false };
					if (auto acq = pool.try_acquire())
						return { true, acq.token(), true };
					bool const accepted = static_cast<bool>(OverflowPolicy::push(_queue, ::std::forward<Args>(args)...));
					return { false, {}, accepted };
				});
				if (d.claimed)
					driver.launch(d.tok, lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
				return d.accepted;
			}

			[[nodiscard]] auto complete(Pool& pool, token_type tok, bool allow_drain) noexcept
				-> complete_result<next_item_t>
			{
				return call_in_critical_section(_mutex, [&]() noexcept -> complete_result<next_item_t> {
					if (allow_drain && !_queue.empty())
					{
						next_item_t out{};
						out._value.emplace(_queue.pop());
						return { ::std::move(out), false };
					}
					pool.release(tok);
					bool const become_q = _closed && !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return { next_item_t{}, become_q };
				});
			}

			[[nodiscard]] auto close(Pool& pool, bool discard_pending) noexcept -> bool
			{
				return call_in_critical_section(_mutex, [&]() noexcept -> bool {
					_closed = true;
					if (discard_pending)
						_queue.clear();
					bool const become_q = !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return become_q;
				});
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};

	// 3b 同步交接等待：无论槽空/满，生产者回调线程都等待绑定自己的那条 next_op 销毁后才返回。
	// submit() 返回 bool：true 表示消费完成并销毁，false 表示序列关闭未消费。
	template <class WaitPolicy, class Mutex>
	struct blocking_wait
	{
		struct wait_node_base
		{
			wait_node_base* prev{ nullptr };
			wait_node_base* next{ nullptr };
			void* value_ptr{ nullptr };
			bool closed{ false };
			NAGISA_SEQ_NO_UNIQUE_ADDRESS typename WaitPolicy::node_state wait_state{};
		};

		struct slot_state_type
		{
			wait_node_base* active_waiter{ nullptr };
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;
			using stored_tuple = StoredTuple;
			using next_item_t = tuple_next_item<stored_tuple>;

			NAGISA_SEQ_NO_UNIQUE_ADDRESS Mutex _mutex{};
			NAGISA_SEQ_NO_UNIQUE_ADDRESS typename WaitPolicy::context _wait_ctx{};
			::NAGISA_NS::dsal::intrusive_list<wait_node_base> _waiters{};
			bool _closed{ false };
			bool _quiescent_emitted{ false };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				stored_tuple value(::std::forward<Args>(args)...);
				wait_node_base node{};
				node.value_ptr = ::std::addressof(value);

				struct decision
				{
					bool claimed{ false };
					NAGISA_SEQ_NO_UNIQUE_ADDRESS token_type tok{};
				};
				auto const d = call_in_critical_section(_mutex, [&]() noexcept -> decision {
					if (_closed)
					{
						node.closed = true;
						WaitPolicy::mark_done(node.wait_state);
						return { false, {} };
					}
					if (auto acq = pool.try_acquire())
					{
						auto tok = acq.token();
						pool.bp_state(tok).active_waiter = ::std::addressof(node);
						return { true, tok };
					}
					_waiters.push_back(::std::addressof(node));
					return { false, {} };
				});

				if (d.claimed)
				{
					::std::apply([&](auto&... xs) {
						driver.launch(d.tok, lane, /*from_callback=*/true, ::std::move(xs)...);
					}, value);
				}
				return WaitPolicy::wait(_wait_ctx, _mutex, node);
			}

			[[nodiscard]] auto complete(Pool& pool, token_type tok, bool allow_drain) noexcept
				-> complete_result<next_item_t>
			{
				bool need_notify = false;
				auto result = call_in_critical_section(_mutex, [&]() noexcept -> complete_result<next_item_t> {
					if (auto* done_w = ::std::exchange(pool.bp_state(tok).active_waiter, nullptr); done_w != nullptr)
					{
						WaitPolicy::mark_done(done_w->wait_state);
						need_notify = true;
						if constexpr (requires { WaitPolicy::bump_in_lock(_wait_ctx); })
							WaitPolicy::bump_in_lock(_wait_ctx);
					}
					if (allow_drain && !_waiters.empty())
					{
						auto* next_w = _waiters.pop_front();
						pool.bp_state(tok).active_waiter = next_w;
						next_item_t out{};
						out._value.emplace(::std::move(*static_cast<stored_tuple*>(next_w->value_ptr)));
						return { ::std::move(out), false };
					}
					pool.release(tok);
					bool const become_q = _closed && !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return { next_item_t{}, become_q };
				});
				if (need_notify)
				{
					if constexpr (requires { WaitPolicy::notify_outside_lock(_wait_ctx); })
						WaitPolicy::notify_outside_lock(_wait_ctx);
				}
				return result;
			}

			[[nodiscard]] auto close(Pool& pool, bool discard_pending) noexcept -> bool
			{
				bool need_notify = false;
				bool const become_q = call_in_critical_section(_mutex, [&]() noexcept -> bool {
					_closed = true;
					// 仅唤醒仍在排队的生产者；正在活跃槽位运行的等待者必须等其 next_op 销毁后由 complete() 唤醒。
					if (discard_pending)
					{
						while (!_waiters.empty())
						{
							auto* w = _waiters.pop_front();
							w->closed = true;
							WaitPolicy::mark_done(w->wait_state);
							need_notify = true;
						}
						if (need_notify)
						{
							if constexpr (requires { WaitPolicy::bump_in_lock(_wait_ctx); })
								WaitPolicy::bump_in_lock(_wait_ctx);
						}
					}
					bool const q = !pool.has_active() && !_quiescent_emitted;
					if (q)
						_quiescent_emitted = true;
					return q;
				});
				if (need_notify)
				{
					if constexpr (requires { WaitPolicy::notify_outside_lock(_wait_ctx); })
						WaitPolicy::notify_outside_lock(_wait_ctx);
				}
				return become_q;
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};

	// 3b 值反压：槽空时直接发射并立即返回；仅当槽满时阻塞生产者，值被取走即刻放行。
	template <class WaitPolicy, class Mutex>
	struct blocking_backpressure
	{
		using slot_state_type = empty_t;

		template <class StoredTuple, class SlotPolicy, class Pool>
		struct controller
		{
			using token_type = typename Pool::token_type;
			using stored_tuple = StoredTuple;
			using next_item_t = tuple_next_item<stored_tuple>;

			struct wait_node
			{
				wait_node* prev{ nullptr };
				wait_node* next{ nullptr };
				::std::optional<stored_tuple> value{};
				bool closed{ false };
				NAGISA_SEQ_NO_UNIQUE_ADDRESS typename WaitPolicy::node_state wait_state{};
			};

			NAGISA_SEQ_NO_UNIQUE_ADDRESS Mutex _mutex{};
			NAGISA_SEQ_NO_UNIQUE_ADDRESS typename WaitPolicy::context _wait_ctx{};
			::NAGISA_NS::dsal::intrusive_list<wait_node> _waiters{};
			bool _closed{ false };
			bool _quiescent_emitted{ false };

			template <class Driver, class Lane, class... Args>
			auto submit(Pool& pool, Driver const& driver, Lane const& lane, Args&&... args) -> bool
			{
				wait_node node{};
				struct decision
				{
					::std::uint8_t kind{ 0 }; // 0 = closed, 1 = claimed, 2 = queued
					NAGISA_SEQ_NO_UNIQUE_ADDRESS token_type tok{};
				};
				auto const d = call_in_critical_section(_mutex, [&]() -> decision {
					if (_closed)
						return { 0, {} };
					if (auto acq = pool.try_acquire())
						return { 1, acq.token() };
					node.value.emplace(::std::forward<Args>(args)...);
					_waiters.push_back(::std::addressof(node));
					return { 2, {} };
				});
				if (d.kind == 0)
					return false;
				if (d.kind == 1)
				{
					driver.launch(d.tok, lane, /*from_callback=*/true, ::std::forward<Args>(args)...);
					return true;
				}
				return WaitPolicy::wait(_wait_ctx, _mutex, node);
			}

			[[nodiscard]] auto complete(Pool& pool, token_type tok, bool allow_drain) noexcept
				-> complete_result<next_item_t>
			{
				bool need_notify = false;
				auto result = call_in_critical_section(_mutex, [&]() noexcept -> complete_result<next_item_t> {
					if (allow_drain && !_waiters.empty())
					{
						auto* next_w = _waiters.pop_front();
						next_item_t out{};
						out._value.emplace(::std::move(*next_w->value));
						next_w->value.reset();
						WaitPolicy::mark_done(next_w->wait_state);
						need_notify = true;
						if constexpr (requires { WaitPolicy::bump_in_lock(_wait_ctx); })
							WaitPolicy::bump_in_lock(_wait_ctx);
						return { ::std::move(out), false };
					}
					pool.release(tok);
					bool const become_q = _closed && !pool.has_active() && !_quiescent_emitted;
					if (become_q)
						_quiescent_emitted = true;
					return { next_item_t{}, become_q };
				});
				if (need_notify)
				{
					if constexpr (requires { WaitPolicy::notify_outside_lock(_wait_ctx); })
						WaitPolicy::notify_outside_lock(_wait_ctx);
				}
				return result;
			}

			[[nodiscard]] auto close(Pool& pool, bool discard_pending) noexcept -> bool
			{
				bool need_notify = false;
				bool const become_q = call_in_critical_section(_mutex, [&]() noexcept -> bool {
					_closed = true;
					if (discard_pending)
					{
						while (!_waiters.empty())
						{
							auto* w = _waiters.pop_front();
							w->value.reset();
							w->closed = true;
							WaitPolicy::mark_done(w->wait_state);
							need_notify = true;
						}
						if (need_notify)
						{
							if constexpr (requires { WaitPolicy::bump_in_lock(_wait_ctx); })
								WaitPolicy::bump_in_lock(_wait_ctx);
						}
					}
					bool const q = !pool.has_active() && !_quiescent_emitted;
					if (q)
						_quiescent_emitted = true;
					return q;
				});
				if (need_notify)
				{
					if constexpr (requires { WaitPolicy::notify_outside_lock(_wait_ctx); })
						WaitPolicy::notify_outside_lock(_wait_ctx);
				}
				return become_q;
			}
		};

		template <class StoredTuple, class SlotPolicy, class Pool>
		[[nodiscard]] constexpr auto make_controller() const noexcept -> controller<StoredTuple, SlotPolicy, Pool>
		{
			return controller<StoredTuple, SlotPolicy, Pool>{};
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

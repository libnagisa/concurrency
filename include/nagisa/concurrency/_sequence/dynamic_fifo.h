#pragma once

// 可选扩展：运行期定长堆分配 FIFO 环形队列（backpressure::dynamic_fifo / dynamic_fifo_queue）
// 使用方在需要运行期指定容量（且允许单次堆分配）的宿主环境中显式包含
// <nagisa/concurrency/sequence/dynamic_fifo.h>。

#include <memory>

#include "./policies.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	namespace backpressure
	{
		// 运行期容量 FIFO 环形缓冲区策略（构造 op_state 时单次分配固定容量数组，后续零重分配）：
		// 用法：nc::backpressure::dynamic_fifo<nc::overflow::drop_newest>{ 1024 }
		template <overflow Overflow = overflow::drop_newest>
		struct dynamic_fifo
		{
			::std::size_t capacity;
			static constexpr overflow overflow_policy = Overflow;
		};
	}

	// 动态容量环形 FIFO 队列实现（支持仅可移动与非默认可构造类型）
	template <class Item, overflow Overflow = overflow::drop_newest>
	class dynamic_fifo_queue
	{
	public:
		using value_type = Item;
		static constexpr overflow overflow_v = Overflow;
		static constexpr bool is_noexcept_pop = ::std::is_nothrow_move_constructible_v<Item>;

		explicit dynamic_fifo_queue(::std::size_t cap)
			: _slots{ cap > 0 ? ::std::make_unique<storage_slot<Item>[]>(cap) : nullptr }
			, _capacity{ cap }
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(cap > 0);
		}

		explicit dynamic_fifo_queue(backpressure::dynamic_fifo<Overflow> tag)
			: dynamic_fifo_queue(tag.capacity)
		{}

		dynamic_fifo_queue(dynamic_fifo_queue&&) = delete;
		dynamic_fifo_queue(dynamic_fifo_queue const&) = delete;
		auto operator=(dynamic_fifo_queue&&) -> dynamic_fifo_queue& = delete;
		auto operator=(dynamic_fifo_queue const&) -> dynamic_fifo_queue& = delete;

		~dynamic_fifo_queue() noexcept
		{
			clear();
		}

		[[nodiscard]] auto empty() const noexcept -> bool { return _size == 0; }
		[[nodiscard]] auto full() const noexcept -> bool { return _size == _capacity; }
		[[nodiscard]] auto size() const noexcept -> ::std::size_t { return _size; }
		[[nodiscard]] auto capacity() const noexcept -> ::std::size_t { return _capacity; }

		template <class... Args>
		auto try_push(Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<Item, Args&&...>) -> emit_status
		{
			if constexpr (Overflow == overflow::drop_oldest)
			{
				if (!full())
				{
					auto const tail = (_head + _size) % _capacity;
					_slots[tail].construct(::std::forward<Args>(args)...);
					++_size;
					return emit_status::accepted;
				}
				auto const slot_idx = _head;
				_slots[slot_idx].destroy();
				_head = (_head + 1) % _capacity;
				--_size;
				_slots[slot_idx].construct(::std::forward<Args>(args)...);
				++_size;
				return emit_status::overwritten;
			}
			else
			{
				if (full())
					return emit_status::dropped;
				auto const tail = (_head + _size) % _capacity;
				_slots[tail].construct(::std::forward<Args>(args)...);
				++_size;
				return emit_status::accepted;
			}
		}

		[[nodiscard]] auto pop() noexcept(is_noexcept_pop) -> Item
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!empty());
			auto const idx = _head;
			struct guard_t
			{
				dynamic_fifo_queue* self;
				::std::size_t slot_idx;
				~guard_t() noexcept
				{
					self->_slots[slot_idx].destroy();
					self->_head = (slot_idx + 1) % self->_capacity;
					--self->_size;
				}
			} guard{ this, idx };
			return ::std::move(_slots[idx].get());
		}

		auto clear() noexcept -> void
		{
			while (_size > 0)
			{
				_slots[_head].destroy();
				_head = (_head + 1) % _capacity;
				--_size;
			}
			_head = 0;
		}

	private:
		::std::unique_ptr<storage_slot<Item>[]> _slots;
		::std::size_t _capacity{ 0 };
		::std::size_t _head{ 0 };
		::std::size_t _size{ 0 };
	};

	// void 元素特化：纯计数器实现，无需分配槽位数组
	template <overflow Overflow>
	class dynamic_fifo_queue<void, Overflow>
	{
	public:
		using value_type = void;
		static constexpr overflow overflow_v = Overflow;
		static constexpr bool is_noexcept_pop = true;

		constexpr explicit dynamic_fifo_queue(::std::size_t cap) noexcept
			: _capacity{ cap }
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(cap > 0);
		}

		constexpr explicit dynamic_fifo_queue(backpressure::dynamic_fifo<Overflow> tag) noexcept
			: dynamic_fifo_queue(tag.capacity)
		{}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _size == 0; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _size == _capacity; }
		[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _size; }
		[[nodiscard]] constexpr auto capacity() const noexcept -> ::std::size_t { return _capacity; }

		constexpr auto try_push() noexcept -> emit_status
		{
			if constexpr (Overflow == overflow::drop_oldest)
			{
				if (!full())
				{
					++_size;
					return emit_status::accepted;
				}
				return emit_status::overwritten;
			}
			else
			{
				if (full())
					return emit_status::dropped;
				++_size;
				return emit_status::accepted;
			}
		}

		constexpr auto pop() noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!empty());
			--_size;
		}

		constexpr auto clear() noexcept -> void { _size = 0; }

	private:
		::std::size_t _capacity{ 0 };
		::std::size_t _size{ 0 };
	};

	template <class Item, overflow Overflow>
	struct queue_for<Item, backpressure::dynamic_fifo<Overflow>>
	{
		using type = dynamic_fifo_queue<Item, Overflow>;
	};

	template <overflow Overflow>
	inline constexpr bool is_backpressure_policy_v<backpressure::dynamic_fifo<Overflow>> = true;
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

#pragma once

#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 从 stdexec::__intrusive_queue 原样迁移的侵入式单向队列。
template <auto NextPtr>
class intrusive_queue;

template <class Item, Item* Item::* NextPtr>
class intrusive_queue<NextPtr> {
public:
	constexpr intrusive_queue() noexcept = default;

	constexpr intrusive_queue(intrusive_queue&& other) noexcept
		: _head(::std::exchange(other._head, nullptr))
		, _tail(::std::exchange(other._tail, nullptr)) {}

	constexpr intrusive_queue(Item* head, Item* tail) noexcept
		: _head(head)
		, _tail(tail) {}

	constexpr auto operator=(intrusive_queue other) noexcept -> intrusive_queue& {
		::std::swap(_head, other._head);
		::std::swap(_tail, other._tail);
		return *this;
	}

	constexpr ~intrusive_queue() {
		assert(empty());
	}

	static constexpr auto make_reversed(Item* list) noexcept -> intrusive_queue {
		Item* new_head = nullptr;
		Item* new_tail = list;
		while (list != nullptr) {
			Item* next = list->*NextPtr;
			list->*NextPtr = new_head;
			new_head = list;
			list = next;
		}

		intrusive_queue result;
		result._head = new_head;
		result._tail = new_tail;
		return result;
	}

	static constexpr auto make(Item* list) noexcept -> intrusive_queue {
		intrusive_queue result{};
		result._head = list;
		result._tail = list;
		if (list == nullptr) {
			return result;
		}
		while (result._tail->*NextPtr != nullptr) {
			result._tail = result._tail->*NextPtr;
		}
		return result;
	}

	[[nodiscard]]
	constexpr auto empty() const noexcept -> bool {
		return _head == nullptr;
	}

	constexpr void clear() noexcept {
		_head = nullptr;
		_tail = nullptr;
	}

	[[nodiscard]]
	constexpr auto pop_front() noexcept -> Item* {
		assert(!empty());
		Item* item = ::std::exchange(_head, _head->*NextPtr);
		if (item->*NextPtr == nullptr) {
			_tail = nullptr;
		}
		return item;
	}

	constexpr void push_front(Item* item) noexcept {
		assert(item != nullptr);
		item->*NextPtr = _head;
		_head = item;
		if (_tail == nullptr) {
			_tail = item;
		}
	}

	constexpr void push_back(Item* item) noexcept {
		assert(item != nullptr);
		item->*NextPtr = nullptr;
		if (_tail == nullptr) {
			_head = item;
		} else {
			_tail->*NextPtr = item;
		}
		_tail = item;
	}

	constexpr void append(intrusive_queue other) noexcept {
		if (other.empty()) {
			return;
		}
		auto* other_head = ::std::exchange(other._head, nullptr);
		if (empty()) {
			_head = other_head;
		} else {
			_tail->*NextPtr = other_head;
		}
		_tail = ::std::exchange(other._tail, nullptr);
	}

	constexpr void prepend(intrusive_queue other) noexcept {
		if (other.empty()) {
			return;
		}

		other._tail->*NextPtr = _head;
		_head = other._head;
		if (_tail == nullptr) {
			_tail = other._tail;
		}

		other._tail = nullptr;
		other._head = nullptr;
	}

	struct iterator {
		using difference_type = ::std::ptrdiff_t;
		using value_type = Item*;

		Item* _predecessor = nullptr;
		Item* _item = nullptr;

		constexpr iterator() noexcept = default;

		constexpr explicit iterator(Item* pred, Item* item) noexcept
			: _predecessor(pred)
			, _item(item) {}

		[[nodiscard]]
		constexpr auto operator*() const noexcept -> Item* {
			assert(_item != nullptr);
			return _item;
		}

		[[nodiscard]]
		constexpr auto operator->() const noexcept -> Item** {
			assert(_item != nullptr);
			return &_item;
		}

		constexpr auto operator++() noexcept -> iterator& {
			_predecessor = _item;
			if (_item) {
				_item = _item->*NextPtr;
			}
			return *this;
		}

		constexpr auto operator++(int) noexcept -> iterator {
			iterator result = *this;
			++*this;
			return result;
		}

		friend constexpr auto operator==(iterator const&, iterator const&) noexcept -> bool = default;
	};

	[[nodiscard]]
	constexpr auto begin() const noexcept -> iterator {
		return iterator(nullptr, _head);
	}

	[[nodiscard]]
	constexpr auto end() const noexcept -> iterator {
		return iterator(_tail, nullptr);
	}

	// 将 other 中 [first, last) 区间的节点移动到 *this 的 pos 之前；other 不能是 *this。
	constexpr void splice(iterator pos, intrusive_queue& other, iterator first, iterator last) noexcept {
		if (first == last) {
			return;
		}
		assert(&other != this);
		assert(first._item != nullptr);
		assert(last._predecessor != nullptr);

		Item* const range_head = first._item;
		Item* const range_tail = last._predecessor;

		// 从 other 中摘除 [first, last)。
		if (other._head == range_head) {
			other._head = last._item;
		} else {
			assert(first._predecessor != nullptr);
			first._predecessor->*NextPtr = last._item;
		}
		if (last._item == nullptr) {
			other._tail = first._predecessor;
		}

		// 将 [first, last) 插入到 *this 的 pos 之前。
		range_tail->*NextPtr = pos._item;
		if (pos._predecessor == nullptr) {
			_head = range_head;
		} else {
			pos._predecessor->*NextPtr = range_head;
		}
		if (pos._item == nullptr) {
			_tail = range_tail;
		}
	}

	[[nodiscard]]
	constexpr auto front() const noexcept -> Item* {
		return _head;
	}

	[[nodiscard]]
	constexpr auto back() const noexcept -> Item* {
		return _tail;
	}

private:
	Item* _head = nullptr;
	Item* _tail = nullptr;
};

NAGISA_BUILD_LIB_DETAIL_END

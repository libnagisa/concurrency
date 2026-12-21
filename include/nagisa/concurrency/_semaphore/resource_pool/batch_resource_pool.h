#pragma once

#include "./token.h"
#include "./available_container.h"
#include "./bounded_resource_pool.h"
#include "../wait_queue.h"
#include "../acquire_core.h"

#include "./environment.h"

#include <span>
#include <algorithm>

#include "../macro_push.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 批量等待节点：除了排队用的两个指针，只多一个 span，指向调用方提供的输出缓冲区。
// 被满足时 token 在锁内直接写进这个缓冲区，完成函数不再搬运 token。
template <class Token>
struct batch_waiter
{
	batch_waiter* _next = nullptr;
	void (*_complete)(batch_waiter*) noexcept = nullptr;
	::std::span<Token> _out{};
};

// batch_resource_pool 交给接收者的 RAII 凭据：引用调用方缓冲区里取到的那一批
// token，析构时整批还回池（一次加锁）。token 存在调用方的缓冲区里，permit
// 本身只有一个指针加一个 span，所以缓冲区必须活得比 permit 长。
template <class Pool>
struct batch_resource_permit
{
private:
	using self_type = batch_resource_permit;
public:
	using pool_type = Pool;
	using token_type = typename Pool::token_type;

	pool_type* _pool = nullptr;
	::std::span<token_type> _tokens{};

	constexpr batch_resource_permit() = default;
	constexpr batch_resource_permit(pool_type& pool, ::std::span<token_type> tokens) noexcept
		: _pool(::std::addressof(pool))
		, _tokens(tokens)
	{
	}
	constexpr batch_resource_permit(self_type&& other) noexcept
		: _pool(::std::exchange(other._pool, nullptr))
		, _tokens(::std::exchange(other._tokens, {}))
	{
	}
	constexpr self_type& operator=(self_type&& other) noexcept
	{
		auto discarded = ::std::move(*this);
		_pool = ::std::exchange(other._pool, nullptr);
		_tokens = ::std::exchange(other._tokens, {});
		return *this;
	}
	constexpr batch_resource_permit(self_type const&) noexcept = delete;
	constexpr self_type& operator=(self_type const&) noexcept = delete;
	constexpr ~batch_resource_permit()
	{
		if (_pool != nullptr)
			_pool->_release(_tokens);
	}

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return _pool != nullptr; }
	[[nodiscard]] constexpr ::std::span<token_type> tokens() noexcept { return _tokens; }
	[[nodiscard]] constexpr ::std::span<token_type const> tokens() const noexcept { return _tokens; }
	[[nodiscard]] constexpr ::std::size_t size() const noexcept { return _tokens.size(); }
};

// 一次取 n 个、一次还 n 个的 resource_pool。
//
// 为什么不是 resource_pool 的扩展：resource_pool 的等待节点只有两个指针，
// 完成时按值交出一个 token；批量需要每个节点记下 "要几个、放到哪"，并且
// 归还时要判断 "够不够队首要的数"。把这些塞进 acquire_core 会让单个取用的
// 路径也付出节点体积和比较的开销，所以单独做一个类，只复用等待队列和取消仲裁状态。
//
// 语义：
//   - acquire(out) 取 out.size() 个 token，写进调用方的缓冲区 out，完成时交出
//     batch_resource_permit；permit 析构时把这一批整体还回，只加一次锁。
//   - 严格 FIFO：队首凑不齐时，后面要得少的也不会插队，否则大请求会被饿死。
//     所以新来的请求只要队列非空就排队，即使容器里的 token 够它用。
//   - 队首被取消后，后面的等待者可能已经能被满足，取消路径会顺带把它们唤醒。
//   - 归还时优先把刚还回来的 token 直接写进等待者的缓冲区，不经过容器。
//
// 前置条件：out.size() 不超过池的总 token 数，否则这个请求永远完不成，并且
// 会挡住它后面的所有请求。out 必须活到 permit 析构（或取消完成）为止。
//
// 所有容器操作都在 noexcept 路径上（归还发生在析构函数里，唤醒发生在别人的
// release/取消里，都没有地方报告异常），抛异常按 terminate 处理；所以
// acquire() 只有 set_value/set_stopped，没有 set_error。
template <resource_token Token, sized_available_container<Token> AvailableContainer>
struct batch_resource_pool
{
private:
	using self_type = batch_resource_pool;
public:
	using token_type = Token;
	using available_container_type = AvailableContainer;
	using waiter_type = batch_waiter<token_type>;
	using permit = batch_resource_permit<self_type>;

	struct acquire_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t(permit), ::stdexec::set_stopped_t()>;

		self_type* _pool;
		::std::span<token_type> _out;

		template <class ReceiverType>
		struct operation : waiter_type
		{
			using operation_state_concept = ::stdexec::operation_state_t;
			using receiver_type = ReceiverType;
			using stop_token_type = ::stdexec::stop_token_of_t<::stdexec::env_of_t<receiver_type>>;
			struct on_stop
			{
				operation* _operation;
				constexpr auto operator()() const noexcept -> void
				{
					if (!_operation->_pool->_cancel(*_operation, _operation->_state))
						return;
					_operation->_on_stop.reset();
					::stdexec::set_stopped(::std::move(_operation->_receiver));
				}
			};
			using callback_type = typename stop_token_type::template callback_type<on_stop>;
			static constexpr bool _uses_stop_callback = !::stdexec::unstoppable_token<stop_token_type>;
			using slot_type = ::std::conditional_t<_uses_stop_callback, ::std::optional<callback_type>, no_stop_callback>;

			self_type* _pool;
			receiver_type _receiver;
#ifdef _MSC_VER
			[[msvc::no_unique_address]]
#else
			[[no_unique_address]]
#endif
			slot_type _on_stop{};
#ifdef _MSC_VER
			[[msvc::no_unique_address]]
#else
			[[no_unique_address]]
#endif
			::std::conditional_t<_uses_stop_callback, cancel_state, no_cancel_state> _state{};

			constexpr operation(self_type& pool, ::std::span<token_type> out, receiver_type receiver) noexcept
				: waiter_type{ ._out = out }
				, _pool(&pool)
				, _receiver(::std::move(receiver))
			{
				waiter_type::_complete = [](waiter_type* self) noexcept
					{
						auto target = static_cast<operation*>(self);
						if constexpr (_uses_stop_callback)
							target->_on_stop.reset();
						target->_set_value();
					};
			}
			constexpr operation(operation&&) = delete;
			constexpr operation(operation const&) = delete;
			constexpr operation& operator=(operation const&) = delete;
			constexpr operation& operator=(operation&&) = delete;

			constexpr void _set_value() noexcept
			{
				::stdexec::set_value(::std::move(_receiver), permit{ *_pool, waiter_type::_out });
			}
			constexpr void start() & noexcept
			{
				// 与 acquire_core 相同：先在节点还私有时订阅取消，再在一次加锁里
				// 仲裁 "立即取到 / 入队 / 入队前已取消"。
				if constexpr (_uses_stop_callback)
					_on_stop.emplace(::stdexec::get_stop_token(::stdexec::get_env(_receiver)), on_stop{ this });
				switch (_pool->_acquire_or_enqueue(*this, _state))
				{
				case acquire_result::acquired:
					if constexpr (_uses_stop_callback)
						_on_stop.reset();
					_set_value();
					return;
				case acquire_result::queued:
					return;
				case acquire_result::cancelled:
					if constexpr (_uses_stop_callback)
						_on_stop.reset();
					::stdexec::set_stopped(::std::move(_receiver));
					return;
				}
			}
		};

		template <::stdexec::receiver ReceiverType>
		[[nodiscard]] constexpr auto connect(ReceiverType receiver) const -> operation<ReceiverType>
		{
			return operation<ReceiverType>{ *_pool, _out, ::std::move(receiver) };
		}
	};

	mutable ::std::mutex _mutex{};
	available_container_type _container{};
	wait_queue<waiter_type> _waiters{};

	constexpr batch_resource_pool() noexcept requires ::std::default_initializable<available_container_type> = default;
	explicit constexpr batch_resource_pool(available_container_type&& container) noexcept
		: _container(::std::move(container))
	{
	}
	explicit constexpr batch_resource_pool(available_container_type const& container) noexcept
		requires ::std::copy_constructible<available_container_type>
		: _container(container)
	{
	}
	constexpr explicit batch_resource_pool(::std::in_place_t, auto&&... args) noexcept
		requires ::std::constructible_from<available_container_type, decltype(args)...>
		: _container(::std::forward<decltype(args)>(args)...)
	{
	}

	constexpr batch_resource_pool(self_type&&) noexcept = delete;
	constexpr batch_resource_pool(self_type const&) noexcept = delete;
	constexpr self_type& operator=(self_type&&) noexcept = delete;
	constexpr self_type& operator=(self_type const&) noexcept = delete;

	constexpr ~batch_resource_pool() noexcept
	{
		NAGISA_CONCURRENCY_SEMAPHORE_ASSERT(_waiters.empty());
	}

	// 取 out.size() 个 token 写进 out。out 要活到返回的 permit 析构为止。
	[[nodiscard]] constexpr acquire_sender acquire(::std::span<token_type> out) noexcept { return acquire_sender{ this, out }; }
	[[nodiscard]] ::std::optional<permit> try_acquire(::std::span<token_type> out) noexcept
	{
		{
			auto guard = ::std::scoped_lock{ _mutex };
			if (!_can_take_now(out.size()))
				return ::std::nullopt;
			_take_n(out);
		}
		return ::std::optional<permit>{ ::std::in_place, *this, out };
	}

	[[nodiscard]] constexpr ::std::size_t _available() const noexcept
	{
		return static_cast<::std::size_t>(::std::ranges::size(_container));
	}
	// 队列非空时不插队，见类注释里的 FIFO 说明。
	[[nodiscard]] constexpr bool _can_take_now(::std::size_t count) const noexcept
	{
		return _waiters.empty() && _available() >= count;
	}
	constexpr void _take_n(::std::span<token_type> out) noexcept
	{
		for (auto& slot : out)
		{
			slot = ::std::move(_container.back());
			_container.pop_back();
		}
	}
	[[nodiscard]] acquire_result _acquire_or_enqueue(waiter_type& target, auto& state) noexcept
	{
		auto guard = ::std::scoped_lock{ _mutex };
		if constexpr (::std::same_as<::std::remove_cvref_t<decltype(state)>, cancel_state>)
		{
			if (state._phase == wait_phase::cancelled)
				return acquire_result::cancelled;
		}
		if (_can_take_now(target._out.size()))
		{
			_take_n(target._out);
			return acquire_result::acquired;
		}
		_waiters.push_back(target);
		if constexpr (::std::same_as<::std::remove_cvref_t<decltype(state)>, cancel_state>)
			state._phase = wait_phase::enqueued;
		return acquire_result::queued;
	}
	// 持锁调用：按 FIFO 摘下所有现在能满足的等待者，先用 returned（刚还回来、
	// 还没进容器的 token）填，不够再从容器取；剩下的 returned 放回容器。
	// 摘下的节点串成本地链表返回，由调用方在锁外完成。
	[[nodiscard]] constexpr waiter_type* _satisfy_locked(::std::span<token_type> returned) noexcept
	{
		auto head = static_cast<waiter_type*>(nullptr);
		auto tail = &head;
		for (auto next = _waiters.front(); next != nullptr; next = _waiters.front())
		{
			auto out = next->_out;
			if (returned.size() + _available() < out.size())
				break;
			(void)_waiters.pop_front();
			auto const direct = (::std::min)(out.size(), returned.size());
			::std::ranges::move(returned.last(direct), out.begin());
			returned = returned.first(returned.size() - direct);
			_take_n(out.subspan(direct));
			// 节点已经离开等待队列，_next 可以直接拿来串成本地链表。
			*tail = next;
			tail = &next->_next;
		}
		*tail = nullptr;
		for (auto& token : returned)
			_container.push_back(::std::move(token));
		return head;
	}
	static constexpr void _complete_all(waiter_type* head) noexcept
	{
		// 完成函数可能销毁节点，所以先取下一个再调用。
		for (auto node = head; node != nullptr;)
		{
			auto next = node->_next;
			node->_complete(node);
			node = next;
		}
	}
	// 整批归还：只加一次锁。
	void _release(::std::span<token_type> tokens) noexcept
	{
		auto ready = static_cast<waiter_type*>(nullptr);
		{
			auto guard = ::std::scoped_lock{ _mutex };
			ready = _satisfy_locked(tokens);
		}
		_complete_all(ready);
	}
	// 返回 true 表示这次调用赢得了完成该节点的权利（调用方应 set_stopped）。
	// 被取消的若是队首，它后面的等待者可能已经能满足，顺带唤醒。
	[[nodiscard]] bool _cancel(waiter_type& target, cancel_state& state) noexcept
	{
		auto ready = static_cast<waiter_type*>(nullptr);
		{
			auto guard = ::std::scoped_lock{ _mutex };
			if (state._phase != wait_phase::enqueued)
			{
				state._phase = wait_phase::cancelled;
				return false;
			}
			if (!_waiters.unlink(&target))
				return false;
			ready = _satisfy_locked({});
		}
		_complete_all(ready);
		return true;
	}
};

template <class Token, ::std::size_t N>
using bounded_batch_resource_pool = batch_resource_pool<Token, bounded_container<Token, N>>;

NAGISA_BUILD_LIB_DETAIL_END

#include "../macro_pop.h"

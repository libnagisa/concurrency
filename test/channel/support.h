#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>

#include <nagisa/concurrency/channel.h>
#include <nagisa/concurrency/watch.h>

namespace nc = ::nagisa::concurrency;

namespace channel_test
{
enum class term_result : ::std::uint8_t
{
	pending = 0,
	value,
	error,
	stopped,
};

// 自定义裸机风格临界区，通过成员函数 call_in_critical_section 实现
// （原子自旋锁并统计进入次数，验证与 std::mutex 完全解耦）。
struct baremetal_spin_cs
{
	::std::atomic_flag flag = ATOMIC_FLAG_INIT;
	::std::atomic<::std::size_t>* enter_count{ nullptr };

	template <::std::invocable Fn>
	auto call_in_critical_section(Fn&& fn) noexcept(::std::is_nothrow_invocable_v<Fn>) -> decltype(auto)
	{
		while (flag.test_and_set(::std::memory_order_acquire))
		{
			::std::this_thread::yield();
		}
		if (enter_count != nullptr)
			enter_count->fetch_add(1, ::std::memory_order_relaxed);
		struct unlock_guard
		{
			::std::atomic_flag& f;
			~unlock_guard() noexcept { f.clear(::std::memory_order_release); }
		} guard{ flag };
		return ::std::forward<Fn>(fn)();
	}
};

// 指向外部 baremetal_spin_cs 的可移动轻量包装
struct baremetal_cs_ref
{
	baremetal_spin_cs* cs{ nullptr };

	template <::std::invocable Fn>
	auto call_in_critical_section(Fn&& fn) noexcept(::std::is_nothrow_invocable_v<Fn>) -> decltype(auto)
	{
		return cs->call_in_critical_section(::std::forward<Fn>(fn));
	}
};

// 单次发送器（push / pop）使用的简单结果捕获接收器
template <class Value, class Error = ::std::exception_ptr, class StopToken = ::stdexec::never_stop_token>
struct single_capture_state
{
	::std::atomic<term_result> result{ term_result::pending };
	::std::optional<Value> value{};
	::std::optional<Error> error{};
	::std::atomic<int> completions{ 0 };
};

template <class Value, class Error = ::std::exception_ptr, class StopToken = ::stdexec::never_stop_token>
struct single_capture_receiver
{
	using receiver_concept = ::stdexec::receiver_t;

	single_capture_state<Value, Error, StopToken>* state;
	StopToken token{};

	auto set_value(Value v) && noexcept -> void
	{
		state->value.emplace(::std::move(v));
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::value, ::std::memory_order_release);
	}

	template <class E>
	auto set_error(E&& e) && noexcept -> void
	{
		if constexpr (::std::convertible_to<E&&, Error>)
			state->error.emplace(::std::forward<E>(e));
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::error, ::std::memory_order_release);
	}

	auto set_stopped() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::stopped, ::std::memory_order_release);
	}

	[[nodiscard]] auto get_env() const noexcept
	{
		return ::stdexec::prop{ ::stdexec::get_stop_token, token };
	}
};

// =========================================================================
// 同步收集元素的序列接收器，支持可选的 take_limit（收满 take_limit 个后
// 通过下游 set_stopped() 主动中断）以及逐元素回调。
// =========================================================================
template <class T, class Error = int>
struct collect_state
{
	::std::mutex mtx{};
	::std::vector<T> items{};
	::std::atomic<term_result> result{ term_result::pending };
	::std::optional<Error> error{};
	::std::exception_ptr eptr{};
	::std::atomic<int> completions{ 0 };
	::std::size_t take_limit{ static_cast<::std::size_t>(-1) };
	::std::function<void(T const&)> on_item{};
};

template <class T, class Error = int, class StopToken = ::stdexec::never_stop_token>
struct collect_seq_receiver
{
	using receiver_concept = ::stdexec::receiver_t;

	collect_state<T, Error>* state;
	StopToken token{};

	template <class ItemSender>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		collect_state<T, Error>* state;
		ItemSender item;

		template <class NextRcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			struct item_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				op_state* parent;

				auto set_value(T v) && noexcept -> void
				{
					bool should_break = false;
					if (parent->state->on_item)
						parent->state->on_item(v);
					{
						::std::scoped_lock lk{ parent->state->mtx };
						if (parent->state->items.size() < parent->state->take_limit)
						{
							parent->state->items.push_back(::std::move(v));
							if (parent->state->items.size() >= parent->state->take_limit)
								should_break = true;
						}
						else
						{
							should_break = true;
						}
					}
					if (should_break)
						::stdexec::set_stopped(::std::move(parent->next_rcvr));
					else
						::stdexec::set_value(::std::move(parent->next_rcvr));
				}

				template <class E>
				auto set_error(E&&) && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				auto set_stopped() && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
			};

			using item_op_t = ::stdexec::connect_result_t<ItemSender, item_rcvr>;

			collect_state<T, Error>* state;
			NextRcvr next_rcvr;
			item_op_t item_op;

			op_state(collect_state<T, Error>* st, ItemSender&& it, NextRcvr r) noexcept
				: state{ st }
				, next_rcvr{ ::std::move(r) }
				, item_op{ ::stdexec::connect(::std::move(it), item_rcvr{ this }) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::stdexec::start(item_op);
			}
		};

		template <::stdexec::receiver NextRcvr>
		auto connect(NextRcvr r) && noexcept -> op_state<NextRcvr>
		{
			return op_state<NextRcvr>{ state, ::std::move(item), ::std::move(r) };
		}
	};

	template <class ItemSender>
	auto set_next(ItemSender&& item) noexcept
		-> next_sender<::std::remove_cvref_t<ItemSender>>
	{
		return { state, ::std::forward<ItemSender>(item) };
	}

	auto set_value() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::value, ::std::memory_order_release);
	}

	auto set_error(Error e) && noexcept -> void
	{
		state->error.emplace(::std::move(e));
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::error, ::std::memory_order_release);
	}

	auto set_error(::std::exception_ptr ep) && noexcept -> void
		requires (!::std::same_as<Error, ::std::exception_ptr>)
	{
		state->eptr = ::std::move(ep);
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::error, ::std::memory_order_release);
	}

	auto set_stopped() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::stopped, ::std::memory_order_release);
	}

	[[nodiscard]] auto get_env() const noexcept
	{
		return ::stdexec::prop{ ::stdexec::get_stop_token, token };
	}
};

// =========================================================================
// 用于 void 元素的序列接收器（仅统计收到的信号次数）
// =========================================================================
struct void_collect_state
{
	::std::atomic<::std::size_t> count{ 0 };
	::std::atomic<term_result> result{ term_result::pending };
	::std::atomic<int> completions{ 0 };
	::std::size_t take_limit{ static_cast<::std::size_t>(-1) };
};

template <class StopToken = ::stdexec::never_stop_token>
struct void_collect_seq_receiver
{
	using receiver_concept = ::stdexec::receiver_t;

	void_collect_state* state;
	StopToken token{};

	template <class ItemSender>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		void_collect_state* state;
		ItemSender item;

		template <class NextRcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			struct item_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				op_state* parent;

				auto set_value() && noexcept -> void
				{
					auto const n = parent->state->count.fetch_add(1, ::std::memory_order_acq_rel) + 1;
					if (n >= parent->state->take_limit)
						::stdexec::set_stopped(::std::move(parent->next_rcvr));
					else
						::stdexec::set_value(::std::move(parent->next_rcvr));
				}

				template <class E>
				auto set_error(E&&) && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				auto set_stopped() && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
			};

			using item_op_t = ::stdexec::connect_result_t<ItemSender, item_rcvr>;

			void_collect_state* state;
			NextRcvr next_rcvr;
			item_op_t item_op;

			op_state(void_collect_state* st, ItemSender&& it, NextRcvr r) noexcept
				: state{ st }
				, next_rcvr{ ::std::move(r) }
				, item_op{ ::stdexec::connect(::std::move(it), item_rcvr{ this }) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::stdexec::start(item_op);
			}
		};

		template <::stdexec::receiver NextRcvr>
		auto connect(NextRcvr r) && noexcept -> op_state<NextRcvr>
		{
			return op_state<NextRcvr>{ state, ::std::move(item), ::std::move(r) };
		}
	};

	template <class ItemSender>
	auto set_next(ItemSender&& item) noexcept
		-> next_sender<::std::remove_cvref_t<ItemSender>>
	{
		return { state, ::std::forward<ItemSender>(item) };
	}

	auto set_value() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::value, ::std::memory_order_release);
	}

	template <class E>
	auto set_error(E&&) && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::error, ::std::memory_order_release);
	}

	auto set_stopped() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::stopped, ::std::memory_order_release);
	}

	[[nodiscard]] auto get_env() const noexcept
	{
		return ::stdexec::prop{ ::stdexec::get_stop_token, token };
	}
};

// =========================================================================
// 可手动暂停的序列接收器：在每次 next_op 内挂起，直到测试显式调用
// resume(false/true)，用于确定性验证合并、忙碌 next_op、背压与并发取消。
// =========================================================================
template <class T>
struct manual_next_state
{
	::std::mutex mtx{};
	::std::vector<T> received{};
	void* active_op{ nullptr };
	void (*complete_fn)(void*, bool stop) noexcept { nullptr };
	::std::atomic<int> active_count{ 0 };
	::std::atomic<int> max_concurrent_next_ops{ 0 };
	::std::atomic<term_result> result{ term_result::pending };
	::std::atomic<int> completions{ 0 };

	auto resume(bool stop = false) -> bool
	{
		void* op = nullptr;
		void (*fn)(void*, bool) noexcept = nullptr;
		{
			::std::scoped_lock lk{ mtx };
			if (active_op == nullptr)
				return false;
			op = ::std::exchange(active_op, nullptr);
			fn = ::std::exchange(complete_fn, nullptr);
		}
		fn(op, stop);
		return true;
	}
};

template <class T, class StopToken = ::stdexec::never_stop_token>
struct manual_next_seq_receiver
{
	using receiver_concept = ::stdexec::receiver_t;

	manual_next_state<T>* state;
	StopToken token{};

	template <class ItemSender>
	struct next_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		manual_next_state<T>* state;
		ItemSender item;

		template <class NextRcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			struct item_rcvr
			{
				using receiver_concept = ::stdexec::receiver_t;
				op_state* parent;

				auto set_value(T v) && noexcept -> void
				{
					auto const cur = parent->state->active_count.fetch_add(1, ::std::memory_order_acq_rel) + 1;
					int prev = parent->state->max_concurrent_next_ops.load(::std::memory_order_relaxed);
					while (cur > prev && !parent->state->max_concurrent_next_ops.compare_exchange_weak(prev, cur)) {}

					::std::scoped_lock lk{ parent->state->mtx };
					parent->state->received.push_back(::std::move(v));
					parent->state->active_op = parent;
					parent->state->complete_fn = [](void* p, bool stop) noexcept {
						auto* self = static_cast<op_state*>(p);
						self->state->active_count.fetch_sub(1, ::std::memory_order_acq_rel);
						if (stop)
							::stdexec::set_stopped(::std::move(self->next_rcvr));
						else
							::stdexec::set_value(::std::move(self->next_rcvr));
					};
				}

				template <class E>
				auto set_error(E&&) && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				auto set_stopped() && noexcept -> void
				{
					::stdexec::set_stopped(::std::move(parent->next_rcvr));
				}

				[[nodiscard]] auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
			};

			using item_op_t = ::stdexec::connect_result_t<ItemSender, item_rcvr>;

			manual_next_state<T>* state;
			NextRcvr next_rcvr;
			item_op_t item_op;

			op_state(manual_next_state<T>* st, ItemSender&& it, NextRcvr r) noexcept
				: state{ st }
				, next_rcvr{ ::std::move(r) }
				, item_op{ ::stdexec::connect(::std::move(it), item_rcvr{ this }) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::stdexec::start(item_op);
			}
		};

		template <::stdexec::receiver NextRcvr>
		auto connect(NextRcvr r) && noexcept -> op_state<NextRcvr>
		{
			return op_state<NextRcvr>{ state, ::std::move(item), ::std::move(r) };
		}
	};

	template <class ItemSender>
	auto set_next(ItemSender&& item) noexcept
		-> next_sender<::std::remove_cvref_t<ItemSender>>
	{
		return { state, ::std::forward<ItemSender>(item) };
	}

	auto set_value() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::value, ::std::memory_order_release);
	}

	template <class E>
	auto set_error(E&&) && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::error, ::std::memory_order_release);
	}

	auto set_stopped() && noexcept -> void
	{
		state->completions.fetch_add(1, ::std::memory_order_acq_rel);
		state->result.store(term_result::stopped, ::std::memory_order_release);
	}

	[[nodiscard]] auto get_env() const noexcept
	{
		return ::stdexec::prop{ ::stdexec::get_stop_token, token };
	}
};

} // 命名空间 channel_test 结束

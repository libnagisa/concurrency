#pragma once

#include <atomic>
#include <concepts>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#if __has_include(<mutex>)
#	include <mutex>
#endif

#if !__has_include(<stdexec/execution.hpp>)
#	error "the nagisa.concurrency library requires a C++20 compiler with support for the stdexec library"
#endif

#include <stdexec/execution.hpp>

#include <nagisa/dsal/intrusive_list.h>
#include <nagisa/concurrency/call_in_critical_section.h>
#include "./requeue_policy.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

// NOLINTNEXTLINE(*-special-member-functions)
template <class... Args>
struct trigger_task
{
	bool pending{};
	trigger_task* prev{};
	trigger_task* next{};

	virtual auto run(Args const&...) noexcept -> void = 0;
	virtual auto cancel() noexcept -> bool = 0;

	constexpr trigger_task() noexcept = default;
	constexpr trigger_task(trigger_task&&) = delete;

protected:
	constexpr ~trigger_task() noexcept = default;

private:
	[[nodiscard]] friend constexpr auto operator==(trigger_task const& lhs, trigger_task const& rhs) noexcept -> bool
	{
		return ::std::addressof(lhs) == ::std::addressof(rhs);
	}
};

namespace run_policy
{
	struct one
	{
		template <class, basic_lockable Mutex, class Q, class... Args>
		static auto run(Mutex& mutex, Q& tasks, ::std::atomic<int>& count, Args&&... args)
			noexcept(noexcept(requeue_policy::immediate::pop(mutex, tasks))) -> void
		{
			using RQP = requeue_policy::immediate;
			decltype(auto) q = RQP::get_queue(mutex, tasks);
			if (auto task = RQP::pop(mutex, q); task)
			{
				task->run(::std::forward<Args>(args)...);
				--count;
			}
		}

		template <basic_lockable Mutex, class Q>
		static auto cancel(Mutex& mutex, Q& tasks, ::std::atomic<int>& count)
			noexcept(
				nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(tasks))
				&& noexcept(tasks.pop_front())
				&& noexcept(tasks.push_front(::std::declval<typename Q::pointer>()))) -> void
		{
			using RQP = requeue_policy::immediate;
			decltype(auto) q = RQP::get_queue(mutex, tasks);
			if (auto task = RQP::pop_if(mutex, q, [](auto t) noexcept -> bool { return t->cancel(); }); task)
			{
				--count;
			}
		}
	};

	struct all
	{
		template <class RQP, basic_lockable Mutex, class Q, class... Args>
		static auto run(Mutex& mutex, Q& tasks, ::std::atomic<int>& count, Args&&... args)
			noexcept(
				noexcept(RQP::get_queue(mutex, tasks))
				&& noexcept(RQP::pop(mutex, tasks))) -> void
		{
			decltype(auto) q = RQP::get_queue(mutex, tasks);
			for (auto task = RQP::pop(mutex, q); task; task = RQP::pop(mutex, q))
			{
				task->run(::std::forward<Args>(args)...);
				--count;
			}
		}

		template <basic_lockable Mutex, class Q>
		static auto cancel(Mutex& mutex, Q& tasks, ::std::atomic<int>& count)
			noexcept(
				noexcept(requeue_policy::deferred::get_queue(mutex, tasks))
				&& nothrow_basic_lockable<Mutex>
				&& noexcept(::std::empty(tasks))
				&& noexcept(tasks.pop_front())
				&& noexcept(tasks.push_back(::std::declval<typename Q::pointer>()))) -> void
		{
			using RQP = requeue_policy::deferred;
			auto q = RQP::get_queue(mutex, tasks);
			for (auto task = RQP::pop_if(mutex, q, [](auto t) noexcept -> bool { return t->cancel(); }, tasks);
				task;
				task = RQP::pop_if(mutex, q, [](auto t) noexcept -> bool { return t->cancel(); }, tasks))
			{
				--count;
			}
		}
	};
}

struct queue_at_front
{
	template <class List, class Task>
	constexpr static auto push(List& list, Task& task)
		noexcept(noexcept(list.push_front(::std::addressof(task)))) -> void
	{
		list.push_front(::std::addressof(task));
	}
};

struct queue_at_back
{
	template <class List, class Task>
	constexpr static auto push(List& list, Task& task)
		noexcept(noexcept(list.push_back(::std::addressof(task)))) -> void
	{
		list.push_back(::std::addressof(task));
	}
};

namespace _trigger
{
	template <class Rcvr, class Ops>
	struct op_state_base
	{
		[[nodiscard]] auto check_stopped() const noexcept -> bool
		{
			return ::stdexec::get_stop_token(::stdexec::get_env(as_derived()._rcvr)).stop_requested();
		}

		auto emplace_stop_cb() noexcept -> void
		{
			auto& self = as_derived();
			static_assert(noexcept(_stop_cb.emplace(
				::stdexec::get_stop_token(::stdexec::get_env(self._rcvr)),
				stop_callback_fn{ ::std::addressof(self) })),
				"stdexec requires operation_state::start to be noexcept: registering stop callback must be noexcept!");
			_stop_cb.emplace(
				::stdexec::get_stop_token(::stdexec::get_env(self._rcvr)),
				stop_callback_fn{ ::std::addressof(self) });
		}

		auto clear_stop_cb() noexcept -> void
		{
			_stop_cb.reset();
		}

		[[nodiscard]] auto is_cancelled_locked() const noexcept -> bool { return _cancelled; }
		auto mark_cancelled_locked() noexcept -> void { _cancelled = true; }

	private:
		[[nodiscard]] auto as_derived() noexcept -> Ops& { return static_cast<Ops&>(*this); }
		[[nodiscard]] auto as_derived() const noexcept -> Ops const& { return static_cast<Ops const&>(*this); }

		struct stop_callback_fn
		{
			// 注意：不得在回调内调用 clear_stop_cb()，否则同线程自析构 stop_callback 会死锁。
			auto operator()() const noexcept -> void
			{
				if (_ops->stop())
					_ops->complete_stopped();
			}
			Ops* _ops;
		};

		using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>;
		using stop_callback_t = ::stdexec::stop_callback_for_t<stop_token_t, stop_callback_fn>;

		bool _cancelled{ false };
		::std::optional<stop_callback_t> _stop_cb{};
	};

	template <class Rcvr, class Ops>
		requires ::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>>
	struct op_state_base<Rcvr, Ops>
	{
		[[nodiscard]] constexpr static auto check_stopped() noexcept -> bool { return false; }
		constexpr static auto emplace_stop_cb() noexcept -> void {}
		constexpr static auto clear_stop_cb() noexcept -> void {}
		[[nodiscard]] constexpr static auto is_cancelled_locked() noexcept -> bool { return false; }
		constexpr static auto mark_cancelled_locked() noexcept -> void {}
	};
}

// 生命周期约束：basic_trigger 实例必须活过所有已 start 且尚未完成的 op_state。
template <basic_lockable Mutex, class... Args>
class basic_trigger
{
public:
	using mutex_type = Mutex;
	using task_t = trigger_task<Args...>;
	using queue_t = ::NAGISA_NS::dsal::intrusive_list<task_t>;

private:
	queue_t _tasks{};
	::std::atomic<int> _task_count{};
#ifdef _MSC_VER
	[[msvc::no_unique_address]]
#else
	[[no_unique_address]]
#endif
	Mutex _mutex{};

	template <class QueuePolicy, class Rcvr>
	struct op_state final
		: _trigger::op_state_base<Rcvr, op_state<QueuePolicy, Rcvr>>
		, task_t
	{
		using operation_state_concept = ::stdexec::operation_state_t;

		template <class R>
			requires ::std::same_as<::std::remove_cvref_t<R>, Rcvr>
		constexpr explicit op_state(basic_trigger* trigger, R&& r)
			noexcept(::std::is_nothrow_constructible_v<Rcvr, R&&>)
			: _trigger{ trigger }
			, _rcvr{ ::std::forward<R>(r) }
		{}

		auto run(Args const&... args) noexcept -> void final
		{
			this->clear_stop_cb();
			::stdexec::set_value(::std::move(_rcvr), args...);
		}

		auto cancel() noexcept -> bool final
		{
			this->clear_stop_cb();
			complete_stopped();
			return true;
		}

		auto start() & noexcept -> void
		{
			// 注：::std::mutex::lock()/unlock() 在标准中未标 noexcept；按 stdexec 规范 start() 必须 noexcept，
			// 若底层锁抛出则 terminate。自定义无异常锁会自动保持全程 noexcept。
			if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>>)
			{
				_trigger->template enqueue<QueuePolicy>(*this);
			}
			else
			{
				if (this->check_stopped())
				{
					complete_stopped();
					return;
				}
				// 必须先注册 stop_cb，再在锁内检查 _cancelled 并入队：
				// 入队释放锁后 op_state 可能随时被其他线程 run/cancel 并销毁，之后绝不再访问 this。
				this->emplace_stop_cb();
				auto const cancelled = call_in_critical_section(_trigger->_mutex, [&]() noexcept -> bool {
					if (this->is_cancelled_locked())
						return true;
					auto const added = !::std::exchange(this->pending, true);
					if (added)
					{
						++_trigger->_task_count;
						QueuePolicy::push(_trigger->_tasks, static_cast<task_t&>(*this));
					}
					return false;
				});
				if (cancelled)
				{
					this->clear_stop_cb();
					complete_stopped();
				}
			}
		}

		auto stop() noexcept -> bool
		{
			// 不在此处 clear_stop_cb()：stop() 可能正运行在 stop_callback_fn 内部。
			// 锁异常语义同 start()（stop callback 必须 noexcept）。
			return call_in_critical_section(_trigger->_mutex, [&]() noexcept -> bool {
				this->mark_cancelled_locked();
				if (::std::exchange(this->pending, false))
				{
					_trigger->_tasks.remove(static_cast<task_t*>(this));
					--_trigger->_task_count;
					return true;
				}
				return false;
			});
		}

		auto complete_stopped() noexcept -> void
		{
			::stdexec::set_stopped(::std::move(_rcvr));
		}

		basic_trigger* _trigger;
#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Rcvr _rcvr;
	};

public:
	template <class QueuePolicy>
	class scheduler
	{
	public:
		using scheduler_concept = ::stdexec::scheduler_t;

		struct sender
		{
			using sender_concept = ::stdexec::sender_t;
			using completion_signatures = ::stdexec::completion_signatures<
				::stdexec::set_value_t(Args const&...),
				::stdexec::set_stopped_t()>;

			// 注：sizeof...(Args) == 0 时 scheduler 满足 ::stdexec::scheduler；
			// 带参 trigger 的 schedule() 发送 Args const&...，不满足标准 scheduler 对无参 set_value() 的要求。
			struct env
			{
				basic_trigger* _trigger;

				[[nodiscard]] constexpr auto query(::stdexec::get_completion_scheduler_t<::stdexec::set_value_t>) const noexcept -> scheduler
				{
					return scheduler{ _trigger };
				}

				[[nodiscard]] constexpr auto query(::stdexec::get_completion_scheduler_t<::stdexec::set_stopped_t>) const noexcept -> scheduler
				{
					return scheduler{ _trigger };
				}
			};

			basic_trigger* _trigger;

			[[nodiscard]] constexpr auto get_env() const noexcept -> env
			{
				return env{ _trigger };
			}

			template <::stdexec::receiver R>
			[[nodiscard]] constexpr auto connect(R&& r) const
				noexcept(::std::is_nothrow_constructible_v<op_state<QueuePolicy, ::std::remove_cvref_t<R>>, basic_trigger*, R&&>)
				-> op_state<QueuePolicy, ::std::remove_cvref_t<R>>
			{
				return op_state<QueuePolicy, ::std::remove_cvref_t<R>>{ _trigger, ::std::forward<R>(r) };
			}
		};

		basic_trigger* _trigger;

		[[nodiscard]] constexpr auto schedule() const noexcept -> sender
		{
			return sender{ _trigger };
		}

		[[nodiscard]] friend constexpr auto operator==(scheduler const&, scheduler const&) noexcept -> bool = default;
	};

	constexpr basic_trigger() noexcept(::std::is_nothrow_default_constructible_v<Mutex>) = default;
	basic_trigger(basic_trigger&&) = delete;
	auto operator=(basic_trigger&&) -> basic_trigger& = delete;

	template <class QueuePolicy>
	auto enqueue(task_t& t)
		noexcept(nothrow_basic_lockable<Mutex> && noexcept(QueuePolicy::push(_tasks, t))) -> bool
	{
		return call_in_critical_section(_mutex, [&]() noexcept(noexcept(QueuePolicy::push(_tasks, t))) -> bool {
			auto const added = !::std::exchange(t.pending, true);
			if (added)
			{
				++_task_count;
				QueuePolicy::push(_tasks, t);
			}
			return added;
		});
	}

	auto dequeue(task_t& t)
		noexcept(nothrow_basic_lockable<Mutex> && noexcept(_tasks.remove(::std::addressof(t)))) -> bool
	{
		return call_in_critical_section(_mutex, [&]() noexcept(noexcept(_tasks.remove(::std::addressof(t)))) -> bool {
			if (::std::exchange(t.pending, false))
			{
				_tasks.remove(::std::addressof(t));
				--_task_count;
				return true;
			}
			return false;
		});
	}

	template <class RQP = requeue_policy::deferred, class RunPolicy = run_policy::all, class... As>
	auto run(As&&... args)
		noexcept(noexcept(RunPolicy::template run<RQP>(_mutex, _tasks, _task_count, ::std::forward<As>(args)...))) -> void
	{
		static_assert((... && ::std::same_as<Args, ::std::remove_cvref_t<As>>));
		RunPolicy::template run<RQP>(_mutex, _tasks, _task_count, ::std::forward<As>(args)...);
	}

	template <class RQP = requeue_policy::deferred, class... As>
	auto run_one(As&&... args)
		noexcept(noexcept(run<RQP, run_policy::one>(::std::forward<As>(args)...))) -> void
	{
		run<RQP, run_policy::one>(::std::forward<As>(args)...);
	}

	template <class RunPolicy = run_policy::all>
	auto cancel()
		noexcept(noexcept(RunPolicy::cancel(_mutex, _tasks, _task_count))) -> void
	{
		RunPolicy::cancel(_mutex, _tasks, _task_count);
	}

	auto cancel_one()
		noexcept(noexcept(cancel<run_policy::one>())) -> void
	{
		cancel<run_policy::one>();
	}

	// 注意：run_policy::run 在 task->run() 返回后才 --_task_count，因此 empty() 表示队列为空且无任务正在执行。
	[[nodiscard]] auto empty() const noexcept -> bool
	{
		return _task_count.load(::std::memory_order_acquire) == 0;
	}

	[[nodiscard]] constexpr auto schedule() noexcept -> scheduler<queue_at_back>
	{
		return scheduler<queue_at_back>{ this };
	}

	[[nodiscard]] constexpr auto urgent_schedule() noexcept -> scheduler<queue_at_front>
	{
		return scheduler<queue_at_front>{ this };
	}
};

#if __has_include(<mutex>)
template <class... Args>
using trigger = basic_trigger<::std::mutex, Args...>;
#endif

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::trigger_task;
namespace run_policy = details::run_policy;
namespace requeue_policy = details::requeue_policy;
using details::queue_at_front;
using details::queue_at_back;
using details::basic_trigger;
#if __has_include(<mutex>)
using details::trigger;
#endif

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

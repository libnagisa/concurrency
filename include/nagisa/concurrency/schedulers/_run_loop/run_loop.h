#pragma once

#include "./atomic_intrusive_queue.h"
#include "./environment.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

// 从 stdexec::run_loop 迁移并参数化 WaitPolicy 的通用事件循环核心。
// 完整保留 __one_completion_scheduler、__get_completion_behavior_t 与 __execute_may_block_caller_t
// 查询，保持与 stdexec::run_loop 一致的调度器语义与零开销优化路径（零 FreeRTOS/ESP/std::thread 耦合）。
template <class WaitPolicy>
class run_loop_base {
public:
	run_loop_base() = default;
	run_loop_base(run_loop_base const&) = delete;
	run_loop_base& operator=(run_loop_base const&) = delete;
	run_loop_base(run_loop_base&&) = delete;
	run_loop_base& operator=(run_loop_base&&) = delete;

	~run_loop_base() noexcept {
		assert(_task_count.load(::std::memory_order_acquire) == 0);
	}

	void run() noexcept {
		// 先登记消费者句柄，再先尝试消费一次队列，避免 run() 启动前的入队通知丢失。
		_queue.attach_consumer();
		while (!_finishing.load(::std::memory_order_acquire)) {
			if (!execute_all()) {
				_queue.wait_for_item();
			}
		}
		// 退出前排空所有剩余及在飞任务，确保无悬垂引用。
		while (true) {
			if (execute_all()) {
				continue;
			}
			if (_task_count.load(::std::memory_order_acquire) == 0) {
				break;
			}
			_queue.yield();
		}
		_queue.detach_consumer();
	}

	void finish() noexcept {
		// 引用计数加 2：一份保护 finish() 自身未返回，另一份保护哨兵任务 _noop_task 执行完成。
		_task_count.fetch_add(2, ::std::memory_order_release);
		if (!_finishing.exchange(true, ::std::memory_order_acq_rel)) {
			_queue.push(&_noop_task);
			_task_count.fetch_sub(1, ::std::memory_order_release);
			return;
		}
		_task_count.fetch_sub(2, ::std::memory_order_release);
	}

	struct task {
		using execute_fn_t = void(task*) noexcept;

		constexpr task() = default;
		constexpr explicit task(execute_fn_t* execute_fn) noexcept
			: _execute_fn(execute_fn) {}

		task(task const&) = delete;
		task& operator=(task const&) = delete;
		task(task&&) = delete;
		task& operator=(task&&) = delete;

		constexpr void execute() noexcept {
			(*_execute_fn)(this);
		}

		execute_fn_t* _execute_fn = nullptr;
		task* _next = nullptr;
	};

	// 安全的 ISR 投递入口：统一维护 _task_count，避免外部直接操作 _queue 导致计数下溢。
	// 通过 always_inline + flatten 展平进调用方所在段（例如用户自定义的 IRAM_ATTR 中断函数），不依赖 IRAM_ATTR。
#if __has_cpp_attribute(gnu::always_inline)
	[[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
	[[msvc::forceinline]]
#endif
#if __has_cpp_attribute(gnu::flatten)
	[[gnu::flatten]]
#endif
	auto push_from_isr(task* t) noexcept -> bool
		requires isr_run_loop_wait_policy_for<WaitPolicy, task> {
#if __has_cpp_attribute(msvc::flatten)
		[[msvc::flatten]]
#endif
		{
			_task_count.fetch_add(1, ::std::memory_order_release);
			return _queue.push_from_isr(t);
		}
	}

	template <class Rcvr>
	struct opstate_t : task {
		::std::atomic<::std::size_t>* _task_count;
		atomic_intrusive_queue<&task::_next, WaitPolicy>* _queue;
		Rcvr _rcvr;

		static constexpr void execute_impl(task* p) noexcept {
			static_assert(noexcept(::stdexec::get_stop_token(::std::declval<::stdexec::env_of_t<Rcvr>>()).stop_requested()));
			auto& rcvr = static_cast<opstate_t*>(p)->_rcvr;

			if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>>) {
				::stdexec::set_value(static_cast<Rcvr&&>(rcvr));
			} else if (::stdexec::get_stop_token(::stdexec::get_env(rcvr)).stop_requested()) {
				::stdexec::set_stopped(static_cast<Rcvr&&>(rcvr));
			} else {
				::stdexec::set_value(static_cast<Rcvr&&>(rcvr));
			}
		}

		constexpr explicit opstate_t(
			::std::atomic<::std::size_t>* task_count,
			atomic_intrusive_queue<&task::_next, WaitPolicy>* queue,
			Rcvr rcvr) noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
			: task{&execute_impl}
			, _task_count(task_count)
			, _queue(queue)
			, _rcvr(static_cast<Rcvr&&>(rcvr)) {}

		constexpr void start() noexcept {
			_task_count->fetch_add(1, ::std::memory_order_release);
			_queue->push(this);
		}
	};

	constexpr bool execute_all() noexcept {
		auto queue = _queue.pop_all();

		auto it = queue.begin();
		if (it == queue.end()) {
			return false;
		}

		::std::size_t task_count = 0;

		do {
			// 先推进迭代器再执行，防止 execute() 内部销毁当前节点。
			auto prev = it++;
			(*prev)->execute();
			++task_count;
		} while (it != queue.end());

		queue.clear();
		_task_count.fetch_sub(task_count, ::std::memory_order_release);
		return true;
	}

	static constexpr void noop(task*) noexcept {}

protected:
	::std::atomic<::std::size_t> _task_count{0};
	::std::atomic<bool> _finishing{false};
	atomic_intrusive_queue<&task::_next, WaitPolicy> _queue{};
	task _noop_task{&noop};
};

template <class Derived, class Env, class WaitPolicy>
struct basic_run_loop : run_loop_base<WaitPolicy> {
	using base_type = run_loop_base<WaitPolicy>;

	struct attrs_t {
		// 无论以何种通道完成，该操作均在当前 run_loop 上完成。
		static constexpr bool __one_completion_scheduler = true;

		[[nodiscard]]
		constexpr auto query(::stdexec::get_completion_scheduler_t<::stdexec::set_value_t>) const noexcept;
		[[nodiscard]]
		constexpr auto query(::stdexec::get_completion_scheduler_t<::stdexec::set_stopped_t>) const noexcept;

		[[nodiscard]]
		constexpr auto query(::stdexec::get_completion_domain_t<::stdexec::set_value_t>) const noexcept;
		[[nodiscard]]
		constexpr auto query(::stdexec::get_completion_domain_t<::stdexec::set_stopped_t>) const noexcept;

		[[nodiscard]]
		constexpr auto query(::stdexec::__get_completion_behavior_t<::stdexec::set_value_t>) const noexcept {
			return ::stdexec::__completion_behavior::__asynchronous;
		}
		[[nodiscard]]
		constexpr auto query(::stdexec::__get_completion_behavior_t<::stdexec::set_stopped_t>) const noexcept {
			return ::stdexec::__completion_behavior::__asynchronous;
		}

		[[nodiscard]]
		constexpr auto query(::stdexec::__execute_may_block_caller_t) const noexcept {
			return false;
		}

		basic_run_loop* _loop;
	};

	class scheduler_base : attrs_t {
	protected:
		constexpr explicit scheduler_base(basic_run_loop* loop) noexcept
			: attrs_t{loop} {}

	public:
		using scheduler_concept = ::stdexec::scheduler_t;

		struct sndr_t {
			using sender_concept = ::stdexec::sender_t;

			template <class Rcvr>
			[[nodiscard]]
			constexpr auto connect(Rcvr rcvr) const noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
				-> typename base_type::template opstate_t<Rcvr> {
				return typename base_type::template opstate_t<Rcvr>{
					&_loop->_task_count, &_loop->_queue, static_cast<Rcvr&&>(rcvr)};
			}

			template <class, class RcvrEnv>
			[[nodiscard]]
			static consteval auto get_completion_signatures() noexcept {
				if constexpr (::stdexec::unstoppable_token<::stdexec::stop_token_of_t<RcvrEnv>>) {
					return ::stdexec::completion_signatures<::stdexec::set_value_t()>{};
				} else {
					return ::stdexec::completion_signatures<::stdexec::set_value_t(), ::stdexec::set_stopped_t()>{};
				}
			}

			[[nodiscard]]
			constexpr auto get_env() const noexcept -> attrs_t {
				return attrs_t{_loop};
			}

		private:
			friend scheduler_base;
			constexpr explicit sndr_t(basic_run_loop* loop) noexcept
				: _loop(loop) {}

			basic_run_loop* _loop;
		};

		[[nodiscard]]
		constexpr auto schedule() const noexcept -> sndr_t {
			return sndr_t{this->_loop};
		}

		using attrs_t::query;

		[[nodiscard]]
		constexpr auto query(::stdexec::get_forward_progress_guarantee_t) const noexcept
			-> ::stdexec::forward_progress_guarantee {
			return ::stdexec::forward_progress_guarantee::parallel;
		}

		[[nodiscard]]
		friend constexpr bool operator==(scheduler_base const& a, scheduler_base const& b) noexcept {
			return a._loop == b._loop;
		}

		[[nodiscard]]
		friend constexpr bool operator!=(scheduler_base const& a, scheduler_base const& b) noexcept {
			return a._loop != b._loop;
		}
	};

private:
	friend Derived;

	basic_run_loop() = default;

	constexpr explicit basic_run_loop(Env env) noexcept
		: _env{static_cast<Env&&>(env)} {}

public:
	[[nodiscard]]
	constexpr auto get_scheduler() noexcept {
		return typename Derived::scheduler{this};
	}

	[[nodiscard]]
	constexpr auto get_env() const noexcept -> Env const& {
		return _env;
	}

private:
	Env _env{};
};

template <class Derived, class Env, class WaitPolicy>
constexpr auto basic_run_loop<Derived, Env, WaitPolicy>::attrs_t::query(
	::stdexec::get_completion_scheduler_t<::stdexec::set_value_t>) const noexcept {
	if constexpr (requires { ::stdexec::get_start_scheduler(_loop->_env); }) {
		return ::stdexec::get_start_scheduler(_loop->_env);
	} else {
		return typename Derived::scheduler{_loop};
	}
}

template <class Derived, class Env, class WaitPolicy>
constexpr auto basic_run_loop<Derived, Env, WaitPolicy>::attrs_t::query(
	::stdexec::get_completion_scheduler_t<::stdexec::set_stopped_t>) const noexcept {
	return query(::stdexec::get_completion_scheduler<::stdexec::set_value_t>);
}

template <class Derived, class Env, class WaitPolicy>
constexpr auto basic_run_loop<Derived, Env, WaitPolicy>::attrs_t::query(
	::stdexec::get_completion_domain_t<::stdexec::set_value_t>) const noexcept {
	if constexpr (requires { ::stdexec::get_domain(_loop->_env); }) {
		return ::std::remove_cvref_t<decltype(::stdexec::get_domain(_loop->_env))>{};
	} else {
		return ::stdexec::default_domain{};
	}
}

template <class Derived, class Env, class WaitPolicy>
constexpr auto basic_run_loop<Derived, Env, WaitPolicy>::attrs_t::query(
	::stdexec::get_completion_domain_t<::stdexec::set_stopped_t>) const noexcept {
	return query(::stdexec::get_completion_domain<::stdexec::set_value_t>);
}

NAGISA_BUILD_LIB_DETAIL_END

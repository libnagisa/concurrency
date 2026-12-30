#pragma once

// 核心序列排空引擎层（push_sequence_engine）：
// 负责所有缓冲型推送源（from_callback 与 basic_channel::as_sequence）共用的状态机与并发不变式，
// 而将“回调注册/注销围栏”或“阻塞生产者唤醒”留给派生类通过零开销 CRTP 钩子实现。
//
// 核心架构取舍：
//   1. “锁内决策枚举 -> 锁外 switch 分派”两段式循环：
//      call_in_critical_section 是作用域锁，绝不能在持锁期间调用任何用户代码（set_next /
//      connect / start / ~next_op / stop_cb.reset / unregister / set_*），否则会触发锁重入或自死锁。
//   2. `draining` 接力标志实现 O(1) 栈深且无 thread_local：
//      任意时刻至多一个线程持有 draining == true；若 next_op 在 start() 内同步完成，
//      on_next_completed 看到 draining == true 仅清除 next_op_active 并返回，由外层 while 循环
//      继续弹出下一元素，彻底消除递归爆栈，同时确保活跃的 drain 栈帧退出前不会提前终结。
//   3. 单调递增的终态优先级格（term_kind）：
//      上游 EOF/错误、下游中断、外部 stop_token 可在任意线程竞态到达，高优先级终态可覆盖低优先级
//      终态而绝不回退，且仅允许一个线程通过 terminal_claimed 抢占唯一的终态发送权。

#include "./policies.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// term_kind：序列终态原因及其严格单调优先级格（数值越大优先级越高）：
	//   none (0) < eof (1) < error (2) < downstream_break (3) < token_stop (4)
	// 上游回调、下游 next_op 完成和外部 stop_token 可并发到达；单调递增格保证高优先级终态
	// （如 stop_token 取消）可覆盖低优先级终态（如正在排空队列的 eof）而绝不回退。
	enum class term_kind : ::std::uint8_t
	{
		// 尚未进入终态：流正常运行，继续接收并排空元素。
		none = 0,
		// 上游正常结束（set_done）：不再接收新元素，但会先排空缓冲区内已有元素再发 set_value()。
		eof = 1,
		// 发生序列级错误（上游 set_error 或内部异常）：按 stream_error 策略决定先排空或立即清空，最终发 set_error(e)。
		error = 2,
		// 下游主动中断（next_op 返回 set_stopped，如 take(N) 达上限）：立即清空队列，
		// 最终按序列协议调用 set_value_unless_stopped()（未取消时发 set_value，已取消时发 set_stopped）。
		downstream_break = 3,
		// 外部 stop_token 请求取消：最高优先级，立即清空队列，待活跃 next_op 销毁后发 set_stopped()。
		token_stop = 4,
	};

	// 计算 op_state 中存储的完整错误类型列表：
	// 合并用户声明的 ErrorList 与 ExceptionPolicy::extra_error_list（默认为空；引入 exception.h 后为 std::exception_ptr）。
	template <class ExceptionPolicy, class ErrorList>
	using full_error_list_t = concat_unique_list_t<ErrorList, typename ExceptionPolicy::extra_error_list>;

	template <class FullErrorList>
	struct error_slot
	{
		using variant_t = variant_from_list_t<FullErrorList>;
		::std::optional<variant_t> storage{};

		template <class E>
		auto emplace(E&& e) noexcept(::std::is_nothrow_constructible_v<variant_t, E&&>) -> void
		{
			storage.emplace(::std::forward<E>(e));
		}

		[[nodiscard]] auto has_value() const noexcept -> bool { return storage.has_value(); }

		template <class Rcvr>
		auto emit(Rcvr&& rcvr) noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(storage.has_value());
			::std::visit(
				[&rcvr](auto&& err) noexcept {
					::stdexec::set_error(static_cast<Rcvr&&>(rcvr), ::std::move(err));
				},
				::std::move(*storage));
		}
	};

	template <>
	struct error_slot<type_list<>>
	{
		[[nodiscard]] constexpr auto has_value() const noexcept -> bool { return false; }

		template <class Rcvr>
		auto emit(Rcvr&&) noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "error_slot<empty>::emit() unreachable");
			::std::unreachable();
		}
	};

	// 推送排空核心状态（所有字段读写均严格受临界区保护）
	template <class FullErrorList>
	struct push_drain_state
	{
		bool next_op_active{ false };   // true 表示当前有一个活跃的 next_op 正在执行（保证至多 1 个）
		bool draining{ false };         // true 表示当前有某个线程持有排空循环执行权（防止重入与提前销毁）
		bool terminal_claimed{ false }; // true 表示已有线程抢占了唯一一次终态 set_* 发送权
		term_kind term{ term_kind::none };
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS error_slot<FullErrorList> error{};

		// 上游 set_done()：仅在尚未进入终态（term == none）时接收。
		auto record_upstream_eof() noexcept -> bool
		{
			if (term != term_kind::none)
				return false;
			term = term_kind::eof;
			return true;
		}

		// 上游 set_error(E)：仅在尚未进入终态（term == none）时接收。
		template <class E>
		auto record_upstream_error(E&& e)
			noexcept(noexcept(error.emplace(::std::forward<E>(e)))) -> bool
		{
			if (term != term_kind::none)
				return false;
			error.emplace(::std::forward<E>(e));
			term = term_kind::error;
			return true;
		}

		// 内部/协议异常（registrar、set_next、connect、可抛异常的 pop）：
		// 仅当 term < error 时升级为 error（绝不重复构造 error，也绝不覆盖 downstream_break / token_stop）。
		template <class E>
		auto record_internal_error(E&& e) noexcept -> void
		{
			if (static_cast<::std::uint8_t>(term) < static_cast<::std::uint8_t>(term_kind::error))
			{
				error.emplace(::std::forward<E>(e));
				term = term_kind::error;
			}
		}

		// 下游 next_op 返回 set_stopped() 时调用。
		auto record_downstream_break() noexcept -> void
		{
			if (static_cast<::std::uint8_t>(term) < static_cast<::std::uint8_t>(term_kind::downstream_break))
			{
				term = term_kind::downstream_break;
			}
		}

		// 外部 stop_token 请求取消时调用（最高优先级）。
		auto record_token_stop() noexcept -> void
		{
			term = term_kind::token_stop;
		}
	};

	// drain_hook_action：终态清理钩子（on_terminating_locked）返回给排空循环的锁外动作指示。
	// 由于 call_in_critical_section 为作用域锁，可能阻塞或触发用户回调的注销操作必须在退出临界区后执行。
	enum class drain_hook_action : ::std::uint8_t
	{
		// 清理与注销围栏已全部就绪，排空循环可直接抢占终态权并发送最终 set_* 信号。
		ready_to_finalize = 0,
		// 暂不可终结（例如仍在 register() 内部，或异步/卸载注销正在执行中），
		// 排空循环应释放 draining 标志并挂起退出，待对应事件完成时重新唤醒排空循环。
		park,
		// 需在锁外同步执行清理/注销（如 sync_fenced、shared_unfenced 或非回调线程上的 offload）。
		run_sync_cleanup,
		// 需在锁外启动卸载调度器上的注销任务（sync_fenced_offload 命中回调/取消/always 条件）。
		run_offload_cleanup,
		// 需在锁外发起异步注销围栏（async_fenced），并等待其完成回调再次唤醒排空循环。
		run_async_cleanup,
	};

	// stop_callback_slot<Rcvr, Op>：
	// 统一封装 stop_token 挂接与不可取消令牌的零开销退化（供 push_sequence_engine、
	// from_inline_callback、from_blocking_callback 共同复用）。
	// Op 需提供 `auto on_stop_requested() noexcept -> void`。
	template <class Rcvr, class Op>
	class stop_callback_slot
	{
	public:
		using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>;
		static constexpr bool is_unstoppable = ::stdexec::unstoppable_token<stop_token_t>;

		struct callback_fn
		{
			Op* _op;
			auto operator()() const noexcept -> void { _op->on_stop_requested(); }
		};

		using storage_t = ::std::conditional_t<
			is_unstoppable,
			no_stop_callback,
			::std::optional<::stdexec::stop_callback_for_t<stop_token_t, callback_fn>>>;

		[[nodiscard]] static auto stop_requested(Rcvr const& rcvr) noexcept -> bool
		{
			if constexpr (is_unstoppable)
				return false;
			else
				return ::stdexec::get_stop_token(::stdexec::get_env(rcvr)).stop_requested();
		}

		auto emplace(Rcvr const& rcvr, Op* op) noexcept -> void
		{
			if constexpr (!is_unstoppable)
			{
				static_assert(
					noexcept(_storage.emplace(::stdexec::get_stop_token(::stdexec::get_env(rcvr)), callback_fn{ op })),
					"stdexec requires stop_callback construction to be noexcept");
				_storage.emplace(::stdexec::get_stop_token(::stdexec::get_env(rcvr)), callback_fn{ op });
			}
		}

		auto reset() noexcept -> void
		{
			if constexpr (!is_unstoppable)
				_storage.reset();
		}

	private:
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS storage_t _storage{};
	};

	// 发送序列终态的共享收尾逻辑：
	// 必须在发出 set_* 之前无条件 reset stop_slot（同步汇合可能并发触发的 stop_callback，
	// 防止下游立即析构 op_state 时产生 UAF）。返回后调用方绝不可再触碰 op_state。
	template <class Rcvr, class Op, class FullErrorList>
	auto finalize_sequence_terminal(
		stop_callback_slot<Rcvr, Op>& stop_slot,
		Rcvr& rcvr,
		push_drain_state<FullErrorList>& state,
		term_kind final_term) noexcept -> void
	{
		stop_slot.reset();
		switch (final_term)
		{
		case term_kind::eof:
			::stdexec::set_value(::std::move(rcvr));
			return;

		case term_kind::error:
			state.error.emit(::std::move(rcvr));
			return;

		case term_kind::downstream_break:
			set_value_unless_stopped(::std::move(rcvr));
			return;

		case term_kind::token_stop:
			if constexpr (!stop_callback_slot<Rcvr, Op>::is_unstoppable)
			{
				::stdexec::set_stopped(::std::move(rcvr));
			}
			else
			{
				NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "token_stop unreachable on unstoppable receiver");
				::std::unreachable();
			}
			return;

		case term_kind::none:
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "finalize_sequence_terminal called with term_kind::none");
			::std::unreachable();
		}
	}

	// CRTP 序列排空引擎：Derived 提供 with_lock / queue / drain_state / rcvr，
	// 并按需覆写 on_item_popped_* / on_closed_* / on_terminating_locked / run_hook_action 钩子。
	template <
		class Derived,
		class Rcvr,
		class ItemSender,
		class ItemPayload,
		class FullErrorList,
		class ExceptionPolicy,
		bool IsDrainThenError>
	class push_sequence_engine
	{
	public:
		using stop_slot_t = stop_callback_slot<Rcvr, push_sequence_engine>;
		using stop_token_t = typename stop_slot_t::stop_token_t;
		static constexpr bool is_unstoppable = stop_slot_t::is_unstoppable;
		static constexpr bool is_void_item = ::std::is_void_v<ItemPayload>;
		static constexpr bool has_exception_handling = ExceptionPolicy::enabled;

		friend typename stop_slot_t::callback_fn;

		struct next_receiver
		{
			using receiver_concept = ::stdexec::receiver_t;

			Derived* _op;

			auto set_value() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁包含 *this 的 _next_op 之前拷贝指针！
				op->_next_op.destroy();
				op->on_next_completed(false);
			}

			auto set_stopped() && noexcept -> void
			{
				auto* op = _op; // 必须在销毁包含 *this 的 _next_op 之前拷贝指针！
				op->_next_op.destroy();
				op->on_next_completed(true);
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr const&>
			{
				return ::stdexec::get_env(_op->rcvr());
			}
		};

		using next_sender_t = ::exec::next_sender_of_t<Rcvr, ItemSender>;
		using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_receiver>;

		static constexpr bool is_nothrow_launch =
			noexcept(::exec::set_next(::std::declval<Rcvr&>(), ::std::declval<ItemSender>()))
			&& noexcept(::stdexec::connect(::std::declval<next_sender_t>(), ::std::declval<next_receiver>()));

	protected:
		storage_slot<next_op_t> _next_op{};
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS stop_slot_t _stop_slot{};

		[[nodiscard]] constexpr auto self() noexcept -> Derived& { return static_cast<Derived&>(*this); }
		[[nodiscard]] constexpr auto self() const noexcept -> Derived const& { return static_cast<Derived const&>(*this); }

		// 默认零开销钩子（需要时由 Derived 覆写）
		struct no_wakeup_t {};
		constexpr auto on_item_popped_locked() noexcept -> no_wakeup_t { return {}; }
		constexpr auto on_item_popped_unlocked(no_wakeup_t&) noexcept -> void {}
		constexpr auto on_closed_locked() noexcept -> no_wakeup_t { return {}; }
		constexpr auto on_closed_unlocked(no_wakeup_t&) noexcept -> void {}
		constexpr auto on_terminating_locked(bool, bool) noexcept -> drain_hook_action
		{
			return drain_hook_action::ready_to_finalize;
		}
		constexpr auto run_hook_action(drain_hook_action, bool, bool) noexcept -> bool
		{
			return false;
		}

		[[nodiscard]] auto check_stop_requested() const noexcept -> bool
		{
			return stop_slot_t::stop_requested(self().rcvr());
		}

		auto emplace_stop_cb() noexcept -> void
		{
			_stop_slot.emplace(self().rcvr(), this);
		}

		auto reset_stop_cb() noexcept -> void
		{
			_stop_slot.reset();
		}

		// 由 next_receiver 在 _next_op.destroy() 之后调用
		auto on_next_completed(bool is_stopped) noexcept -> void
		{
			using close_wakeup_t = decltype(self().on_closed_locked());
			struct res_t
			{
				bool enter_drain{ false };
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS close_wakeup_t close_wake{};
			};

			auto res = self().with_lock([&]() noexcept -> res_t {
				auto& st = self().drain_state();
				st.next_op_active = false;
				close_wakeup_t cw{};
				if (is_stopped)
				{
					st.record_downstream_break();
					self().queue().clear();
					cw = self().on_closed_locked();
				}
				if (st.draining)
					return { false, ::std::move(cw) };
				st.draining = true;
				return { true, ::std::move(cw) };
			});

			self().on_closed_unlocked(res.close_wake);
			if (res.enter_drain)
				drain(/*from_callback=*/false, /*from_stop_cb=*/false);
		}

		// 当 seq_rcvr 的 stop_token 被触发时由 stop_callback_fn 调用
		auto on_stop_requested() noexcept -> void
		{
			using close_wakeup_t = decltype(self().on_closed_locked());
			struct res_t
			{
				bool enter_drain{ false };
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS close_wakeup_t close_wake{};
			};

			auto res = self().with_lock([&]() noexcept -> res_t {
				auto& st = self().drain_state();
				if (st.terminal_claimed)
					return {};
				st.record_token_stop();
				self().queue().clear();
				auto cw = self().on_closed_locked();
				if (st.draining || st.next_op_active)
					return { false, ::std::move(cw) };
				st.draining = true;
				return { true, ::std::move(cw) };
			});

			self().on_closed_unlocked(res.close_wake);
			if (res.enter_drain)
				drain(/*from_callback=*/false, /*from_stop_cb=*/true);
		}

		// 启动单个元素的 _next_op（必须在释放锁后调用，且满足 next_op_active == true && draining == true）
		auto launch_item_unlocked(auto&& item_sender) noexcept -> void
		{
			bool const constructed = ExceptionPolicy::guard_bool(
				[&]() noexcept(is_nothrow_launch) {
					_next_op.construct_from([&]() noexcept(is_nothrow_launch) {
						return ::stdexec::connect(
							::exec::set_next(self().rcvr(), ::std::move(item_sender)),
							next_receiver{ ::std::addressof(self()) });
					});
				},
				[&](auto&& err) noexcept {
					using close_wakeup_t = decltype(self().on_closed_locked());
					auto cw = self().with_lock([&]() noexcept -> close_wakeup_t {
						auto& st = self().drain_state();
						st.next_op_active = false;
						st.record_internal_error(::std::move(err));
						self().queue().clear();
						return self().on_closed_locked();
					});
					self().on_closed_unlocked(cw);
				});

			if (constructed)
			{
				::stdexec::start(_next_op.get());
			}
		}

		// 直通交接入口：调用方已构造好首个元素，并持有 next_op_active == true && draining == true。
		auto drain_with_first_item(ItemSender&& first_sender, bool from_callback, bool from_stop_cb) noexcept -> void
		{
			launch_item_unlocked(::std::move(first_sender));
			drain(from_callback, from_stop_cb);
		}

		// 核心迭代排空循环（O(1) 栈深，基于作用域临界区）。
		// 前置条件：调用方已持有 draining == true。
		auto drain(bool from_callback, bool from_stop_cb) noexcept -> void
		{
			using pop_wakeup_t = decltype(self().on_item_popped_locked());
			using close_wakeup_t = decltype(self().on_closed_locked());

			// step_kind：单轮临界区决策后，需要在临界区外执行的下一步动作
			enum class step_kind : ::std::uint8_t
			{
				// 挂起退出：已有异步 next_op / 异步注销在飞，或队列空且尚未进入终态，
				// 锁内已清除 draining = false，本次直接 return 交由后续完成回调唤醒。
				park = 0,
				// 立即重检：锁内状态已变化（如 pop 抛异常并记录为 error），
				// 保持 draining = true，进入下一轮 while 循环处理终态注销。
				recheck,
				// 发射元素：锁内已从队列弹出元素并设置 next_op_active = true，
				// 锁外调用 launch_item_unlocked() 启动 _next_op，随后进入下一轮循环检查是否同步完成。
				launch,
				// 执行派生类钩子：锁内收到非 ready_to_finalize 的清理动作（同步/卸载/异步注销），
				// 锁外调用 run_hook_action() 执行清理，按其返回值决定继续循环还是挂起。
				hook,
				// 发送终态：锁内已抢占唯一的 terminal_claimed = true 且清除 draining = false，
				// 锁外无条件 reset stop_cb_ 并向下游接收器发送最终 set_value/set_error/set_stopped。
				finalize,
			};

			struct drain_step
			{
				step_kind kind{ step_kind::park };
				drain_hook_action hook_act{ drain_hook_action::park };
				term_kind final_term{ term_kind::none };
				storage_slot<ItemSender> item_sender{};
				bool has_item_sender{ false };
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS pop_wakeup_t pop_wake{};
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS close_wakeup_t close_wake{};

				~drain_step() noexcept
				{
					if (has_item_sender)
						item_sender.destroy();
				}
			};

			while (true)
			{
				drain_step step{};

				self().with_lock([&]() noexcept {
					auto& st = self().drain_state();
					auto& q = self().queue();

					if (st.next_op_active)
					{
						st.draining = false;
						step.kind = step_kind::park;
						return;
					}

					// 1. 判断是否需要继续排空队列中的下一个元素
					bool const allow_drain =
						(st.term == term_kind::none)
						|| (st.term == term_kind::eof)
						|| (st.term == term_kind::error && IsDrainThenError);

					if (allow_drain && !q.empty())
					{
						if (check_stop_requested())
						{
							st.record_token_stop();
							q.clear();
							step.close_wake = self().on_closed_locked();
						}
						else
						{
							using queue_t = ::std::remove_cvref_t<decltype(q)>;
							bool const popped = ExceptionPolicy::guard_bool(
								[&]() noexcept(queue_t::is_noexcept_pop) {
									if constexpr (is_void_item)
									{
										q.pop();
										step.item_sender.construct();
									}
									else
									{
										step.item_sender.construct(q.pop());
									}
								},
								[&](auto&& err) noexcept {
									st.record_internal_error(::std::move(err));
									q.clear();
									step.close_wake = self().on_closed_locked();
									step.kind = step_kind::recheck;
								});

							if (popped)
							{
								step.has_item_sender = true;
								step.pop_wake = self().on_item_popped_locked();
								st.next_op_active = true;
								step.kind = step_kind::launch;
							}
							return;
						}
					}

					// 2. 尚未进入终态时挂起排空循环
					if (st.term == term_kind::none)
					{
						st.draining = false;
						step.kind = step_kind::park;
						return;
					}

					// 3. 已进入终态、队列已排空或清空且 next_op_active == false：
					//    交由 Derived 钩子处理注销围栏或解绑。
					auto const act = self().on_terminating_locked(from_callback, from_stop_cb);
					if (act == drain_hook_action::park)
					{
						st.draining = false;
						step.kind = step_kind::park;
						return;
					}
					if (act != drain_hook_action::ready_to_finalize)
					{
						step.kind = step_kind::hook;
						step.hook_act = act;
						return;
					}

					// 4. 抢占终态发送权（确保仅发送一次）
					if (st.terminal_claimed)
					{
						st.draining = false;
						step.kind = step_kind::park;
						return;
					}
					st.terminal_claimed = true;
					st.draining = false;
					step.final_term = st.term;
					step.kind = step_kind::finalize;
				});

				// 在启动下一元素或发送终态之前，在锁外执行唤醒回调
				self().on_item_popped_unlocked(step.pop_wake);
				self().on_closed_unlocked(step.close_wake);

				switch (step.kind)
				{
				case step_kind::park:
					return;

				case step_kind::recheck:
					continue;

				case step_kind::launch:
					launch_item_unlocked(::std::move(step.item_sender.get()));
					continue;

				case step_kind::hook:
					if (!self().run_hook_action(step.hook_act, from_callback, from_stop_cb))
						return;
					continue;

				case step_kind::finalize:
					finalize_terminal(step.final_term);
					return;
				}
			}
		}

		auto finalize_terminal(term_kind final_term) noexcept -> void
		{
			finalize_sequence_terminal(_stop_slot, self().rcvr(), self().drain_state(), final_term);
		}
	};
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

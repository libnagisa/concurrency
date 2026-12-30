#pragma once

#include "./push_core.h"
#include "./environment.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	// basic_watch 整体设计思路（为什么不复用 basic_channel / latest_queue）：
	//  - channel 是单消费队列（取走即消耗），而 watch 是 1 对 N 有状态观测源：共享一份
	//    `_value + 单调 _version`，每个订阅者各自维护 `_seen_version` 游标。这样 N 个订阅者
	//    仅占 O(1) 值存储，且慢订阅者忙碌时天然按版本号合并中间更新，互不拖累、无需 N 份队列。
	//  - 为什么每个 subscriber_node 有两套链表指针（prev/next 与 _wake_next）：
	//    订阅者在被唤醒后仍需留在 `_subscribers` 中等待后续更新，不能像 channel waiter 那样
	//    从链表 pop 出来；因此 `set()`/`close()` 在锁内将空闲订阅者的 `_draining` 从 false
	//    置为 true，借此独占其 `_wake_next` 指针串成局部唤醒链，解锁后遍历唤醒，全程零堆分配。
	template <class T, class CriticalSection>
		requires (!::std::is_void_v<T>) && ::std::copy_constructible<T>
	class basic_watch
	{
	public:
		using value_type = T;
		using critical_section_type = CriticalSection;
		using item_sender_t = simple_value_item_sender<T>;

	private:
		struct subscriber_node
		{
			subscriber_node* prev{ nullptr };
			subscriber_node* next{ nullptr };
			// 仅用于锁外临时唤醒链：订阅者在被唤醒期间仍挂接在 _subscribers 中。
			subscriber_node* _wake_next{ nullptr };
			bool _linked{ false };
			bool _next_op_active{ false };
			bool _draining{ false };
			bool _terminal_claimed{ false };
			term_kind _term{ term_kind::none };
			::std::uint64_t _seen_version{ 0 };

			virtual auto kick_drain_unlocked() noexcept -> void = 0;

		protected:
			~subscriber_node() noexcept = default;
		};

		using subscriber_list_t = ::NAGISA_NS::dsal::intrusive_list<subscriber_node>;

		template <class Fn>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		auto with_lock(Fn&& fn)
			noexcept(noexcept(call_in_critical_section(::std::declval<CriticalSection&>(), ::std::forward<Fn>(fn))))
			-> decltype(auto)
		{
			return call_in_critical_section(_cs, ::std::forward<Fn>(fn));
		}

		auto link_subscriber_locked(subscriber_node& node) noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!node._linked);
			_subscribers.push_back(::std::addressof(node));
			node._linked = true;
		}

		auto unlink_subscriber_locked(subscriber_node& node) noexcept -> void
		{
			if (!node._linked)
				return;
			_subscribers.remove(::std::addressof(node));
			node._linked = false;
		}

		// 持锁收集所有空闲且需要推进的订阅者。
		// 将 _draining 从 false 置为 true 的线程独占该节点的 _wake_next 指针，
		// 直至对应订阅者的 drain() 循环挂起退出。
		[[nodiscard]] auto collect_idle_subscribers_locked(bool mark_eof) noexcept -> subscriber_node*
		{
			subscriber_node* wake_head = nullptr;
			subscriber_node** wake_tail = &wake_head;
			for (auto& node : _subscribers)
			{
				if (mark_eof && node._term == term_kind::none)
					node._term = term_kind::eof;

				if (!node._draining && !node._next_op_active)
				{
					bool const needs_wake =
						(node._term != term_kind::none) || (node._seen_version != _version);
					if (needs_wake)
					{
						node._draining = true;
						node._wake_next = nullptr;
						*wake_tail = ::std::addressof(node);
						wake_tail = &node._wake_next;
					}
				}
			}
			return wake_head;
		}

		static auto wake_subscribers_unlocked(subscriber_node* wake_head) noexcept -> void
		{
			for (auto* node = wake_head; node != nullptr;)
			{
				// 必须先保存 _wake_next 再调用 kick_drain_unlocked()，后者可能销毁当前节点。
				auto* next = node->_wake_next;
				node->_wake_next = nullptr;
				node->kick_drain_unlocked();
				node = next;
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS CriticalSection _cs{};
		T _value;
		::std::uint64_t _version{ 1 };
		bool _closed{ false };
		subscriber_list_t _subscribers{};

	public:
		constexpr basic_watch()
			noexcept(::std::is_nothrow_default_constructible_v<CriticalSection>
				&& ::std::is_nothrow_default_constructible_v<T>)
			requires ::std::default_initializable<CriticalSection> && ::std::default_initializable<T>
			: _value{}
		{}

		template <class U = T>
			requires (!::std::same_as<::std::remove_cvref_t<U>, basic_watch>)
				&& (!::std::same_as<::std::remove_cvref_t<U>, ::std::in_place_t>)
				&& (!::std::same_as<::std::remove_cvref_t<U>, CriticalSection>)
				&& ::std::default_initializable<CriticalSection>
				&& ::std::constructible_from<T, U&&>
		constexpr explicit basic_watch(U&& initial)
			noexcept(::std::is_nothrow_default_constructible_v<CriticalSection>
				&& ::std::is_nothrow_constructible_v<T, U&&>)
			: _value(::std::forward<U>(initial))
		{}

		template <class... Args>
			requires ::std::default_initializable<CriticalSection>
				&& ::std::constructible_from<T, Args&&...>
		constexpr explicit basic_watch(::std::in_place_t, Args&&... args)
			noexcept(::std::is_nothrow_default_constructible_v<CriticalSection>
				&& ::std::is_nothrow_constructible_v<T, Args&&...>)
			: _value(::std::forward<Args>(args)...)
		{}

		template <class... Args>
			requires ::std::move_constructible<CriticalSection>
				&& ::std::constructible_from<T, Args&&...>
		constexpr basic_watch(::std::in_place_t, CriticalSection cs, Args&&... args)
			noexcept(::std::is_nothrow_move_constructible_v<CriticalSection>
				&& ::std::is_nothrow_constructible_v<T, Args&&...>)
			: _cs{ ::std::move(cs) }
			, _value(::std::forward<Args>(args)...)
		{}

		basic_watch(basic_watch&&) = delete;
		basic_watch(basic_watch const&) = delete;
		auto operator=(basic_watch&&) -> basic_watch& = delete;
		auto operator=(basic_watch const&) -> basic_watch& = delete;

		~basic_watch() noexcept
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(_subscribers.empty() && "basic_watch destroyed with active subscribers");
		}

		template <class... Args>
			requires ::std::constructible_from<T, Args&&...>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto set(Args&&... args) -> bool
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				bool updated{ false };
				subscriber_node* wake_head{ nullptr };

				with_lock([&]() {
					if (_closed)
						return;
					if constexpr (sizeof...(Args) == 1 && (... && ::std::assignable_from<T&, Args&&>))
					{
						_value = (::std::forward<Args>(args), ...);
					}
					else
					{
						_value = T(::std::forward<Args>(args)...);
					}
					++_version;
					updated = true;
					wake_head = collect_idle_subscribers_locked(/*mark_eof=*/false);
				});

				wake_subscribers_unlocked(wake_head);
				return updated;
			}
		}

		// 在临界区内就地修改当前值。
		// 若 fn(T&) 返回 bool：仅当返回 true 时递增版本号并通知订阅者。
		// 若 fn(T&) 返回 void：总是递增版本号并通知订阅者。
		template <::std::invocable<T&> Fn>
		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto modify(Fn&& fn) -> bool
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				using ret_t = ::std::remove_cvref_t<::std::invoke_result_t<Fn, T&>>;
				bool modified{ false };
				subscriber_node* wake_head{ nullptr };

				with_lock([&]() {
					if (_closed)
						return;
					if constexpr (::std::is_same_v<ret_t, bool>)
					{
						if (!::std::invoke(::std::forward<Fn>(fn), _value))
							return;
					}
					else
					{
						::std::invoke(::std::forward<Fn>(fn), _value);
					}
					++_version;
					modified = true;
					wake_head = collect_idle_subscribers_locked(/*mark_eof=*/false);
				});

				wake_subscribers_unlocked(wake_head);
				return modified;
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		[[nodiscard]] auto get() -> T
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				return with_lock([this]() noexcept(::std::is_nothrow_copy_constructible_v<T>) -> T {
					return _value;
				});
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		[[nodiscard]] auto version() noexcept -> ::std::uint64_t
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				return with_lock([this]() noexcept { return _version; });
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		[[nodiscard]] auto is_closed() noexcept -> bool
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				return with_lock([this]() noexcept { return _closed; });
			}
		}

		NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
		NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
		auto close() noexcept -> bool
		{
			NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
			{
				bool closed_now{ false };
				subscriber_node* wake_head{ nullptr };

				with_lock([&]() noexcept {
					if (_closed)
						return;
					_closed = true;
					closed_now = true;
					wake_head = collect_idle_subscribers_locked(/*mark_eof=*/true);
				});

				if (!closed_now)
					return false;

				wake_subscribers_unlocked(wake_head);
				return true;
			}
		}

		template <class ExceptionPolicy>
		struct sequence_sender
		{
			using sender_concept = ::exec::sequence_sender_tag;
			using exc_error_list_t = typename ExceptionPolicy::extra_error_list;

			basic_watch* _watch;
			bool _emit_initial{ true };

			template <class Self, class... Env>
			[[nodiscard]] static consteval auto get_item_types() noexcept
				-> ::exec::item_types<item_sender_t>
			{
				return {};
			}

			template <class Self, class RcvrEnv>
			[[nodiscard]] static consteval auto get_completion_signatures() noexcept
			{
				return make_sequence_completion_signatures<RcvrEnv, ExceptionPolicy, type_list<>>();
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }

			template <class Rcvr>
			struct op_state final : subscriber_node
			{
				using operation_state_concept = ::stdexec::operation_state_t;
				using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>;
				static constexpr bool is_unstoppable = ::stdexec::unstoppable_token<stop_token_t>;
				static constexpr bool is_nothrow_copy = ::std::is_nothrow_copy_constructible_v<T>;

				struct next_receiver
				{
					using receiver_concept = ::stdexec::receiver_t;

					op_state* _op;

					auto set_value() && noexcept -> void
					{
						auto* op = _op; // 销毁 _next_op（内含 *this）前必须先拷贝 _op！
						op->_next_op.destroy();
						op->on_next_completed(false);
					}

					auto set_stopped() && noexcept -> void
					{
						auto* op = _op; // 销毁 _next_op（内含 *this）前必须先拷贝 _op！
						op->_next_op.destroy();
						op->on_next_completed(true);
					}

					[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr>
					{
						return ::stdexec::get_env(_op->_rcvr);
					}
				};

				using next_sender_t = ::exec::next_sender_of_t<Rcvr, item_sender_t>;
				using next_op_t = ::stdexec::connect_result_t<next_sender_t, next_receiver>;

				static constexpr bool is_nothrow_launch =
					noexcept(::exec::set_next(::std::declval<Rcvr&>(), ::std::declval<item_sender_t>()))
					&& noexcept(::stdexec::connect(::std::declval<next_sender_t>(), ::std::declval<next_receiver>()));

				struct stop_cb_fn
				{
					op_state* _op;
					auto operator()() const noexcept -> void
					{
						_op->on_stop_requested();
					}
				};

				using stop_cb_t = ::std::conditional_t<
					is_unstoppable,
					no_stop_callback,
					::stdexec::stop_callback_for_t<stop_token_t, stop_cb_fn>>;
				using stop_slot_t = ::std::conditional_t<is_unstoppable, no_stop_callback, ::std::optional<stop_cb_t>>;

				basic_watch* _watch;
				bool _emit_initial;
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
				storage_slot<next_op_t> _next_op{};
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS stop_slot_t _stop_cb{};
				NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS error_slot<exc_error_list_t> _error{};

				constexpr op_state(basic_watch* w, bool emit_initial, Rcvr rcvr)
					noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
					: _watch{ w }
					, _emit_initial{ emit_initial }
					, _rcvr{ ::std::move(rcvr) }
				{}

				op_state(op_state&&) = delete;
				op_state(op_state const&) = delete;
				auto operator=(op_state&&) -> op_state& = delete;
				auto operator=(op_state const&) -> op_state& = delete;

				[[nodiscard]] auto check_stop_requested() const noexcept -> bool
				{
					if constexpr (is_unstoppable)
						return false;
					else
						return ::stdexec::get_stop_token(::stdexec::get_env(_rcvr)).stop_requested();
				}

				auto kick_drain_unlocked() noexcept -> void final
				{
					drain();
				}

				auto on_next_completed(bool is_stopped) noexcept -> void
				{
					bool const enter = _watch->with_lock([this, is_stopped]() noexcept -> bool {
						this->_next_op_active = false;
						if (is_stopped)
						{
							if (static_cast<::std::uint8_t>(this->_term) < static_cast<::std::uint8_t>(term_kind::downstream_break))
								this->_term = term_kind::downstream_break;
						}
						if (this->_draining)
							return false;
						this->_draining = true;
						return true;
					});

					if (enter)
						drain();
				}

				auto on_stop_requested() noexcept -> void
				{
					bool const enter = _watch->with_lock([this]() noexcept -> bool {
						if (this->_terminal_claimed)
							return false;
						this->_term = term_kind::token_stop;
						if (this->_draining || this->_next_op_active)
							return false;
						this->_draining = true;
						return true;
					});

					if (enter)
						drain();
				}

				auto launch_item_unlocked(item_sender_t&& item) noexcept -> void
				{
					if constexpr (!ExceptionPolicy::enabled || is_nothrow_launch)
					{
						_next_op.construct_from([&]() noexcept {
							return ::stdexec::connect(
								::exec::set_next(_rcvr, ::std::move(item)),
								next_receiver{ this });
						});
						::stdexec::start(_next_op.get());
					}
					else
					{
						bool const ok = ExceptionPolicy::guard_bool(
							[&] {
								_next_op.construct_from([&] {
									return ::stdexec::connect(
										::exec::set_next(_rcvr, ::std::move(item)),
										next_receiver{ this });
								});
							},
							[&](auto&& err) noexcept {
								_watch->with_lock([&]() noexcept {
									this->_next_op_active = false;
									if (static_cast<::std::uint8_t>(this->_term) < static_cast<::std::uint8_t>(term_kind::error))
									{
										_error.emplace(::std::forward<decltype(err)>(err));
										this->_term = term_kind::error;
									}
								});
							});
						if (ok)
							::stdexec::start(_next_op.get());
					}
				}

				auto drain() noexcept -> void
				{
					// 单轮迭代排空循环的锁外执行动作枚举：
					// 由于 call_in_critical_section 是作用域锁，无法在持锁期间调用
					// set_next / start / set_value 等外部代码，因此每轮循环先在锁内决定
					// 下一步 step_kind，退出临界区后再执行：
					//  - park    ：暂无新版本且未终止（或 next_op 正在异步执行），释放 _draining 并挂起等待。
					//  - recheck ：锁内状态已更新（例如拷贝值抛异常或检测到 stop_token），继续下一轮判断。
					//  - launch  ：已拷贝最新 _watch->_value 并递增 _seen_version，在锁外启动下一条 next_op。
					//  - finalize：已 O(1) 摘除订阅者节点并抢占终态发送权，在锁外注销 stop_cb 并发送终态信号。
					enum class step_kind : ::std::uint8_t
					{
						park = 0,
						recheck,
						launch,
						finalize,
					};

					struct drain_step
					{
						step_kind kind{ step_kind::park };
						term_kind final_term{ term_kind::none };
						storage_slot<item_sender_t> item{};
						bool has_item{ false };

						~drain_step() noexcept
						{
							if (has_item)
								item.destroy();
						}
					};

					while (true)
					{
						drain_step step{};

						_watch->with_lock([&]() noexcept {
							if (this->_next_op_active)
							{
								this->_draining = false;
								step.kind = step_kind::park;
								return;
							}

							bool const allow_emit =
								(this->_term == term_kind::none) || (this->_term == term_kind::eof);

							if (allow_emit && this->_seen_version != _watch->_version)
							{
								if (check_stop_requested())
								{
									this->_term = term_kind::token_stop;
								}
								else
								{
									if constexpr (is_nothrow_copy || !ExceptionPolicy::enabled)
									{
										step.item.construct(_watch->_value);
										step.has_item = true;
										this->_seen_version = _watch->_version;
										this->_next_op_active = true;
										step.kind = step_kind::launch;
										return;
									}
									else
									{
										bool const ok = ExceptionPolicy::guard_bool(
											[&] { step.item.construct(_watch->_value); },
											[&](auto&& err) noexcept {
												if (static_cast<::std::uint8_t>(this->_term) < static_cast<::std::uint8_t>(term_kind::error))
												{
													_error.emplace(::std::forward<decltype(err)>(err));
													this->_term = term_kind::error;
												}
											});
										if (ok)
										{
											step.has_item = true;
											this->_seen_version = _watch->_version;
											this->_next_op_active = true;
											step.kind = step_kind::launch;
										}
										else
										{
											step.kind = step_kind::recheck;
										}
										return;
									}
								}
							}

							if (this->_term == term_kind::none)
							{
								this->_draining = false;
								step.kind = step_kind::park;
								return;
							}

							if (this->_terminal_claimed)
							{
								this->_draining = false;
								step.kind = step_kind::park;
								return;
							}

							_watch->unlink_subscriber_locked(*this);
							this->_terminal_claimed = true;
							this->_draining = false;
							step.final_term = this->_term;
							step.kind = step_kind::finalize;
						});

						switch (step.kind)
						{
						case step_kind::park:
							return;

						case step_kind::recheck:
							continue;

						case step_kind::launch:
							launch_item_unlocked(::std::move(step.item.get()));
							continue;

						case step_kind::finalize:
							finalize_terminal(step.final_term);
							return;
						}
					}
				}

				auto finalize_terminal(term_kind final_term) noexcept -> void
				{
					if constexpr (!is_unstoppable)
						_stop_cb.reset();

					switch (final_term)
					{
					case term_kind::eof:
						::stdexec::set_value(::std::move(_rcvr));
						return;

					case term_kind::error:
						if constexpr (ExceptionPolicy::enabled)
						{
							_error.emit(::std::move(_rcvr));
							return;
						}
						::std::unreachable();

					case term_kind::downstream_break:
						set_value_unless_stopped(::std::move(_rcvr));
						return;

					case term_kind::token_stop:
						if constexpr (!is_unstoppable)
						{
							::stdexec::set_stopped(::std::move(_rcvr));
							return;
						}
						::std::unreachable();

					case term_kind::none:
						NAGISA_CONCURRENCY_SEQUENCE_ASSERT(false && "finalize_terminal called with term_kind::none");
						::std::unreachable();
					}
				}

				auto start() & noexcept -> void
				{
					if constexpr (!is_unstoppable)
					{
						if (check_stop_requested())
						{
							::stdexec::set_stopped(::std::move(_rcvr));
							return;
						}
					}

					// 在注册 stop_cb 期间先持有 _draining == true，避免启动阶段竞态。
					this->_draining = true;
					if constexpr (!is_unstoppable)
					{
						_stop_cb.emplace(::stdexec::get_stop_token(::stdexec::get_env(_rcvr)), stop_cb_fn{ this });
					}

					_watch->with_lock([this]() noexcept {
						if (this->_term != term_kind::none)
							return;

						_watch->link_subscriber_locked(*this);
						this->_seen_version = _emit_initial ? ::std::uint64_t{ 0 } : _watch->_version;
						if (_watch->_closed)
							this->_term = term_kind::eof;
					});

					drain();
				}
			};

			template <::stdexec::receiver Rcvr>
			[[nodiscard]] constexpr auto subscribe(Rcvr rcvr) const
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
				-> op_state<Rcvr>
			{
				return op_state<Rcvr>{ _watch, _emit_initial, ::std::move(rcvr) };
			}
		};

		[[nodiscard]] constexpr auto as_sequence(bool emit_initial = true) noexcept
			-> sequence_sender<no_exception_policy>
		{
			return { this, emit_initial };
		}

		template <class ExceptionPolicy>
			requires is_exception_policy_v<ExceptionPolicy>
		[[nodiscard]] constexpr auto as_sequence(ExceptionPolicy, bool emit_initial = true) noexcept
			-> sequence_sender<ExceptionPolicy>
		{
			return { this, emit_initial };
		}
	};

	template <class T, class CriticalSection>
	using watch = basic_watch<T, CriticalSection>;
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

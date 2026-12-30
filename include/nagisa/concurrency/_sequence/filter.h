#pragma once

// filter 序列适配器实现：零堆分配条件过滤算子，默认无异常依赖（可按需传入 catch_exceptions）。
//
// 核心设计思路：
//   - 两阶段联合体复用存储（storage_u）：每个元素的处理严格分为“阶段 1：运行上游 item_op 求值并执行谓词”
//     与“阶段 2：将通过谓词的值物化到 filtered_item_sender 并运行下游 _down_op”，两者生命周期完全互斥，
//     通过 union + active_kind 实现单槽零堆复用；
//   - 只移动元素保护（invoke_pred）：优先以 const& 形态传给谓词，避免评估谓词时把 unique_ptr 等值移走；
//   - 防悬垂物化顺序：在析构 _item_op 之前先把实参构造进 filtered_item_sender，防止转发引用指向已销毁的 item_op；
//   - 异常槽零开销分层（filter_error_box）：无异常模式下为空基类；启用 catch_exceptions 时通过原子三态槽
//     （0=空 / 1=写入中 / 2=就绪）并发安全地记录下游 set_next/connect 抛出的首个异常，在序列收尾时上报。

#include "./push_core.h"
#include <nagisa/concurrency/environment.h>
#include "./macro_push.h"

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence_filter
{
	// 在不移走只移动（move-only）实参的前提下调用谓词：
	// 优先以 const& 传入，若不可调用则退化为左值引用传入。
	template <class Pred, class... Args>
	concept pred_invocable_const =
		::std::invocable<Pred&, ::std::remove_cvref_t<Args> const&...>
		&& ::std::convertible_to<
			::std::invoke_result_t<Pred&, ::std::remove_cvref_t<Args> const&...>,
			bool>;

	template <class Pred, class... Args>
	concept pred_invocable_lvalue =
		::std::invocable<Pred&, ::std::remove_reference_t<Args>&...>
		&& ::std::convertible_to<
			::std::invoke_result_t<Pred&, ::std::remove_reference_t<Args>&...>,
			bool>;

	template <class Pred, class... Args>
	concept pred_invocable = pred_invocable_const<Pred, Args...> || pred_invocable_lvalue<Pred, Args...>;

	template <class Pred, class... Args>
	constexpr auto pred_nothrow_v() noexcept -> bool
	{
		if constexpr (pred_invocable_const<Pred, Args...>)
		{
			return ::std::is_nothrow_invocable_v<Pred&, ::std::remove_cvref_t<Args> const&...>
				&& noexcept(static_cast<bool>(
					::std::invoke(
						::std::declval<Pred&>(),
						::std::declval<::std::remove_cvref_t<Args> const&>()...)));
		}
		else
		{
			return ::std::is_nothrow_invocable_v<Pred&, ::std::remove_reference_t<Args>&...>
				&& noexcept(static_cast<bool>(
					::std::invoke(
						::std::declval<Pred&>(),
						::std::declval<::std::remove_reference_t<Args>&>()...)));
		}
	}

	template <class Pred, class... Args>
	[[nodiscard]] constexpr auto invoke_pred(Pred& pred, Args&... args)
		noexcept(pred_nothrow_v<Pred, Args...>()) -> bool
	{
		if constexpr (pred_invocable_const<Pred, Args...>)
		{
			return static_cast<bool>(::std::invoke(
				pred,
				static_cast<::std::remove_cvref_t<Args> const&>(args)...));
		}
		else
		{
			return static_cast<bool>(::std::invoke(pred, args...));
		}
	}

	template <class Sig>
	struct normalize_sig;

	template <class... Args>
	struct normalize_sig<::stdexec::set_value_t(Args...)>
	{
		using type = ::stdexec::set_value_t(::std::decay_t<Args>...);
	};

	template <class E>
	struct normalize_sig<::stdexec::set_error_t(E)>
	{
		using type = ::stdexec::set_error_t(::std::decay_t<E>);
	};

	template <>
	struct normalize_sig<::stdexec::set_stopped_t()>
	{
		using type = ::stdexec::set_stopped_t();
	};

	template <class Pred, class Sig>
	struct sig_check_and_throw
	{
		static constexpr bool valid = true;
		static constexpr bool may_throw = false;
	};

	template <class Pred, class... Args>
	struct sig_check_and_throw<Pred, ::stdexec::set_value_t(Args...)>
	{
		static constexpr bool valid = pred_invocable<Pred, Args...>;
		static constexpr bool may_throw =
			!pred_nothrow_v<Pred, Args...>()
			|| !(... && ::std::is_nothrow_constructible_v<::std::decay_t<Args>, Args>);
	};

	template <class Pred, class E>
	struct sig_check_and_throw<Pred, ::stdexec::set_error_t(E)>
	{
		static constexpr bool valid = true;
		static constexpr bool may_throw = !::std::is_nothrow_constructible_v<::std::decay_t<E>, E>;
	};

	template <class Pred, class ExceptionPolicy, class Sigs>
	struct filtered_sigs_of;

	template <class Pred, class ExceptionPolicy, class... Sigs>
	struct filtered_sigs_of<Pred, ExceptionPolicy, ::stdexec::completion_signatures<Sigs...>>
	{
		static_assert(
			(... && sig_check_and_throw<Pred, Sigs>::valid),
			"nagisa::concurrency::filter: predicate is not invocable with item sender value types");

		static constexpr bool any_may_throw = (... || sig_check_and_throw<Pred, Sigs>::may_throw);

		using base_sigs = _sequence::unique_append_t<
			::stdexec::completion_signatures<>,
			_sequence::type_list<typename normalize_sig<Sigs>::type...>>;

		using extra_err_sigs = _sequence::unique_append_t<
			base_sigs,
			typename _sequence::error_sigs_from_list<typename ExceptionPolicy::extra_error_list>::type>;

		using type = ::std::conditional_t<
			ExceptionPolicy::enabled && any_may_throw,
			extra_err_sigs,
			base_sigs>;
	};

	template <class Tag, class... Args>
	struct tagged_tuple
	{
		using tag_t = Tag;
		::std::tuple<Args...> _values;

		template <class... Us>
		constexpr explicit tagged_tuple(Us&&... us)
			noexcept(::std::is_nothrow_constructible_v<::std::tuple<Args...>, Us&&...>)
			: _values{ ::std::forward<Us>(us)... }
		{}
	};

	template <class Sig>
	struct sig_to_tagged;

	template <class... Args>
	struct sig_to_tagged<::stdexec::set_value_t(Args...)>
	{
		using type = tagged_tuple<::stdexec::set_value_t, Args...>;
	};

	template <class E>
	struct sig_to_tagged<::stdexec::set_error_t(E)>
	{
		using type = tagged_tuple<::stdexec::set_error_t, E>;
	};

	template <>
	struct sig_to_tagged<::stdexec::set_stopped_t()>
	{
		using type = tagged_tuple<::stdexec::set_stopped_t>;
	};

	template <class Sigs>
	struct storage_variant_of;

	template <class... Sigs>
	struct storage_variant_of<::stdexec::completion_signatures<Sigs...>>
	{
		using type = _sequence::unique_append_t<
			::std::variant<::std::monostate>,
			_sequence::type_list<typename sig_to_tagged<Sigs>::type...>>;
	};

	template <class Sigs, class ItemRcvr>
	struct filtered_item_op
	{
		using operation_state_concept = ::stdexec::operation_state_tag;
		using storage_t = typename storage_variant_of<Sigs>::type;

		storage_t _storage;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS ItemRcvr _rcvr;

		constexpr filtered_item_op(storage_t&& storage, ItemRcvr&& rcvr)
			noexcept(
				::std::is_nothrow_move_constructible_v<storage_t>
				&& ::std::is_nothrow_move_constructible_v<ItemRcvr>)
			: _storage{ ::std::move(storage) }
			, _rcvr{ ::std::move(rcvr) }
		{}

		filtered_item_op(filtered_item_op&&) = delete;
		auto operator=(filtered_item_op&&) -> filtered_item_op& = delete;

		constexpr auto start() & noexcept -> void
		{
			::std::visit(
				[this]<class Entry>(Entry&& entry) noexcept -> void
				{
					if constexpr (!::std::same_as<::std::remove_cvref_t<Entry>, ::std::monostate>)
					{
						using tag_t = typename ::std::remove_cvref_t<Entry>::tag_t;
						::std::apply(
							[this](auto&&... args) noexcept -> void
							{
								tag_t{}(::std::move(_rcvr), ::std::forward<decltype(args)>(args)...);
							},
							::std::move(entry._values));
					}
				},
				::std::move(_storage));
		}
	};

	template <class Sigs>
	struct filtered_item_sender
	{
		using sender_concept = ::stdexec::sender_tag;
		using completion_signatures = Sigs;
		using storage_t = typename storage_variant_of<Sigs>::type;

		storage_t _storage{};

		template <class Tag, class... Args>
		[[nodiscard]] constexpr static auto make(Tag, Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<
				tagged_tuple<Tag, ::std::decay_t<Args>...>,
				Args&&...>)
			-> filtered_item_sender
		{
			using entry_t = tagged_tuple<Tag, ::std::decay_t<Args>...>;
			return filtered_item_sender{
				storage_t{ ::std::in_place_type<entry_t>, ::std::forward<Args>(args)... }
			};
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<>
		{
			return {};
		}

		template <::stdexec::receiver ItemRcvr>
		[[nodiscard]] constexpr auto connect(ItemRcvr rcvr) &&
			noexcept(::std::is_nothrow_constructible_v<
				filtered_item_op<Sigs, ItemRcvr>,
				storage_t&&,
				ItemRcvr&&>)
			-> filtered_item_op<Sigs, ItemRcvr>
		{
			return { ::std::move(_storage), ::std::move(rcvr) };
		}
	};

	template <class ExceptionPolicy, bool Enabled = ExceptionPolicy::enabled>
	struct filter_error_box
	{
		// 默认无异常模式：空基类零存储开销
		template <class E>
		static constexpr auto store_error(E&&) noexcept -> void {}
		[[nodiscard]] static constexpr auto has_error() noexcept -> bool { return false; }
		template <class Rcvr>
		static constexpr auto emit_error(Rcvr&&) noexcept -> void {}
	};

	template <class ExceptionPolicy>
	struct filter_error_box<ExceptionPolicy, true>
	{
		// 异常捕获模式：原子三态槽（0 = 空，1 = 写入中，2 = 已就绪），仅记录首个错误
		::std::atomic<int> _error_state{ 0 };
		_sequence::error_slot<typename ExceptionPolicy::extra_error_list> _error{};

		template <class E>
		auto store_error(E&& err) noexcept -> void
		{
			int expected = 0;
			if (_error_state.compare_exchange_strong(
					expected, 1, ::std::memory_order_relaxed))
			{
				_error.emplace(::std::forward<E>(err));
				_error_state.store(2, ::std::memory_order_release);
			}
		}

		[[nodiscard]] auto has_error() const noexcept -> bool
		{
			return _error_state.load(::std::memory_order_acquire) == 2;
		}

		template <class Rcvr>
		auto emit_error(Rcvr&& rcvr) noexcept -> void
		{
			_error.emit(::std::forward<Rcvr>(rcvr));
		}
	};

	template <class Rcvr, class Pred, class ExceptionPolicy>
	struct filter_state_base : filter_error_box<ExceptionPolicy>
	{
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Pred _pred;

		template <class R, class P>
		constexpr filter_state_base(R&& r, P&& p)
			noexcept(::std::is_nothrow_constructible_v<Rcvr, R&&> && ::std::is_nothrow_constructible_v<Pred, P&&>)
			: _rcvr(::std::forward<R>(r))
			, _pred(::std::forward<P>(p))
		{}
	};

	// filter 的单项 next 操作状态：
	// 用 union 原地复用上游 item_op 与下游 next_op 的存储空间（两者生命周期严格不重叠），零堆分配。
	template <class Item, class Rcvr, class Pred, class UpNextRcvr, class ExceptionPolicy>
	struct filter_next_op
	{
		using operation_state_concept = ::stdexec::operation_state_tag;
		using state_t = filter_state_base<Rcvr, Pred, ExceptionPolicy>;
		using env_t = ::stdexec::env_of_t<Rcvr>;
		using item_sigs_t = decltype(::stdexec::get_completion_signatures<Item, env_t>());
		using filtered_sigs_t = typename filtered_sigs_of<Pred, ExceptionPolicy, item_sigs_t>::type;
		using filtered_item_t = filtered_item_sender<filtered_sigs_t>;
		using down_next_sender_t = ::exec::next_sender_of_t<Rcvr, filtered_item_t>;

		struct down_rcvr
		{
			using receiver_concept = ::stdexec::receiver_tag;

			filter_next_op* _op;

			constexpr auto set_value() noexcept -> void
			{
				auto* op = _op;
				op->_destroy_active();
				::stdexec::set_value(::std::move(op->_up_rcvr));
			}

			constexpr auto set_stopped() noexcept -> void
			{
				auto* op = _op;
				op->_destroy_active();
				::stdexec::set_stopped(::std::move(op->_up_rcvr));
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<UpNextRcvr>
			{
				return ::stdexec::get_env(_op->_up_rcvr);
			}
		};

		struct eval_rcvr
		{
			using receiver_concept = ::stdexec::receiver_tag;

			filter_next_op* _op;

			template <class... Args>
			constexpr auto set_value(Args&&... args) noexcept -> void
			{
				auto* op = _op;
				bool matched = false;
				bool const pred_ok = ExceptionPolicy::guard_bool(
					[&]() noexcept(pred_nothrow_v<Pred, Args...>()) {
						matched = invoke_pred(op->_state->_pred, args...);
					},
					[&](auto&& err) noexcept {
						auto err_item = filtered_item_t::make(
							::stdexec::set_error,
							::std::move(err));
						op->_destroy_active();
						op->_launch_downstream(::std::move(err_item));
					});
				if (!pred_ok)
					return;

				if (!matched)
				{
					op->_destroy_active();
					::stdexec::set_value(::std::move(op->_up_rcvr));
					return;
				}

				// 先构造保存实参副本/移动结果的 filtered_item_sender，再析构 item_op，避免悬垂引用。
				ExceptionPolicy::guard_void(
					[&]() noexcept((... && ::std::is_nothrow_constructible_v<::std::decay_t<Args>, Args>)) {
						auto out_item = filtered_item_t::make(
							::stdexec::set_value,
							::std::forward<Args>(args)...);
						op->_destroy_active();
						op->_launch_downstream(::std::move(out_item));
					},
					[&](auto&& err) noexcept {
						auto err_item = filtered_item_t::make(
							::stdexec::set_error,
							::std::move(err));
						op->_destroy_active();
						op->_launch_downstream(::std::move(err_item));
					});
			}

			template <class Error>
			constexpr auto set_error(Error&& err) noexcept -> void
			{
				auto* op = _op;
				ExceptionPolicy::guard_void(
					[&]() noexcept(::std::is_nothrow_constructible_v<::std::decay_t<Error>, Error>) {
						auto err_item = filtered_item_t::make(
							::stdexec::set_error,
							::std::forward<Error>(err));
						op->_destroy_active();
						op->_launch_downstream(::std::move(err_item));
					},
					[&](auto&& exc) noexcept {
						auto err_item = filtered_item_t::make(
							::stdexec::set_error,
							::std::move(exc));
						op->_destroy_active();
						op->_launch_downstream(::std::move(err_item));
					});
			}

			constexpr auto set_stopped() noexcept -> void
			{
				auto* op = _op;
				op->_destroy_active();
				if constexpr (_sequence::list_contains_v<::stdexec::set_stopped_t(), filtered_sigs_t>)
				{
					op->_launch_downstream(filtered_item_t::make(::stdexec::set_stopped));
				}
				else
				{
					// 上游内部注入的停止令牌（如 exec::merge 的 when_all）触发取消时直接回传上游。
					::stdexec::set_stopped(::std::move(op->_up_rcvr));
				}
			}

			[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<UpNextRcvr>
			{
				return ::stdexec::get_env(_op->_up_rcvr);
			}
		};

		using item_op_t = ::stdexec::connect_result_t<Item, eval_rcvr>;
		using down_op_t = ::stdexec::connect_result_t<down_next_sender_t, down_rcvr>;

		// active_kind：记录联合体 storage_u 当前构造并活跃的成员，确保精准析构且不越界
		enum class active_kind : unsigned char
		{
			// 联合体为空：无活跃子操作状态
			none,
			// 阶段 1：正在运行上游 item_sender 的 _item_op 以求值元素并执行谓词过滤
			item,
			// 阶段 2：元素已通过谓词，正在运行转发给下游的 _down_op（_item_op 已销毁）
			downstream
		};

		union storage_u
		{
			_sequence::storage_slot<item_op_t> _item_op;
			_sequence::storage_slot<down_op_t> _down_op;

			constexpr storage_u() noexcept {}
			constexpr ~storage_u() noexcept {}
		};

		constexpr filter_next_op(state_t* state, Item&& item, UpNextRcvr&& up_rcvr)
			noexcept(
				::std::is_nothrow_move_constructible_v<UpNextRcvr>
				&& _sequence::nothrow_connectable_to<Item, eval_rcvr>)
			: _state{ state }
			, _up_rcvr{ ::std::move(up_rcvr) }
		{
			_storage._item_op.construct_from(
				::stdexec::connect,
				::std::move(item),
				eval_rcvr{ this });
			_active = active_kind::item;
		}

		filter_next_op(filter_next_op&&) = delete;
		auto operator=(filter_next_op&&) -> filter_next_op& = delete;

		constexpr ~filter_next_op() noexcept
		{
			_destroy_active();
		}

		constexpr auto _destroy_active() noexcept -> void
		{
			switch (_active)
			{
			case active_kind::none:
				break;
			case active_kind::item:
				_active = active_kind::none;
				_storage._item_op.destroy();
				break;
			case active_kind::downstream:
				_active = active_kind::none;
				_storage._down_op.destroy();
				break;
			}
		}

		constexpr auto _launch_downstream(filtered_item_t&& item) noexcept -> void
		{
			constexpr bool is_nothrow_launch =
				noexcept(::exec::set_next(_state->_rcvr, ::std::move(item)))
				&& _sequence::nothrow_connectable_to<down_next_sender_t, down_rcvr>;

			bool const launched = ExceptionPolicy::guard_bool(
				[&]() noexcept(is_nothrow_launch) {
					auto down_next = ::exec::set_next(_state->_rcvr, ::std::move(item));
					_storage._down_op.construct_from(
						::stdexec::connect,
						::std::move(down_next),
						down_rcvr{ this });
					_active = active_kind::downstream;
				},
				[&](auto&& err) noexcept {
					_state->store_error(::std::move(err));
					::stdexec::set_stopped(::std::move(_up_rcvr));
				});

			if (launched)
			{
				::stdexec::start(_storage._down_op.get());
			}
		}

		constexpr auto start() & noexcept -> void
		{
			::stdexec::start(_storage._item_op.get());
		}

		state_t* _state;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS UpNextRcvr _up_rcvr;
		active_kind _active{ active_kind::none };
		storage_u _storage{};
	};

	template <class Item, class Rcvr, class Pred, class ExceptionPolicy>
	struct filter_next_sender
	{
		using sender_concept = ::stdexec::sender_tag;
		using completion_signatures = ::stdexec::completion_signatures<
			::stdexec::set_value_t(),
			::stdexec::set_stopped_t()>;

		filter_state_base<Rcvr, Pred, ExceptionPolicy>* _state;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Item _item;

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<>
		{
			return {};
		}

		template <::stdexec::receiver UpNextRcvr>
		[[nodiscard]] constexpr auto connect(UpNextRcvr up_rcvr) &&
			noexcept(::std::is_nothrow_constructible_v<
				filter_next_op<Item, Rcvr, Pred, UpNextRcvr, ExceptionPolicy>,
				filter_state_base<Rcvr, Pred, ExceptionPolicy>*,
				Item&&,
				UpNextRcvr&&>)
			-> filter_next_op<Item, Rcvr, Pred, UpNextRcvr, ExceptionPolicy>
		{
			return { _state, ::std::move(_item), ::std::move(up_rcvr) };
		}
	};

	template <class Rcvr, class Pred, class ExceptionPolicy>
	struct filter_seq_rcvr
	{
		using receiver_concept = ::stdexec::receiver_tag;

		filter_state_base<Rcvr, Pred, ExceptionPolicy>* _state;

		template <::stdexec::sender Item>
		[[nodiscard]] constexpr auto set_next(Item&& item) &
			noexcept(::std::is_nothrow_constructible_v<::std::decay_t<Item>, Item&&>)
			-> filter_next_sender<::std::decay_t<Item>, Rcvr, Pred, ExceptionPolicy>
		{
			return { _state, ::std::forward<Item>(item) };
		}

		constexpr auto set_value() noexcept -> void
		{
			if constexpr (ExceptionPolicy::enabled)
			{
				if (_state->has_error())
				{
					_state->emit_error(::std::move(_state->_rcvr));
					return;
				}
			}
			::stdexec::set_value(::std::move(_state->_rcvr));
		}

		template <class Error>
		constexpr auto set_error(Error&& err) noexcept -> void
		{
			::stdexec::set_error(::std::move(_state->_rcvr), ::std::forward<Error>(err));
		}

		constexpr auto set_stopped() noexcept -> void
		{
			::stdexec::set_stopped(::std::move(_state->_rcvr));
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env_of_t<Rcvr>
		{
			return ::stdexec::get_env(_state->_rcvr);
		}
	};

	template <class Seq, class Pred, class Rcvr, class ExceptionPolicy>
	struct filter_op : filter_state_base<Rcvr, Pred, ExceptionPolicy>
	{
		using operation_state_concept = ::stdexec::operation_state_tag;
		using base_t = filter_state_base<Rcvr, Pred, ExceptionPolicy>;
		using seq_rcvr_t = filter_seq_rcvr<Rcvr, Pred, ExceptionPolicy>;
		using sub_op_t = ::exec::subscribe_result_t<Seq, seq_rcvr_t>;

		template <class P>
		constexpr filter_op(Seq&& seq, P&& pred, Rcvr&& rcvr)
			noexcept(
				::std::is_nothrow_move_constructible_v<Rcvr>
				&& ::std::is_nothrow_constructible_v<Pred, P&&>
				&& noexcept(::exec::subscribe(::std::forward<Seq>(seq), seq_rcvr_t{ this })))
			: base_t{ ::std::move(rcvr), ::std::forward<P>(pred) }
			, _sub_op{ ::exec::subscribe(::std::forward<Seq>(seq), seq_rcvr_t{ this }) }
		{}

		filter_op(filter_op&&) = delete;
		auto operator=(filter_op&&) -> filter_op& = delete;

		constexpr auto start() & noexcept -> void
		{
			::stdexec::start(_sub_op);
		}

		sub_op_t _sub_op;
	};

	template <class Pred, class ExceptionPolicy, class Items, class... Env>
	struct map_item_types;

	template <class Pred, class ExceptionPolicy, class... Items, class... Env>
	struct map_item_types<Pred, ExceptionPolicy, ::exec::item_types<Items...>, Env...>
	{
		template <class Item>
		using mapped_item_t = filtered_item_sender<
			typename filtered_sigs_of<
				Pred,
				ExceptionPolicy,
				decltype(::stdexec::get_completion_signatures<Item, Env...>())>::type>;

		using type = _sequence::unique_append_t<
			::exec::item_types<>,
			_sequence::type_list<mapped_item_t<Items>...>>;
	};

	template <class Items>
	inline constexpr bool all_items_env_independent_v = false;

	template <class... Items>
	inline constexpr bool all_items_env_independent_v<::exec::item_types<Items...>> =
		(... && ::stdexec::sender_in<Items>);

	template <class Seq>
	concept child_items_env_independent =
		(::exec::sequence_sender_in<Seq>
			|| (!::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>> && ::stdexec::sender_in<Seq>))
		&& all_items_env_independent_v<decltype(::exec::get_item_types<Seq>())>;

	template <class Seq, class Pred, class ExceptionPolicy>
	struct filter_sender
	{
		using sender_concept = ::exec::sequence_sender_tag;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Seq _seq;
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Pred _pred;

		[[nodiscard]] constexpr auto get_env() const& noexcept -> decltype(auto)
		{
			return ::stdexec::get_env(_seq);
		}

		constexpr auto get_env() const&& = delete;

		template <class Self, class Env>
		[[nodiscard]] static consteval auto get_item_types()
		{
			using child_items_t = decltype(::exec::get_item_types<_sequence::copy_cvref_t<Self, Seq>, Env>());
			return typename map_item_types<Pred, ExceptionPolicy, child_items_t, Env>::type{};
		}

		template <class Self>
			requires child_items_env_independent<_sequence::copy_cvref_t<Self, Seq>>
		[[nodiscard]] static consteval auto get_item_types()
		{
			using child_items_t = decltype(::exec::get_item_types<_sequence::copy_cvref_t<Self, Seq>>());
			return typename map_item_types<Pred, ExceptionPolicy, child_items_t>::type{};
		}

		template <class Self, class Env>
		[[nodiscard]] static consteval auto get_completion_signatures()
		{
			using child_t = _sequence::copy_cvref_t<Self, Seq>;
			if constexpr (::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>)
			{
				using base_t = decltype(_sequence::sequence_only_completion_signatures<child_t, Env>());
				return _sequence::unique_append_t<
					base_t,
					typename _sequence::error_sigs_from_list<typename ExceptionPolicy::extra_error_list>::type>{};
			}
			else
			{
				using base_t = ::std::conditional_t<
					::stdexec::unstoppable_token<::stdexec::stop_token_of_t<Env>>,
					::stdexec::completion_signatures<::stdexec::set_value_t()>,
					::stdexec::completion_signatures<::stdexec::set_value_t(), ::stdexec::set_stopped_t()>>;
				return _sequence::unique_append_t<
					base_t,
					typename _sequence::error_sigs_from_list<typename ExceptionPolicy::extra_error_list>::type>{};
			}
		}

		template <class Self>
			requires (::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>
				&& ::stdexec::sender_in<_sequence::copy_cvref_t<Self, Seq>>)
		[[nodiscard]] static consteval auto get_completion_signatures()
		{
			using base_t = decltype(_sequence::sequence_only_completion_signatures<_sequence::copy_cvref_t<Self, Seq>>());
			return _sequence::unique_append_t<
				base_t,
				typename _sequence::error_sigs_from_list<typename ExceptionPolicy::extra_error_list>::type>{};
		}

		template <class Self, ::stdexec::receiver Rcvr>
			requires (::std::is_rvalue_reference_v<Self&&>
					|| (::std::copy_constructible<Seq> && ::std::copy_constructible<Pred>))
				&& (_sequence::subscribable_to<_sequence::copy_cvref_t<Self, Seq>, filter_seq_rcvr<Rcvr, Pred, ExceptionPolicy>>
					|| !::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>)
		[[nodiscard]] constexpr auto subscribe(this Self&& self, Rcvr rcvr)
			noexcept(::std::is_nothrow_constructible_v<
				filter_op<_sequence::copy_cvref_t<Self, Seq>, Pred, Rcvr, ExceptionPolicy>,
				_sequence::copy_cvref_t<Self, Seq>,
				_sequence::copy_cvref_t<Self, Pred>,
				Rcvr&&>)
			-> filter_op<_sequence::copy_cvref_t<Self, Seq>, Pred, Rcvr, ExceptionPolicy>
		{
			return {
				::std::forward<Self>(self)._seq,
				::std::forward<Self>(self)._pred,
				::std::move(rcvr),
			};
		}
	};

	template <class Pred, class ExceptionPolicy>
	struct filter_pipeable : ::stdexec::sender_adaptor_closure<filter_pipeable<Pred, ExceptionPolicy>>
	{
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Pred _pred;

		template <class Self, ::stdexec::sender Seq>
			requires (::std::is_rvalue_reference_v<Self&&> || ::std::copy_constructible<Pred>)
		[[nodiscard]] constexpr auto operator()(this Self&& self, Seq&& seq)
			noexcept(
				::std::is_nothrow_constructible_v<::std::remove_cvref_t<Seq>, Seq&&>
				&& ::std::is_nothrow_constructible_v<Pred, _sequence::copy_cvref_t<Self, Pred>>)
			-> filter_sender<::std::remove_cvref_t<Seq>, Pred, ExceptionPolicy>
		{
			return { ::std::forward<Seq>(seq), ::std::forward<Self>(self)._pred };
		}
	};
}

struct filter_t
{
	template <::stdexec::sender Seq, class Pred, class ExceptionPolicy = _sequence::no_exception_policy>
		requires ::std::constructible_from<::std::remove_cvref_t<Pred>, Pred&&>
			&& _sequence::is_exception_policy_v<::std::remove_cvref_t<ExceptionPolicy>>
	[[nodiscard]] constexpr static auto operator()(Seq&& seq, Pred&& pred, ExceptionPolicy = {})
		noexcept(
			::std::is_nothrow_constructible_v<::std::remove_cvref_t<Seq>, Seq&&>
			&& ::std::is_nothrow_constructible_v<::std::remove_cvref_t<Pred>, Pred&&>)
		-> _sequence_filter::filter_sender<
			::std::remove_cvref_t<Seq>,
			::std::remove_cvref_t<Pred>,
			::std::remove_cvref_t<ExceptionPolicy>>
	{
		return { ::std::forward<Seq>(seq), ::std::forward<Pred>(pred) };
	}

	template <class Pred, class ExceptionPolicy = _sequence::no_exception_policy>
		requires (!::stdexec::sender<::std::remove_cvref_t<Pred>>)
			&& ::std::constructible_from<::std::remove_cvref_t<Pred>, Pred&&>
			&& _sequence::is_exception_policy_v<::std::remove_cvref_t<ExceptionPolicy>>
	[[nodiscard]] constexpr static auto operator()(Pred&& pred, ExceptionPolicy = {})
		noexcept(::std::is_nothrow_constructible_v<::std::remove_cvref_t<Pred>, Pred&&>)
		-> _sequence_filter::filter_pipeable<
			::std::remove_cvref_t<Pred>,
			::std::remove_cvref_t<ExceptionPolicy>>
	{
		return { {}, ::std::forward<Pred>(pred) };
	}
};

inline constexpr filter_t filter{};

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

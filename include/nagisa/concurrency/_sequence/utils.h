#pragma once

// 序列模块独立（freestanding）基础原语层：
// 向上层引擎与适配器提供四个核心基础件，避免各组件各自重复造轮子：
//   1. storage_slot<T>           ：圆括号 placement-new 的手动生命周期槽（规避 initializer_list 劫持）
//   2. 签名与类型列表编译期代数  ：去重合并 completion_signatures 与 ExceptionPolicy 签名扩展
//   3. value_item_sender / borrowed_item_sender：零开销所有权/借用视图元素 sender
//   4. fixed_ring_buffer<T, N>   ：内联定长环形缓冲（零堆分配，支持异常安全覆写）

#include "./environment.h"
#include "./macro_push.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _sequence
{
	struct empty_t {};

	// emit_status：推送回调 / 通道尝试发射单个元素后的返回状态。
	// 调用方可据此决定继续生产、统计丢包，或在收到 closed 时退出发送循环。
	enum class emit_status : ::std::uint8_t
	{
		// 元素已直通交付给空闲消费者或成功入队，未丢弃任何已有数据。
		accepted = 0,
		// 缓冲区已满且策略允许覆写（latest / overflow::drop_oldest），最旧未消费元素被淘汰。
		overwritten,
		// 消费者忙碌且缓冲区已满（drop_when_busy / overflow::drop_newest），本次新元素被丢弃。
		dropped,
		// 序列或通道已进入终态（EOF / 错误 / 下游中断 / stop_token 取消），后续推送均无效。
		closed,
	};

	// 手动生命周期存储槽：刻意采用圆括号 placement-new（而非 _manual_lifetime.h 的花括号初始化），
	// 一方面防止元素类型的 std::initializer_list 构造劫持，另一方面通过 construct_from 保持
	// 不可移动 operation_state 的保证拷贝消除（guaranteed copy elision）。
	template <class T>
	struct storage_slot
	{
		using value_type = T;

		constexpr storage_slot() noexcept = default;
		storage_slot(storage_slot&&) = delete;
		storage_slot(storage_slot const&) = delete;
		auto operator=(storage_slot&&) -> storage_slot& = delete;
		auto operator=(storage_slot const&) -> storage_slot& = delete;
		constexpr ~storage_slot() noexcept = default;

		template <class... Args>
		constexpr auto construct(Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<T, Args&&...>) -> T&
		{
			return *::std::launder(::new (static_cast<void*>(_buffer)) T(::std::forward<Args>(args)...));
		}

		template <class Fn, class... Args>
		constexpr auto construct_from(Fn&& fn, Args&&... args)
			noexcept(::std::is_nothrow_invocable_v<Fn&&, Args&&...>) -> T&
		{
			return *::std::launder(
				::new (static_cast<void*>(_buffer)) T(::std::invoke(::std::forward<Fn>(fn), ::std::forward<Args>(args)...)));
		}

		constexpr auto destroy() noexcept -> void
		{
			::std::destroy_at(::std::addressof(get()));
		}

		[[nodiscard]] constexpr auto get() & noexcept -> T&
		{
			return *::std::launder(reinterpret_cast<T*>(_buffer));
		}

		[[nodiscard]] constexpr auto get() && noexcept -> T&&
		{
			return static_cast<T&&>(*::std::launder(reinterpret_cast<T*>(_buffer)));
		}

		[[nodiscard]] constexpr auto get() const& noexcept -> T const&
		{
			return *::std::launder(reinterpret_cast<T const*>(_buffer));
		}

		[[nodiscard]] constexpr auto operator->() noexcept -> T*
		{
			return ::std::addressof(get());
		}

		[[nodiscard]] constexpr auto operator->() const noexcept -> T const*
		{
			return ::std::addressof(get());
		}

		alignas(T) unsigned char _buffer[sizeof(T)];
	};

	template <>
	struct storage_slot<void>
	{
		using value_type = void;

		constexpr storage_slot() noexcept = default;
		storage_slot(storage_slot&&) = delete;
		storage_slot(storage_slot const&) = delete;
		auto operator=(storage_slot&&) -> storage_slot& = delete;
		auto operator=(storage_slot const&) -> storage_slot& = delete;
		constexpr ~storage_slot() noexcept = default;

		constexpr static auto construct() noexcept -> void {}

		template <class Fn, class... Args>
		constexpr auto construct_from(Fn&& fn, Args&&... args)
			noexcept(::std::is_nothrow_invocable_v<Fn&&, Args&&...>) -> void
		{
			static_cast<void>(::std::invoke(::std::forward<Fn>(fn), ::std::forward<Args>(args)...));
		}

		constexpr static auto destroy() noexcept -> void {}
		constexpr static auto get() noexcept -> void {}
	};

	// 编译期 cvref 拷贝与类型列表/签名去重代数（被适配器与数据源共同复用）
	template <class From, class To>
	struct copy_cvref { using type = To; };
	template <class From, class To>
	struct copy_cvref<From const, To> { using type = To const; };
	template <class From, class To>
	struct copy_cvref<From&, To> { using type = To&; };
	template <class From, class To>
	struct copy_cvref<From const&, To> { using type = To const&; };
	template <class From, class To>
	struct copy_cvref<From&&, To> { using type = To&&; };
	template <class From, class To>
	struct copy_cvref<From const&&, To> { using type = To const&&; };

	template <class From, class To>
	using copy_cvref_t = typename copy_cvref<From, To>::type;

	template <class... Ts>
	struct type_list {};

	template <class T, class List>
	struct list_contains : ::std::false_type {};

	template <class T, template <class...> class List, class... Ts>
	struct list_contains<T, List<Ts...>>
		: ::std::bool_constant<(... || ::std::is_same_v<T, Ts>)> {};

	template <class T, class List>
	inline constexpr bool list_contains_v = list_contains<T, List>::value;

	template <class Acc, class Rest>
	struct unique_append;

	template <template <class...> class List, class... Acc>
	struct unique_append<List<Acc...>, type_list<>>
	{
		using type = List<Acc...>;
	};

	template <template <class...> class List, class... Acc, class Head, class... Tail>
	struct unique_append<List<Acc...>, type_list<Head, Tail...>>
	{
		using next_acc = ::std::conditional_t<
			list_contains_v<Head, List<Acc...>>,
			List<Acc...>,
			List<Acc..., Head>>;
		using type = typename unique_append<next_acc, type_list<Tail...>>::type;
	};

	template <class Acc, class Rest>
	using unique_append_t = typename unique_append<Acc, Rest>::type;

	template <class... Ts>
	using unique_type_list_t = unique_append_t<type_list<>, type_list<Ts...>>;

	template <class ListA, class ListB>
	using concat_unique_list_t = unique_append_t<ListA, ListB>;

	template <class Acc, class Rest>
	using append_unique_sigs_impl = unique_append<Acc, Rest>;

	template <class Sigs, class... ExtraSigs>
	using append_unique_sigs_t = unique_append_t<Sigs, type_list<ExtraSigs...>>;

	template <class List>
	struct variant_from_list;

	template <class... Ts>
	struct variant_from_list<type_list<Ts...>>
	{
		using type = ::std::variant<Ts...>;
	};

	template <>
	struct variant_from_list<type_list<>>
	{
		using type = empty_t;
	};

	template <class List>
	using variant_from_list_t = typename variant_from_list<List>::type;

	template <class List>
	struct error_sigs_from_list;

	template <class... Es>
	struct error_sigs_from_list<type_list<Es...>>
	{
		using type = type_list<::stdexec::set_error_t(Es)...>;
	};

	// 序列协议规定：下游通过 next_op 返回 set_stopped（如 take(N) 达上限）属于“正常提前结束”，
	// 仅当外部 stop_token 确实请求取消时才发 set_stopped，否则必须发 set_value。
	template <class Rcvr>
	auto set_value_unless_stopped(Rcvr&& rcvr) noexcept -> void
	{
		using stop_token_t = ::stdexec::stop_token_of_t<::stdexec::env_of_t<Rcvr>>;
		if constexpr (::stdexec::unstoppable_token<stop_token_t>)
		{
			::stdexec::set_value(static_cast<Rcvr&&>(rcvr));
		}
		else
		{
			if (::stdexec::get_stop_token(::stdexec::get_env(rcvr)).stop_requested())
			{
				::stdexec::set_stopped(static_cast<Rcvr&&>(rcvr));
			}
			else
			{
				::stdexec::set_value(static_cast<Rcvr&&>(rcvr));
			}
		}
	}

	// 直接检测成员/静态 subscribe 而非调用 exec::subscribe CPO：
	// exec::subscribe 对只移动序列的 const& 形态可能触发硬错误而非 SFINAE 失败。
	template <class Sender, class Rcvr>
	concept nothrow_connectable_to = requires(Sender&& sndr, Rcvr&& rcvr)
	{
		{ ::stdexec::connect(::std::forward<Sender>(sndr), ::std::forward<Rcvr>(rcvr)) } noexcept;
	};

	template <class Seq, class Rcvr>
	concept subscribable_to =
		requires(Seq&& seq, Rcvr&& rcvr)
		{
			static_cast<Seq&&>(seq).subscribe(static_cast<Rcvr&&>(rcvr));
		}
		|| requires(Seq&& seq, Rcvr&& rcvr)
		{
			::std::remove_cvref_t<Seq>::subscribe(static_cast<Seq&&>(seq), static_cast<Rcvr&&>(rcvr));
		};

	template <class Seq, class... Env>
	[[nodiscard]] consteval auto sequence_only_completion_signatures()
	{
		return ::exec::concat_completion_signatures(
			::stdexec::completion_signatures<::stdexec::set_value_t()>(),
			::exec::transform_completion_signatures(
				::stdexec::get_completion_signatures<Seq, Env...>(),
				::exec::ignore_completion()));
	}

	template <class Items, class... Env>
	struct items_completion_signatures_helper;

	template <class... Items, class... Env>
	struct items_completion_signatures_helper<::exec::item_types<Items...>, Env...>
	{
		[[nodiscard]] static consteval auto get()
		{
			return ::exec::concat_completion_signatures(
				::stdexec::completion_signatures<::stdexec::set_value_t()>(),
				::exec::transform_completion_signatures(
					::stdexec::get_completion_signatures<Items, Env...>(),
					::exec::ignore_completion())...);
		}
	};

	template <class Seq, class... Env>
	[[nodiscard]] consteval auto sequence_all_completion_signatures()
	{
		using items_t = decltype(::exec::get_item_types<Seq, Env...>());
		if constexpr (::exec::enable_sequence_sender<::std::remove_cvref_t<Seq>>)
		{
			return ::exec::concat_completion_signatures(
				sequence_only_completion_signatures<Seq, Env...>(),
				items_completion_signatures_helper<items_t, Env...>::get());
		}
		else
		{
			return items_completion_signatures_helper<items_t, Env...>::get();
		}
	}

	// 统一序列完成签名构造：根据接收器 stop_token 决定是否携带 set_stopped_t()，
	// 并合并用户声明错误与 ExceptionPolicy::extra_error_list（默认为空，传入 catch_exceptions 时追加 exception_ptr）。
	template <class RcvrEnv, class ExceptionPolicy, class ErrorList>
	consteval auto make_sequence_completion_signatures() noexcept
	{
		using merged_errors_t = concat_unique_list_t<ErrorList, typename ExceptionPolicy::extra_error_list>;
		using base_sigs = ::stdexec::completion_signatures<::stdexec::set_value_t()>;
		using with_errors = typename append_unique_sigs_impl<
			base_sigs,
			typename error_sigs_from_list<merged_errors_t>::type>::type;

		using stop_token_t = ::stdexec::stop_token_of_t<RcvrEnv>;
		if constexpr (::stdexec::unstoppable_token<stop_token_t>)
		{
			return with_errors{};
		}
		else
		{
			return append_unique_sigs_t<with_errors, ::stdexec::set_stopped_t()>{};
		}
	}

	// 所有权型元素 sender：按参数个数特化（0 参空对象 / 1 参裸值 / 多参 tuple）以消除冗余包装；
	// 存在逐元素错误类型时用 tagged_item_value 包装值分支，避免值类型与错误类型相同时触发 std::variant 类型冲突。
	template <class Box>
	struct tagged_item_value
	{
		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Box value;
	};

	template <class... Ts>
	struct value_box_helper
	{
		using type = ::std::tuple<Ts...>;
	};

	template <>
	struct value_box_helper<>
	{
		using type = ::std::monostate;
	};

	template <class T>
	struct value_box_helper<T>
	{
		using type = T;
	};

	template <class... Ts>
	using value_box_t = typename value_box_helper<Ts...>::type;

	template <class ItemErrList, class... Ts>
	struct item_payload_helper;

	template <class... Ts>
	struct item_payload_helper<type_list<>, Ts...>
	{
		using type = ::std::tuple<Ts...>;
	};

	template <>
	struct item_payload_helper<type_list<>>
	{
		using type = void;
	};

	template <class T>
	struct item_payload_helper<type_list<>, T>
	{
		using type = T;
	};

	template <class HeadErr, class... TailErrs, class... Ts>
	struct item_payload_helper<type_list<HeadErr, TailErrs...>, Ts...>
	{
		using type = ::std::variant<tagged_item_value<value_box_t<Ts...>>, HeadErr, TailErrs...>;
	};

	template <class ItemErrList, class... Ts>
	using item_payload_t = typename item_payload_helper<ItemErrList, Ts...>::type;

	template <class ItemErrList, class... Ts>
	struct value_item_sender;

	template <>
	struct value_item_sender<type_list<>>
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t()>;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;

			constexpr explicit op_state(Rcvr rcvr)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
				: _rcvr{ ::std::move(rcvr) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::stdexec::set_value(::std::move(_rcvr));
			}
		};

		template <::stdexec::receiver Rcvr>
		[[nodiscard]] constexpr auto connect(Rcvr rcvr) const noexcept(::std::is_nothrow_move_constructible_v<Rcvr>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{ ::std::move(rcvr) };
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	template <class T>
	struct value_item_sender<type_list<>, T>
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t(T)>;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS T _value;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS T _value;

			constexpr op_state(Rcvr rcvr, T&& value)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<T>)
				: _rcvr{ ::std::move(rcvr) }
				, _value{ ::std::move(value) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::stdexec::set_value(::std::move(_rcvr), ::std::move(_value));
			}
		};

		template <::stdexec::receiver Rcvr>
		[[nodiscard]] constexpr auto connect(Rcvr rcvr) &&
			noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<T>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{ ::std::move(rcvr), ::std::move(_value) };
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	template <class T0, class T1, class... Ts>
	struct value_item_sender<type_list<>, T0, T1, Ts...>
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t(T0, T1, Ts...)>;
		using payload_t = ::std::tuple<T0, T1, Ts...>;

		payload_t _values;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
			payload_t _values;

			constexpr op_state(Rcvr rcvr, payload_t&& values)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<payload_t>)
				: _rcvr{ ::std::move(rcvr) }
				, _values{ ::std::move(values) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::std::apply(
					[this](T0&& v0, T1&& v1, Ts&&... vs) noexcept {
						::stdexec::set_value(::std::move(_rcvr), ::std::move(v0), ::std::move(v1), ::std::move(vs)...);
					},
					::std::move(_values));
			}
		};

		template <::stdexec::receiver Rcvr>
		[[nodiscard]] constexpr auto connect(Rcvr rcvr) &&
			noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<payload_t>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{ ::std::move(rcvr), ::std::move(_values) };
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	template <class HeadErr, class... TailErrs, class... Ts>
	struct value_item_sender<type_list<HeadErr, TailErrs...>, Ts...>
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = append_unique_sigs_t<
			::stdexec::completion_signatures<::stdexec::set_value_t(Ts...)>,
			::stdexec::set_error_t(HeadErr),
			::stdexec::set_error_t(TailErrs)...>;
		using payload_t = item_payload_t<type_list<HeadErr, TailErrs...>, Ts...>;

		payload_t _payload;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
			payload_t _payload;

			constexpr op_state(Rcvr rcvr, payload_t&& payload)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<payload_t>)
				: _rcvr{ ::std::move(rcvr) }
				, _payload{ ::std::move(payload) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				::std::visit(
					[this]<class Alt>(Alt&& alt) noexcept {
						using alt_t = ::std::remove_cvref_t<Alt>;
						if constexpr (::std::is_same_v<alt_t, tagged_item_value<value_box_t<Ts...>>>)
						{
							if constexpr (sizeof...(Ts) == 0)
							{
								::stdexec::set_value(::std::move(_rcvr));
							}
							else if constexpr (sizeof...(Ts) == 1)
							{
								::stdexec::set_value(::std::move(_rcvr), ::std::move(alt.value));
							}
							else
							{
								::std::apply(
									[this](Ts&&... vs) noexcept {
										::stdexec::set_value(::std::move(_rcvr), ::std::move(vs)...);
									},
									::std::move(alt.value));
							}
						}
						else
						{
							::stdexec::set_error(::std::move(_rcvr), ::std::move(alt));
						}
					},
					::std::move(_payload));
			}
		};

		template <::stdexec::receiver Rcvr>
		[[nodiscard]] constexpr auto connect(Rcvr rcvr) &&
			noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<payload_t>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{ ::std::move(rcvr), ::std::move(_payload) };
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	template <class... Ts>
	using simple_value_item_sender = value_item_sender<type_list<>, Ts...>;

	// 借用视图型元素 sender（供 from_blocking_callback / from_inline_callback）：
	// 允许 Ts... 保留引用或非拥有视图（如 T const& / std::span），由外层作用域保证在 next_op 结束前有效。
	template <class... Ts>
	struct borrowed_item_sender
	{
		using sender_concept = ::stdexec::sender_t;
		using completion_signatures = ::stdexec::completion_signatures<::stdexec::set_value_t(Ts...)>;
		using args_tuple_t = ::std::tuple<Ts...>;

		NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS args_tuple_t _args;

		template <class Rcvr>
		struct op_state
		{
			using operation_state_concept = ::stdexec::operation_state_t;

			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS Rcvr _rcvr;
			NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS args_tuple_t _args;

			constexpr op_state(Rcvr rcvr, args_tuple_t&& args)
				noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<args_tuple_t>)
				: _rcvr{ ::std::move(rcvr) }
				, _args{ ::std::move(args) }
			{}

			op_state(op_state&&) = delete;

			auto start() & noexcept -> void
			{
				[this]<::std::size_t... Is>(::std::index_sequence<Is...>) noexcept {
					::stdexec::set_value(::std::move(_rcvr), static_cast<Ts>(::std::get<Is>(_args))...);
				}(::std::index_sequence_for<Ts...>{});
			}
		};

		template <::stdexec::receiver Rcvr>
		[[nodiscard]] constexpr auto connect(Rcvr rcvr) &&
			noexcept(::std::is_nothrow_move_constructible_v<Rcvr> && ::std::is_nothrow_move_constructible_v<args_tuple_t>)
			-> op_state<Rcvr>
		{
			return op_state<Rcvr>{ ::std::move(rcvr), ::std::move(_args) };
		}

		[[nodiscard]] constexpr auto get_env() const noexcept -> ::stdexec::env<> { return {}; }
	};

	// 内联定长环形 FIFO 缓冲（零堆分配），用于 bounded_fifo 策略与有界通道。
	template <class T, ::std::size_t Capacity>
		requires (Capacity > 0)
	class fixed_ring_buffer
	{
	public:
		using value_type = T;
		static constexpr ::std::size_t capacity_v = Capacity;
		static constexpr bool is_noexcept_pop = ::std::is_nothrow_move_constructible_v<T>;

		constexpr fixed_ring_buffer() noexcept = default;
		fixed_ring_buffer(fixed_ring_buffer&&) = delete;
		fixed_ring_buffer(fixed_ring_buffer const&) = delete;
		auto operator=(fixed_ring_buffer&&) -> fixed_ring_buffer& = delete;
		auto operator=(fixed_ring_buffer const&) -> fixed_ring_buffer& = delete;

		constexpr ~fixed_ring_buffer() noexcept
		{
			clear();
		}

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _size == 0; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _size == Capacity; }
		[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _size; }
		[[nodiscard]] constexpr static auto capacity() noexcept -> ::std::size_t { return Capacity; }

		template <class... Args>
		constexpr auto emplace_back(Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<T, Args&&...>) -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!full());
			auto const tail = (_head + _size) % Capacity;
			_slots[tail].construct(::std::forward<Args>(args)...);
			++_size;
		}

		// 满时覆盖最旧元素；异常安全：若销毁最旧元素后新元素构造抛异常，
		// head 与 size 仍保持严格一致。
		template <class... Args>
		constexpr auto push_overwrite_oldest(Args&&... args)
			noexcept(::std::is_nothrow_constructible_v<T, Args&&...>) -> emit_status
		{
			if (!full())
			{
				emplace_back(::std::forward<Args>(args)...);
				return emit_status::accepted;
			}
			auto const slot_idx = _head;
			_slots[slot_idx].destroy();
			_head = (_head + 1) % Capacity;
			--_size;
			_slots[slot_idx].construct(::std::forward<Args>(args)...);
			++_size;
			return emit_status::overwritten;
		}

		[[nodiscard]] constexpr auto pop_front() noexcept(is_noexcept_pop) -> T
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!empty());
			auto const idx = _head;
			struct guard_t
			{
				fixed_ring_buffer* self;
				::std::size_t slot_idx;
				constexpr ~guard_t() noexcept
				{
					self->_slots[slot_idx].destroy();
					self->_head = (slot_idx + 1) % Capacity;
					--self->_size;
				}
			} guard{ this, idx };
			return ::std::move(_slots[idx].get());
		}

		constexpr auto clear() noexcept -> void
		{
			while (_size > 0)
			{
				_slots[_head].destroy();
				_head = (_head + 1) % Capacity;
				--_size;
			}
			_head = 0;
		}

	private:
		storage_slot<T> _slots[Capacity];
		::std::size_t _head{ 0 };
		::std::size_t _size{ 0 };
	};

	// void 元素特化：纯计数器实现，零元素存储开销
	template <::std::size_t Capacity>
		requires (Capacity > 0)
	class fixed_ring_buffer<void, Capacity>
	{
	public:
		using value_type = void;
		static constexpr ::std::size_t capacity_v = Capacity;
		static constexpr bool is_noexcept_pop = true;

		constexpr fixed_ring_buffer() noexcept = default;
		fixed_ring_buffer(fixed_ring_buffer&&) = delete;
		fixed_ring_buffer(fixed_ring_buffer const&) = delete;
		auto operator=(fixed_ring_buffer&&) -> fixed_ring_buffer& = delete;
		auto operator=(fixed_ring_buffer const&) -> fixed_ring_buffer& = delete;
		constexpr ~fixed_ring_buffer() noexcept = default;

		[[nodiscard]] constexpr auto empty() const noexcept -> bool { return _size == 0; }
		[[nodiscard]] constexpr auto full() const noexcept -> bool { return _size == Capacity; }
		[[nodiscard]] constexpr auto size() const noexcept -> ::std::size_t { return _size; }
		[[nodiscard]] constexpr static auto capacity() noexcept -> ::std::size_t { return Capacity; }

		constexpr auto emplace_back() noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!full());
			++_size;
		}

		constexpr auto push_overwrite_oldest() noexcept -> emit_status
		{
			if (!full())
			{
				++_size;
				return emit_status::accepted;
			}
			return emit_status::overwritten;
		}

		constexpr auto pop_front() noexcept -> void
		{
			NAGISA_CONCURRENCY_SEQUENCE_ASSERT(!empty());
			--_size;
		}

		constexpr auto clear() noexcept -> void { _size = 0; }

	private:
		::std::size_t _size{ 0 };
	};
}

NAGISA_BUILD_LIB_DETAIL_END

#include "./macro_pop.h"

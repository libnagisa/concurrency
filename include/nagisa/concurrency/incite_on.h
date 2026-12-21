#pragma once

#include <concepts>
#include <type_traits>
#include <utility>
#include <variant>

#if !__has_include(<stdexec/execution.hpp>)
#	error "the nagisa.concurrency library requires a C++20 compiler with support for the stdexec library"
#endif

#include <stdexec/execution.hpp>

#include <nagisa/concurrency/_with_result_of.h>
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_DETAIL_BEGIN

namespace _incite_on
{
	template <class...>
	struct type_list {};

	template <class, class>
	struct contains;

	template <class T, class... Ts>
	struct contains<T, ::stdexec::completion_signatures<Ts...>>
		: ::std::bool_constant<(... || ::std::is_same_v<T, Ts>)>
	{};

	template <class Acc, class Rest>
	struct unique_append;

	template <class... Acc>
	struct unique_append<::stdexec::completion_signatures<Acc...>, type_list<>>
	{
		using type = ::stdexec::completion_signatures<Acc...>;
	};

	template <class... Acc, class Head, class... Tail>
	struct unique_append<::stdexec::completion_signatures<Acc...>, type_list<Head, Tail...>>
	{
		using next_acc = ::std::conditional_t<
			contains<Head, ::stdexec::completion_signatures<Acc...>>::value,
			::stdexec::completion_signatures<Acc...>,
			::stdexec::completion_signatures<Acc..., Head>>;
		using type = typename unique_append<next_acc, type_list<Tail...>>::type;
	};

	template <class...>
	struct concat_signatures;

	template <>
	struct concat_signatures<>
	{
		using type = ::stdexec::completion_signatures<>;
	};

	template <class... Sigs>
	struct concat_signatures<::stdexec::completion_signatures<Sigs...>>
	{
		using type = typename unique_append<::stdexec::completion_signatures<>, type_list<Sigs...>>::type;
	};

	template <class... A, class... B, class... Rest>
	struct concat_signatures<
		::stdexec::completion_signatures<A...>,
		::stdexec::completion_signatures<B...>,
		Rest...>
	{
		using type = typename concat_signatures<
			typename unique_append<::stdexec::completion_signatures<A...>, type_list<B...>>::type,
			Rest...>::type;
	};

	template <class... Sigs>
	using concat_signatures_t = typename concat_signatures<Sigs...>::type;

	template <class Sig>
	inline constexpr bool is_value_sig_v = false;
	template <class... Args>
	inline constexpr bool is_value_sig_v<::stdexec::set_value_t(Args...)> = true;

	template <class Sig>
	inline constexpr bool is_error_or_stopped_sig_v = false;
	template <class E>
	inline constexpr bool is_error_or_stopped_sig_v<::stdexec::set_error_t(E)> = true;
	template <>
	inline constexpr bool is_error_or_stopped_sig_v<::stdexec::set_stopped_t()> = true;

	template <class Sigs>
	struct value_sig_count;

	template <class... Sigs>
	struct value_sig_count<::stdexec::completion_signatures<Sigs...>>
		: ::std::integral_constant<::std::size_t, (::std::size_t{ 0 } + ... + (is_value_sig_v<Sigs> ? 1 : 0))>
	{};

	template <class Sigs>
	struct filter_error_stopped;

	template <class... Sigs>
	struct filter_error_stopped<::stdexec::completion_signatures<Sigs...>>
	{
		using type = concat_signatures_t<
			::std::conditional_t<
				is_error_or_stopped_sig_v<Sigs>,
				::stdexec::completion_signatures<Sigs>,
				::stdexec::completion_signatures<>>...>;
	};

	template <class Sigs>
	using filter_error_stopped_t = typename filter_error_stopped<Sigs>::type;

	template <class S, class E>
	concept single_sender =
		value_sig_count<::stdexec::completion_signatures_of_t<S, E>>::value <= 1;

	template <class From, class To>
	struct copy_cvref
	{
		using type = To;
	};
	template <class From, class To>
	struct copy_cvref<From const, To>
	{
		using type = To const;
	};
	template <class From, class To>
	struct copy_cvref<From&, To>
	{
		using type = To&;
	};
	template <class From, class To>
	struct copy_cvref<From const&, To>
	{
		using type = To const&;
	};
	template <class From, class To>
	struct copy_cvref<From&&, To>
	{
		using type = To&&;
	};
	template <class From, class To>
	struct copy_cvref<From const&&, To>
	{
		using type = To const&&;
	};
	template <class From, class To>
	using copy_cvref_t = typename copy_cvref<From, To>::type;

	template <class Env>
	struct forwarding_env
	{
		template <class Query, class... Args>
			requires ::std::default_initializable<Query>
				&& (::stdexec::forwarding_query(Query{}))
				&& requires(Env const& e, Query q, Args&&... args)
				{
					e.query(q, ::std::forward<Args>(args)...);
				}
		[[nodiscard]] constexpr auto query(Query q, Args&&... args) const
			noexcept(noexcept(_env.query(q, ::std::forward<Args>(args)...)))
			-> decltype(_env.query(q, ::std::forward<Args>(args)...))
		{
			return _env.query(q, ::std::forward<Args>(args)...);
		}

#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Env _env;
	};

	template <class Env>
	forwarding_env(Env) -> forwarding_env<Env>;

	template <class Q>
	[[nodiscard]] constexpr auto forward_env_of(Q&& q)
		noexcept(noexcept(::stdexec::get_env(::std::forward<Q>(q))))
		-> forwarding_env<::stdexec::env_of_t<Q>>
	{
		return forwarding_env<::stdexec::env_of_t<Q>>{ ::stdexec::get_env(::std::forward<Q>(q)) };
	}

	template <class Ops, class Rcvr>
	struct receiver
	{
		using receiver_concept = ::stdexec::receiver_t;

		Ops* _ops;

		[[nodiscard]] constexpr auto get_env() const noexcept
			-> forwarding_env<::stdexec::env_of_t<Rcvr>>
		{
			return forward_env_of(_ops->_rcvr);
		}

		template <class F>
		constexpr auto set_value(F&& f) const&& noexcept -> void
		{
			static_assert(::std::invocable<::std::remove_cvref_t<F>>,
				"Sender passed to incite_on must send a function that incites the scheduler!");
			static_assert(::std::is_nothrow_invocable_v<F>,
				"stdexec requires receiver::set_value to be noexcept: the trigger function must be noexcept!");
			_ops->complete_first(::std::forward<F>(f));
		}

		template <class... Args>
		constexpr auto set_error(Args&&... args) const&& noexcept -> void
		{
			_ops->template passthrough<::stdexec::set_error_t>(::std::forward<Args>(args)...);
		}

		constexpr auto set_stopped() const&& noexcept -> void
		{
			_ops->template passthrough<::stdexec::set_stopped_t>();
		}
	};

	template <class Sched, class Rcvr, class Sndr>
	// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions)
	struct op_state
	{
		using operation_state_concept = ::stdexec::operation_state_t;
		using first_rcvr = receiver<op_state, Rcvr>;

		static_assert(single_sender<Sndr, forwarding_env<::stdexec::env_of_t<Rcvr>>>,
			"Sender passed to incite_on must send a single function that incites the scheduler!");

		using dependent_sender = decltype(::stdexec::schedule(::std::declval<Sched&>()));
		using first_ops = ::stdexec::connect_result_t<Sndr, first_rcvr>;
		using second_ops = ::stdexec::connect_result_t<dependent_sender, Rcvr>;

		template <class Sch, class S, class R>
			requires ::std::same_as<::std::remove_cvref_t<Sch>, Sched>
				&& ::std::same_as<::std::remove_cvref_t<S>, ::std::remove_cvref_t<Sndr>>
		constexpr op_state(Sch&& sch, S&& s, R&& r)
			noexcept(
				::std::is_nothrow_constructible_v<Sched, Sch&&>
				&& ::std::is_nothrow_constructible_v<Rcvr, R&&>
				&& noexcept(::stdexec::connect(::std::forward<S>(s), first_rcvr{ this })))
			: _sched{ ::std::forward<Sch>(sch) }
			, _rcvr{ ::std::forward<R>(r) }
			, _state{ ::std::in_place_index<0>, with_result_of{ [&]() noexcept(
					noexcept(::stdexec::connect(::std::forward<S>(s), first_rcvr{ this }))) {
					return ::stdexec::connect(::std::forward<S>(s), first_rcvr{ this });
				} } }
		{}

		constexpr op_state(op_state&&) = delete;
		auto operator=(op_state&&) -> op_state& = delete;

		template <class F>
		constexpr auto complete_first(F f) noexcept -> void
		{
			static_assert(::std::is_nothrow_invocable_v<F>,
				"stdexec requires receiver::set_value to be noexcept: the trigger function must be noexcept!");
			static_assert(noexcept(::stdexec::connect(::stdexec::schedule(_sched), ::std::move(_rcvr))),
				"stdexec requires receiver::set_value to be noexcept: connecting dependent sender must be noexcept!");

			// 注意：emplace<1> 会析构 state[0]（上游 op_state），随后调用的 f 必须自包含（值捕获）。
			auto& op = _state.template emplace<1>(with_result_of{ [&]() noexcept {
				return ::stdexec::connect(::stdexec::schedule(_sched), ::std::move(_rcvr));
			} });
			::stdexec::start(op);
			::std::move(f)();
		}

		template <class Tag, class... Args>
		constexpr auto passthrough(Args&&... args) noexcept -> void
		{
			static_assert(noexcept(Tag{}(::std::move(_rcvr), ::std::forward<Args>(args)...)),
				"stdexec requires receiver completion operations to be noexcept!");
			Tag{}(::std::move(_rcvr), ::std::forward<Args>(args)...);
		}

		constexpr auto start() & noexcept -> void
		{
			::stdexec::start(::std::get<0>(_state));
		}

#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Sched _sched;
#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Rcvr _rcvr;
		::std::variant<first_ops, second_ops> _state;
	};

	template <class Sched, class S>
	struct sender
	{
		using sender_concept = ::stdexec::sender_t;

#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Sched _sched;
#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		S _s;

	private:
		using dependent_sender = decltype(::stdexec::schedule(::std::declval<Sched&>()));
		// Intel 原版此处有 static_assert(not async::synchronous<dependent_sender>)，
		// 作用是禁止把同步完成（inline）的 scheduler 传给 incite_on（应改用 continue_on）。
		// stdexec 无 completes_synchronously 查询，按约定不迁移该断言。

		template <class Self, class... Env>
		using child_completions = ::stdexec::completion_signatures_of_t<copy_cvref_t<Self, S>, forwarding_env<Env>...>;

		template <class Self, class... Env>
		using dependent_completions = ::std::conditional_t<
			value_sig_count<child_completions<Self, Env...>>::value == 0,
			::stdexec::completion_signatures<>,
			::stdexec::completion_signatures_of_t<dependent_sender, Env...>>;

		template <class Self, class... Env>
		using unchanged_completions = filter_error_stopped_t<child_completions<Self, Env...>>;

	public:
		template <::stdexec::receiver R>
		[[nodiscard]] constexpr auto connect(R&& r) &&
			noexcept(::std::is_nothrow_constructible_v<
				op_state<Sched, ::std::remove_cvref_t<R>, S>, Sched&&, S&&, R&&>)
			-> op_state<Sched, ::std::remove_cvref_t<R>, S>
		{
			return { ::std::move(_sched), ::std::move(_s), ::std::forward<R>(r) };
		}

		template <::stdexec::receiver R>
			requires ::std::copy_constructible<S>
				&& ::std::copy_constructible<Sched>
				&& ::stdexec::sender_in<S const&, forwarding_env<::stdexec::env_of_t<R>>>
		[[nodiscard]] constexpr auto connect(R&& r) const&
			noexcept(::std::is_nothrow_constructible_v<
				op_state<Sched, ::std::remove_cvref_t<R>, S const&>, Sched const&, S const&, R&&>)
			-> op_state<Sched, ::std::remove_cvref_t<R>, S const&>
		{
			return { _sched, _s, ::std::forward<R>(r) };
		}

		template <class Self, class... Env>
		[[nodiscard]] consteval static auto get_completion_signatures() noexcept
			-> concat_signatures_t<unchanged_completions<Self, Env...>, dependent_completions<Self, Env...>>
		{
			return {};
		}
	};

	template <class Sched>
	struct pipeable : ::stdexec::sender_adaptor_closure<pipeable<Sched>>
	{
#ifdef _MSC_VER
		[[msvc::no_unique_address]]
#else
		[[no_unique_address]]
#endif
		Sched _sched;

		template <::stdexec::sender S>
		[[nodiscard]] constexpr auto operator()(S&& s) &&
			noexcept(::std::is_nothrow_constructible_v<sender<Sched, ::std::remove_cvref_t<S>>, Sched&&, S&&>)
			-> sender<Sched, ::std::remove_cvref_t<S>>
		{
			return { ::std::move(_sched), ::std::forward<S>(s) };
		}

		template <::stdexec::sender S>
			requires ::std::copy_constructible<Sched>
		[[nodiscard]] constexpr auto operator()(S&& s) const&
			noexcept(::std::is_nothrow_constructible_v<sender<Sched, ::std::remove_cvref_t<S>>, Sched const&, S&&>)
			-> sender<Sched, ::std::remove_cvref_t<S>>
		{
			return { _sched, ::std::forward<S>(s) };
		}
	};
}

// 注：incite_on_any 依赖全局 trigger 名称与 when_any，按约定本次不迁移。

template <class Sched>
[[nodiscard]] constexpr auto incite_on(Sched&& sched)
	noexcept(::std::is_nothrow_constructible_v<_incite_on::pipeable<::std::remove_cvref_t<Sched>>, Sched&&>)
	-> _incite_on::pipeable<::std::remove_cvref_t<Sched>>
{
	return { ::std::forward<Sched>(sched) };
}

template <::stdexec::sender S, class Sched>
[[nodiscard]] constexpr auto incite_on(S&& s, Sched&& sched)
	noexcept(noexcept(::std::forward<S>(s) | incite_on(::std::forward<Sched>(sched))))
	-> ::stdexec::sender auto
{
	return ::std::forward<S>(s) | incite_on(::std::forward<Sched>(sched));
}

NAGISA_BUILD_LIB_DETAIL_END

NAGISA_BUILD_LIB_BEGIN

using details::incite_on;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

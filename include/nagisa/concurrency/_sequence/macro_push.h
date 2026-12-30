// 不使用 #pragma once（需在每个内部头文件内配对 push/pop）

#pragma push_macro("NAGISA_CONCURRENCY_SEQUENCE_ASSERT")
#pragma push_macro("NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS")
#pragma push_macro("NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE")
#pragma push_macro("NAGISA_CONCURRENCY_SEQUENCE_FLATTEN")
#pragma push_macro("NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN")

#if defined(__cpp_contracts) && defined(NAGISA_CONCURRENCY_USE_CONTRACTS)
#	define NAGISA_CONCURRENCY_SEQUENCE_ASSERT(condition) contract_assert(condition)
#else
#	define NAGISA_CONCURRENCY_SEQUENCE_ASSERT(condition) assert(condition)
#endif

#ifdef _MSC_VER
#	define NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#	define NAGISA_CONCURRENCY_SEQUENCE_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

#if __has_cpp_attribute(gnu::always_inline)
#	define NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE [[gnu::always_inline]]
#elif __has_cpp_attribute(msvc::forceinline)
#	define NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE [[msvc::forceinline]]
#else
#	define NAGISA_CONCURRENCY_SEQUENCE_FORCEINLINE
#endif

#if __has_cpp_attribute(gnu::flatten)
#	define NAGISA_CONCURRENCY_SEQUENCE_FLATTEN [[gnu::flatten]]
#else
#	define NAGISA_CONCURRENCY_SEQUENCE_FLATTEN
#endif

#if __has_cpp_attribute(msvc::flatten)
#	define NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN [[msvc::flatten]]
#else
#	define NAGISA_CONCURRENCY_SEQUENCE_MSVC_FLATTEN
#endif

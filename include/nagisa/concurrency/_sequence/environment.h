// 注意：不可加 #pragma once！与 nagisa/concurrency/environment.h 一致，每次被包含都必须重新展开 build_lib 宏。

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <new>
#include <optional>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#if !__has_include(<stdexec/execution.hpp>)
#	error "nagisa.concurrency sequence 组件需要支持 stdexec 的编译器环境"
#endif

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>

#include <nagisa/dsal/intrusive_list.h>
#include <nagisa/concurrency/call_in_critical_section.h>
#include <nagisa/concurrency/_manual_lifetime.h>

// 必须在 _manual_lifetime.h（末尾含 destruct.h）之后重新展开 build_lib 宏。
#include <nagisa/concurrency/environment.h>

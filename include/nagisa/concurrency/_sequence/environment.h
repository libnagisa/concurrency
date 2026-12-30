#pragma once

// 序列模块（_sequence）纯核心依赖环境头文件：
// 仅包含无堆、无异常、无标准库锁的独立（freestanding）基础头文件。
// 如需异常捕获、std::mutex/std::condition_variable、动态环形队列或共享控制块，
// 请由使用方按需显式包含对应的扩展头文件：
//   - <nagisa/concurrency/sequence/exception.h>       （catch_exceptions / std::exception_ptr）
//   - <nagisa/concurrency/sequence/std_support.h>     （with_std_mutex / std_blocking_wait_policy）
//   - <nagisa/concurrency/sequence/dynamic_fifo.h>    （backpressure::dynamic_fifo）
//   - <nagisa/concurrency/sequence/shared_unfenced.h> （unregister_mode::shared_unfenced）

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#if !__has_include(<stdexec/execution.hpp>)
#	error "the nagisa.concurrency sequence module requires a compiler with support for the stdexec library (<stdexec/execution.hpp>)"
#endif

#if !__has_include(<exec/sequence_senders.hpp>)
#	error "the nagisa.concurrency sequence module requires <exec/sequence_senders.hpp>"
#endif

#include <stdexec/execution.hpp>
#include <exec/sequence_senders.hpp>

#include <nagisa/dsal/intrusive_list.h>

#include <nagisa/concurrency/call_in_critical_section.h>
#include <nagisa/concurrency/_forward_stop_token.h>

#include <nagisa/concurrency/environment.h>

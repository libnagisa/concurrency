#pragma once

// 公开门面：from_blocking_callback — 零拷贝作用域借用 / 阻塞会合序列源
//
// 组件分工：在三套推回调适配方案中，本组件面向"回调栈帧提供借用视图（std::span / T const&）+ 下游允许任意异步执行"场景：
// 通过将生产者线程阻塞在自身栈上的侵入式 wait_node 直至 ~next_op() 完成，兼具零拷贝生命周期安全与天然生产者背压（严禁在 ISR 中调用）。
//
// 分层解耦：本核心头不含 <mutex>/<condition_variable>/<memory>/<exception>，按需组合以下独立扩展头：
//   - <nagisa/concurrency/sequence/std_support.h>     : std_blocking_wait_policy / with_std_blocking_wait()
//   - <nagisa/concurrency/sequence/exception.h>       : catch_exceptions
//   - <nagisa/concurrency/sequence/shared_unfenced.h> : unregister_mode::shared_unfenced

#include "../_sequence/from_blocking_callback.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::emit_status;
using details::_sequence::offload_when;
namespace unregister_mode = details::_sequence::unregister_mode;
namespace stream_error = details::_sequence::stream_error;
using details::_sequence::error_types;
using details::_sequence::no_exception_policy;
using details::_sequence::blocking_wait_policy;
using details::_sequence::with_blocking_wait;
using details::_sequence::from_blocking_callback;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

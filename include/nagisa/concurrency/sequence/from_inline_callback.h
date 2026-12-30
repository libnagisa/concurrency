#pragma once

// 公开门面：from_inline_callback — 零缓冲严格同步直通序列源
//
// 组件分工：在三套推回调适配方案中，本组件面向"无中间缓冲 + 不可阻塞回调线程（含 ISR）+ 下游必同步完成"场景；
// 若下游需异步处理且接受值缓冲，请用 sequence/from_callback.h；若下游异步但必须零拷贝借用视图，请用 sequence/from_blocking_callback.h。
//
// 分层解耦：本核心头不含 <mutex>/<memory>/<exception>，按需组合以下独立扩展头：
//   - <nagisa/concurrency/sequence/std_support.h>     : with_std_mutex()
//   - <nagisa/concurrency/sequence/exception.h>       : catch_exceptions
//   - <nagisa/concurrency/sequence/shared_unfenced.h> : unregister_mode::shared_unfenced

#include "../_sequence/from_inline_callback.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::emit_status;
using details::_sequence::offload_when;
namespace unregister_mode = details::_sequence::unregister_mode;
using details::_sequence::error_types;
using details::_sequence::no_exception_policy;
using details::_sequence::with_critical_section;
using details::_sequence::from_inline_callback;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

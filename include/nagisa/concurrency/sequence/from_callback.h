#pragma once

// from_callback：缓冲型推送回调 sequence_sender 数据源（纯核心：零堆、零异常、零 <mutex>）。
//
// 适用场景：外部 API 为“注册一次回调，触发 N 次，结束时注销”的模式（传感器、串口/DMA、事件监听等）。
// 保证任意时刻至多一个活跃 next_op、O(1) 栈深排空防爆栈，并在 next_op 销毁且注销围栏满足后才发送终态。
//
// 必传策略：
//   - 临界区：裸机/自定义锁传 nc::with_critical_section(cs)；
//     宿主 std::mutex 请包含 <nagisa/concurrency/sequence/std_support.h> 并传 nc::with_std_mutex()。
// 可选策略（顺序无关）：
//   - 背压：drop_when_busy（默认）/ latest / bounded_fifo<N, overflow>（动态容量见 sequence/dynamic_fifo.h）
//   - 注销：sync_fenced（默认）/ offload_to(sched) / async_fenced（无围栏见 sequence/shared_unfenced.h）
//   - 错误与异常：error_types<E...> / item_error_types<E...> / drain_then_error / fail_fast；
//     捕获 C++ 异常请包含 <nagisa/concurrency/sequence/exception.h> 并传 nc::catch_exceptions。

#include "../_sequence/from_callback.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::emit_status;
using details::_sequence::overflow;
using details::_sequence::offload_when;

namespace backpressure = details::_sequence::backpressure;
namespace unregister_mode = details::_sequence::unregister_mode;
namespace stream_error = details::_sequence::stream_error;

using details::_sequence::error_types;
using details::_sequence::item_error_types;
using details::_sequence::no_exception_policy;
using details::_sequence::with_critical_section;
using details::_sequence::from_callback;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

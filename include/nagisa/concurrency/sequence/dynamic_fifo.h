#pragma once

// 可选扩展：运行期容量 FIFO 环形缓冲区（nc::backpressure::dynamic_fifo）。
// 通过偏特化 queue_for 与 is_backpressure_policy_v 接入纯核心，构造 op_state 时单次分配固定容量数组。

#include "../_sequence/dynamic_fifo.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

namespace backpressure = details::_sequence::backpressure;
using details::_sequence::dynamic_fifo_queue;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

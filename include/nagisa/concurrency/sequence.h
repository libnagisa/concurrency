#pragma once

// 序列模块（sequence）纯核心总头文件：零堆分配、零异常依赖、零 <mutex> 依赖。
//
// 整体分层划分：
//   - 基础原语层（_sequence/utils.h, policies.h）：
//       手动生命周期槽 storage_slot、定长环形缓冲 fixed_ring_buffer、零开销 item sender、
//       以及基于偏特化扩展的策略萃取体系（queue_for / unregister_storage_traits / ExceptionPolicy）。
//   - 核心排空引擎（_sequence/push_core.h）：
//       push_sequence_engine 将“单活跃 next_op 串行化 + O(1) 栈深排空 + 单调终态优先级格”
//       沉淀为共享 CRTP 引擎，由单源回调与多生产者通道共同复用。
//   - 数据源与通道层：
//       * from_callback           ：缓冲型推送回调源（异步/ISR 安全，通过背压策略解耦生产与消费）
//       * from_blocking_callback  ：阻塞会合型零拷贝回调源（生产者线程阻塞至下游消费完借用视图）
//       * from_inline_callback    ：同线程同步直通型零拷贝回调源（要求下游 next_op 同步完成）
//       * basic_channel / watch   ：多生产者通道与状态快照观测器（通过 as_sequence() 接入序列生态）
//   - 序列适配器层（take / filter）：
//       零堆分配组合算子；消费端直接复用 stdexec 生态的 exec::transform_each + exec::ignore_all_values。
//
// 可选宿主扩展（不使用 #if 自动探测，按需显式包含对应头文件并通过偏特化接入核心）：
//   - <nagisa/concurrency/sequence/std_support.h>     ：with_std_mutex()、std_blocking_wait_policy
//   - <nagisa/concurrency/sequence/exception.h>       ：catch_exceptions（捕获异常并转为 exception_ptr）
//   - <nagisa/concurrency/sequence/dynamic_fifo.h>    ：backpressure::dynamic_fifo（运行期容量环形队列）
//   - <nagisa/concurrency/sequence/shared_unfenced.h> ：unregister_mode::shared_unfenced（无围栏共享控制块）

#include "./sequence/from_callback.h"
#include "./sequence/from_blocking_callback.h"
#include "./sequence/from_inline_callback.h"
#include "./sequence/take.h"
#include "./sequence/filter.h"
#include "./channel.h"
#include "./watch.h"

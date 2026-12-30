#pragma once

/// @file channel.h
/// @brief 零堆分配、支持 ISR 与 stdexec sequence_sender 协议的异步通道。
///
/// 核心组件（纯独立头文件，零 <mutex> / <memory> / <exception> 依赖）：
///   - @c basic_channel<Item, QueuePolicy, CriticalSection, Errors...>：
///     通用异步通道，临界区通过 @c call_in_critical_section 参数化（支持 std::mutex、
///     自旋锁与裸机关中断守卫，命名与用法对齐 @c basic_trigger<Mutex>）。
///   - @c bounded_channel<Item, N, CriticalSection, Overflow, Errors...>：
///     固定容量环形 FIFO 通道（零堆分配）。
///   - @c latest_channel<Item, CriticalSection, Errors...>：
///     单槽覆写通道，消费者忙碌时仅保留最新一条元素。
///   - @c drop_channel<Item, CriticalSection, Errors...>：
///     0 容量通道：try_push 忙碌即丢弃，异步 push() 则表现为零缓冲汇合（rendezvous）。
///
/// 可选扩展按需单独包含：
///   - 捕获 C++ 异常（例如配合 exec::transform_each 等可能抛异常的下游）：
///     包含 @c <nagisa/concurrency/sequence/exception.h>，调用
///     @c ch.as_sequence(nc::catch_exceptions) 。
///   - 运行期指定容量的动态 FIFO 通道：
///     包含 @c <nagisa/concurrency/sequence/dynamic_fifo.h>，使用
///     @c nc::basic_channel<int, nc::backpressure::dynamic_fifo<>, std::mutex>{ cap } 。
///
/// 基本用法：
/// @code
///   nc::bounded_channel<int, 16, std::mutex> ch;
///   ch.try_push(1);                           // 非阻塞写入（ISR 中可用 try_push_from_isr）
///   co_await ch.push(2);                      // 异步背压写入（满时挂起在侵入式等待队列）
///   auto opt = co_await ch.pop();             // 异步单元素读取（nullopt 表示 EOF）
///   ch.close();                               // 关闭通道并排空剩余缓冲
///   // 序列消费：ch.as_sequence(nc::catch_exceptions) | exec::transform_each(...) | exec::ignore_all_values()
/// @endcode

#include "./_sequence/channel.h"
#include "./_sequence/environment.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::emit_status;
using details::_sequence::overflow;
namespace backpressure = details::_sequence::backpressure;
namespace stream_error = details::_sequence::stream_error;
using details::_sequence::no_exception_policy;

using details::_sequence::basic_channel;
using details::_sequence::bounded_channel;
using details::_sequence::latest_channel;
using details::_sequence::drop_channel;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

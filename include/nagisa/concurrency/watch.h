#pragma once

/// @file watch.h
/// @brief 零堆分配、多订阅者有状态可观察对象（watch）。
///
/// 核心组件（纯独立头文件，零 <mutex> / <memory> / <exception> 依赖）：
///   - @c basic_watch<T, CriticalSection>（别名 @c watch<T, CriticalSection>）：
///     持有最新状态值 @c T 与单调版本号，支持任意数量的并发订阅者（每个订阅者
///     的 operation_state 固定在调用方栈上，通过 @c dsal::intrusive_list 管理）。
///   - 当某个订阅者的 @c next_op 正在异步执行（忙碌）期间发生多次 @c set() / @c modify()，
///     中间版本会自动合并，该订阅者下一次只接收最新值；任意单个订阅者取消或通过
///     @c take(N) 退订均以 O(1) 摘链，完全不影响其他订阅者。
///   - 临界区通过 @c call_in_critical_section 参数化（支持 std::mutex、自旋锁、ISR 关中断）。
///
/// 可选扩展按需单独包含：
///   - 捕获 C++ 异常（例如配合 exec::transform_each 等可能抛异常的下游，或 T 的拷贝构造可能抛异常）：
///     包含 @c <nagisa/concurrency/sequence/exception.h>，调用
///     @c w.as_sequence(nc::catch_exceptions) 。
///
/// 基本用法：
/// @code
///   nc::watch<int, std::mutex> w{ 1 };
///   w.set(2);                                 // 更新值并通知所有空闲订阅者
///   w.modify([](int& v) { v += 10; });        // 临界区内就地修改
///   w.close();                                // 关闭后所有订阅者消费完最终值即以 set_value() 结束
///   // 订阅消费：w.as_sequence(nc::catch_exceptions) | exec::transform_each(...) | exec::ignore_all_values()
/// @endcode

#include "./_sequence/watch.h"
#include "./_sequence/environment.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::no_exception_policy;
using details::_sequence::basic_watch;
using details::_sequence::watch;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

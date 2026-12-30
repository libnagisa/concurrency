#pragma once

// take：限流序列适配器（仅转发前 N 个元素，在第 N 项完成后立即向上游发 set_stopped 中断）。
// 零堆、零异常，支持管道 `seq | nc::take(n)` 与函数 `nc::take(seq, n)`；外部未取消时以 set_value 正常收尾。

#include "../_sequence/take.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::take_t;
using details::take;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

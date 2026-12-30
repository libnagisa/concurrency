#pragma once

// 可选扩展：宿主标准库同步原语支持（nc::with_std_mutex() / nc::std_blocking_wait_policy / nc::with_std_blocking_wait()）。
// 核心序列头文件不含 <mutex> 与 <condition_variable>，宿主环境按需显式包含本头文件即可接入。

#include "../_sequence/std_support.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::with_std_mutex;
using details::_sequence::std_blocking_wait_policy;
using details::_sequence::with_std_blocking_wait;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

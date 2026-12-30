#pragma once

// filter：条件过滤序列适配器（零堆分配，以 const& 评估谓词以兼容只移动元素，默认无异常依赖）。
// 如需捕获谓词或下游 set_next/connect 抛出的异常，请包含 sequence/exception.h 并传入 nc::catch_exceptions。

#include "../_sequence/filter.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::filter_t;
using details::filter;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

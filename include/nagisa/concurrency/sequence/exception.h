#pragma once

// 可选扩展：C++ 异常捕获策略（nc::catch_exceptions）。
// 核心默认采用 no_exception_policy（零 <exception> 依赖、零 try/catch）；
// 显式包含本头文件并将 nc::catch_exceptions 传入序列源/适配器后，自动捕获异常并转为 set_error(std::exception_ptr)。

#include "../_sequence/exception.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::_sequence::std_exception_policy;
using details::_sequence::catch_exceptions;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

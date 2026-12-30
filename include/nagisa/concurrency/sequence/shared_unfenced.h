#pragma once

// 可选扩展：无围栏注销的引用计数控制块策略（nc::unregister_mode::shared_unfenced）。
// 通过偏特化 unregister_storage_traits 接入全部回调源，确保 op_state 销毁后迟到回调只观测到 detached 并安全返回 closed。

#include "../_sequence/shared_unfenced.h"

#include "../_sequence/environment.h"
#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

namespace unregister_mode = details::_sequence::unregister_mode;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

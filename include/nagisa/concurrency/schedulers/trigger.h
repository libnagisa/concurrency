#pragma once

#include "./_trigger/requeue_policy.h"
#include "./_trigger/trigger.h"

#include "./_trigger/environment.h"

NAGISA_BUILD_LIB_BEGIN

using details::trigger_task;
namespace run_policy = details::run_policy;
namespace requeue_policy = details::requeue_policy;
using details::queue_at_front;
using details::queue_at_back;
using details::basic_trigger;
#if __has_include(<mutex>)
using details::trigger;
#endif

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

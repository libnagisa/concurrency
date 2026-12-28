#pragma once

#include "./_run_loop/intrusive_queue.h"
#include "./_run_loop/wait_policy.h"
#include "./_run_loop/atomic_intrusive_queue.h"
#include "./_run_loop/run_loop.h"

#include <nagisa/concurrency/environment.h>

NAGISA_BUILD_LIB_BEGIN

using details::intrusive_queue;
using details::run_loop_wait_policy_for;
using details::isr_run_loop_wait_policy_for;
using details::atomic_intrusive_queue;
using details::run_loop_base;
using details::basic_run_loop;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

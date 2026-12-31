#pragma once

#include "./_sequence/basic_push_sequence.h"
#include "./_sequence/take.h"

#include "./_sequence/environment.h"

NAGISA_BUILD_LIB_BEGIN

using details::empty_t;
using details::null_mutex;
using details::type_list;
using details::slot_span;
using details::offload_on_callback;
using details::offload_always;

namespace stream_error = details::stream_error;
namespace queue_overflow = details::queue_overflow;
namespace wait_policy = details::wait_policy;
namespace slot = details::slot;
namespace backpressure = details::backpressure;
namespace recursion = details::recursion;
namespace lifecycle = details::lifecycle;

namespace concepts
{
	// 外层 4 个 Policy 本身的 concept
	using details::slot_policy;
	using details::backpressure_policy;
	using details::recursion_policy;
	using details::lifecycle_policy;

	// 辅助策略与内层运行时对象 concept
	using details::overflow_policy;
	using details::offload_condition;
	using details::sync_unregister_handle;
	using details::async_unregister_handle;
	using details::valid_sync_reg_result;
	using details::slot_acquire_result;
	using details::slot_pool;
	using details::range_slot_pool;
	using details::next_item;
	using details::lane_handle;
	using details::recursion_driver;
	using details::complete_outcome;
	using details::backpressure_controller;
	using details::terminal_handle;
	using details::lifecycle_state;
}

using details::basic_push_sequence_sender;
using details::make_push_sequence;
using details::from_inline_callback;
using details::from_callback;
using details::from_blocking_callback;
using details::take;

NAGISA_BUILD_LIB_END

#include <nagisa/build_lib/destruct.h>

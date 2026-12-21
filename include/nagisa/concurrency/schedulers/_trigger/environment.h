#pragma once


#include <concepts>
#include <iterator>
#include <type_traits>
#include <utility>
#include <atomic>
#include <memory>
#include <optional>

#if !__has_include(<stdexec/execution.hpp>)
#	error "the nagisa.concurrency library requires a C++20 compiler with support for the stdexec library"
#endif

#include <stdexec/execution.hpp>

#include <nagisa/dsal/intrusive_list.h>

#include <nagisa/concurrency/call_in_critical_section.h>

#include <nagisa/concurrency/environment.h>

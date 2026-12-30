find_package(Threads REQUIRED)
find_path(STDEXEC_INCLUDE_DIR
	NAMES stdexec/execution.hpp
	HINTS
		"$ENV{NAGISA_LIBRARY_ROOT}/stdexec/include"
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../../../stdexec/include"
)
if(NOT STDEXEC_INCLUDE_DIR)
	message(FATAL_ERROR "stdexec/execution.hpp not found; set STDEXEC_INCLUDE_DIR")
endif()

function(nagisa_concurrency_blocking_callback_test name)
	add_executable(blocking_callback_${name} ${name}.cpp)
	target_link_libraries(blocking_callback_${name} PRIVATE nagisa::concurrency doctest::doctest Threads::Threads)
	target_include_directories(blocking_callback_${name} PRIVATE "${STDEXEC_INCLUDE_DIR}")
	set_target_properties(blocking_callback_${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	if(MSVC)
		target_compile_options(blocking_callback_${name} PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100)
	else()
		target_compile_options(blocking_callback_${name} PRIVATE -Wall -Wextra)
	endif()
	add_test(NAME blocking_callback.${name} COMMAND blocking_callback_${name})
	set_tests_properties(blocking_callback.${name} PROPERTIES TIMEOUT 30)
endfunction()

nagisa_concurrency_blocking_callback_test(blocking_callback)
nagisa_concurrency_blocking_callback_test(inline_callback)

add_executable(blocking_callback_no_exceptions no_exceptions.cpp)
target_link_libraries(blocking_callback_no_exceptions PRIVATE nagisa::concurrency Threads::Threads)
target_include_directories(blocking_callback_no_exceptions PRIVATE "${STDEXEC_INCLUDE_DIR}")
set_target_properties(blocking_callback_no_exceptions PROPERTIES
	CXX_STANDARD 26
	CXX_STANDARD_REQUIRED ON
	CXX_EXTENSIONS OFF
)
if(MSVC)
	target_compile_options(blocking_callback_no_exceptions PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100 /EHs-c-)
else()
	target_compile_options(blocking_callback_no_exceptions PRIVATE -Wall -Wextra -fno-exceptions)
endif()
add_test(NAME blocking_callback.no_exceptions COMMAND blocking_callback_no_exceptions)
set_tests_properties(blocking_callback.no_exceptions PROPERTIES TIMEOUT 30)

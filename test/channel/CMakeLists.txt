find_package(Threads REQUIRED)

find_path(STDEXEC_INCLUDE_DIR
	NAMES stdexec/execution.hpp
	HINTS
		"$ENV{NAGISA_LIBRARY_ROOT}/stdexec/include"
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../../../stdexec/include"
)
if(NOT STDEXEC_INCLUDE_DIR)
	message(FATAL_ERROR "stdexec/execution.hpp not found; set NAGISA_LIBRARY_ROOT or add stdexec to the include path")
endif()

function(nagisa_concurrency_channel_test name)
	add_executable(channel_${name} ${name}.cpp)
	target_link_libraries(channel_${name} PRIVATE nagisa::concurrency doctest::doctest Threads::Threads)
	target_include_directories(channel_${name} PRIVATE
		"${STDEXEC_INCLUDE_DIR}"
		"${CMAKE_CURRENT_SOURCE_DIR}"
	)
	set_target_properties(channel_${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	if(MSVC)
		target_compile_options(channel_${name} PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100)
	endif()
	add_test(NAME channel.${name} COMMAND channel_${name})
	set_tests_properties(channel.${name} PROPERTIES TIMEOUT 60)
endfunction()

nagisa_concurrency_channel_test(channel_basic)
nagisa_concurrency_channel_test(channel_async_backpressure)
nagisa_concurrency_channel_test(channel_stress)
nagisa_concurrency_channel_test(watch_tests)

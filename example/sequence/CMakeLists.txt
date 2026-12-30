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

function(nagisa_concurrency_sequence_example name)
	add_executable(example_sequence_${name} ${name}.cpp)
	target_link_libraries(example_sequence_${name} PRIVATE nagisa::concurrency Threads::Threads)
	target_include_directories(example_sequence_${name} PRIVATE "${STDEXEC_INCLUDE_DIR}")
	set_target_properties(example_sequence_${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	if(MSVC)
		target_compile_options(example_sequence_${name} PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100)
	endif()
	add_test(NAME example.sequence.${name} COMMAND example_sequence_${name})
	set_tests_properties(example.sequence.${name} PROPERTIES TIMEOUT 30)
endfunction()

nagisa_concurrency_sequence_example(from_callback_basic)
nagisa_concurrency_sequence_example(unregister_modes)
nagisa_concurrency_sequence_example(isr_baremetal_style)
nagisa_concurrency_sequence_example(channel_and_watch)
nagisa_concurrency_sequence_example(zero_copy_callbacks)

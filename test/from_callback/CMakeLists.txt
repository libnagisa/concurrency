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

function(nagisa_concurrency_from_callback_test name)
	add_executable(from_callback_${name} ${name}.cpp)
	target_link_libraries(from_callback_${name} PRIVATE nagisa::concurrency doctest::doctest Threads::Threads)
	target_include_directories(from_callback_${name} PRIVATE "${STDEXEC_INCLUDE_DIR}")
	set_target_properties(from_callback_${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	if(MSVC)
		target_compile_options(from_callback_${name} PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100)
	endif()
	add_test(NAME from_callback.${name} COMMAND from_callback_${name})
	set_tests_properties(from_callback.${name} PROPERTIES TIMEOUT 30)
endfunction()

nagisa_concurrency_from_callback_test(basic)
nagisa_concurrency_from_callback_test(lifecycle)
nagisa_concurrency_from_callback_test(unregister_and_concurrent)

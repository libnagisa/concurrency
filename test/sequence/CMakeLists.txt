find_package(Threads REQUIRED)

function(nagisa_add_seq_test name source)
	add_executable(${name} ${source})
	target_link_libraries(${name} PRIVATE nagisa::concurrency doctest::doctest Threads::Threads)
	set_target_properties(${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	target_compile_options(${name} PRIVATE -Wall -Wextra)
	target_compile_definitions(${name} PRIVATE DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN STDEXEC_ENABLE_EXTRA_TYPE_CHECKING=1)
	add_test(NAME ${name} COMMAND ${name})
endfunction()

nagisa_add_seq_test(nagisa_seq_core_policies core_policies.cpp)

add_executable(nagisa_seq_no_exceptions no_exceptions.cpp)
target_link_libraries(nagisa_seq_no_exceptions PRIVATE nagisa::concurrency)
set_target_properties(nagisa_seq_no_exceptions PROPERTIES
	CXX_STANDARD 26
	CXX_STANDARD_REQUIRED ON
	CXX_EXTENSIONS OFF
)
target_compile_options(nagisa_seq_no_exceptions PRIVATE -fno-exceptions -Wall -Wextra -Werror)
target_compile_definitions(nagisa_seq_no_exceptions PRIVATE STDEXEC_ENABLE_EXTRA_TYPE_CHECKING=1)
add_test(NAME nagisa_seq_no_exceptions COMMAND nagisa_seq_no_exceptions)

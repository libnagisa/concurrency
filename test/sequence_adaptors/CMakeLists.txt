find_package(Threads REQUIRED)
find_path(STDEXEC_INCLUDE_DIR
	NAMES exec/sequence_senders.hpp
	HINTS
		"$ENV{NAGISA_LIBRARY_ROOT}/stdexec/include"
		"${CMAKE_CURRENT_SOURCE_DIR}/../../../../../stdexec/include"
)
if(NOT STDEXEC_INCLUDE_DIR)
	message(FATAL_ERROR "exec/sequence_senders.hpp not found; set STDEXEC_INCLUDE_DIR")
endif()

function(nagisa_concurrency_sequence_adaptors_test name)
	add_executable(sequence_adaptors_${name} ${name}.cpp)
	target_link_libraries(sequence_adaptors_${name} PRIVATE nagisa::concurrency doctest::doctest Threads::Threads)
	target_include_directories(sequence_adaptors_${name} PRIVATE "${STDEXEC_INCLUDE_DIR}")
	set_target_properties(sequence_adaptors_${name} PROPERTIES
		CXX_STANDARD 26
		CXX_STANDARD_REQUIRED ON
		CXX_EXTENSIONS OFF
	)
	if(MSVC)
		target_compile_options(sequence_adaptors_${name} PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100)
	else()
		target_compile_options(sequence_adaptors_${name} PRIVATE -Wall -Wextra)
	endif()
	add_test(NAME sequence_adaptors.${name} COMMAND sequence_adaptors_${name})
	set_tests_properties(sequence_adaptors.${name} PROPERTIES TIMEOUT 30)
endfunction()

nagisa_concurrency_sequence_adaptors_test(basic)
nagisa_concurrency_sequence_adaptors_test(composition)
nagisa_concurrency_sequence_adaptors_test(errors_and_cancel)

add_executable(sequence_adaptors_no_exceptions no_exceptions.cpp)
target_link_libraries(sequence_adaptors_no_exceptions PRIVATE nagisa::concurrency Threads::Threads)
target_include_directories(sequence_adaptors_no_exceptions PRIVATE "${STDEXEC_INCLUDE_DIR}")
set_target_properties(sequence_adaptors_no_exceptions PROPERTIES
	CXX_STANDARD 26
	CXX_STANDARD_REQUIRED ON
	CXX_EXTENSIONS OFF
)
if(MSVC)
	target_compile_options(sequence_adaptors_no_exceptions PRIVATE /W3 /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4100 /EHs-c-)
else()
	target_compile_options(sequence_adaptors_no_exceptions PRIVATE -Wall -Wextra -fno-exceptions)
endif()
add_test(NAME sequence_adaptors.no_exceptions COMMAND sequence_adaptors_no_exceptions)
set_tests_properties(sequence_adaptors.no_exceptions PROPERTIES TIMEOUT 30)

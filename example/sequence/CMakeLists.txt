add_executable(nagisa_seq_example_basic basic_policies.cpp)
target_link_libraries(nagisa_seq_example_basic PRIVATE nagisa::concurrency)
set_target_properties(nagisa_seq_example_basic PROPERTIES
	CXX_STANDARD 26
	CXX_STANDARD_REQUIRED ON
	CXX_EXTENSIONS OFF
)

add_executable(nagisa_seq_example_isr isr_baremetal_style.cpp)
target_link_libraries(nagisa_seq_example_isr PRIVATE nagisa::concurrency)
set_target_properties(nagisa_seq_example_isr PROPERTIES
	CXX_STANDARD 26
	CXX_STANDARD_REQUIRED ON
	CXX_EXTENSIONS OFF
)
target_compile_options(nagisa_seq_example_isr PRIVATE -fno-exceptions)

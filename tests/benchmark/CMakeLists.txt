# What the controller's own work costs (#98). Off by default: the expected
# allocation counts hold for the toolchain of the ci-linux-release-strict preset,
# which switches it on. It replaces operator new, so no sanitizer build has it.
# GCC and Clang only.

add_executable(controller_benchmark controller_benchmark.cpp)
target_include_directories(controller_benchmark PRIVATE ${CMAKE_SOURCE_DIR}/core)
target_include_directories(controller_benchmark SYSTEM PRIVATE ${CMAKE_BINARY_DIR}/core)
target_link_libraries(controller_benchmark PRIVATE
    anolis_runtime
    anolis_state
    anolis_control
    anolis_provider
    anolis_registry
    anolis_events
    anolis_proto
    protobuf::libprotobuf
)
anolis_apply_warnings(controller_benchmark)

add_test(NAME controller_benchmark_allocations COMMAND controller_benchmark --check)
set_tests_properties(controller_benchmark_allocations PROPERTIES LABELS "benchmark")

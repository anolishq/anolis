# The provider behind tests/recording/test_recording.py.

find_package(nlohmann_json CONFIG REQUIRED)

add_executable(scripted_provider scripted_provider.cpp)
target_include_directories(scripted_provider SYSTEM PRIVATE ${CMAKE_BINARY_DIR}/core)
target_link_libraries(scripted_provider PRIVATE
    anolis_proto
    protobuf::libprotobuf
    nlohmann_json::nlohmann_json
)
anolis_apply_warnings(scripted_provider)

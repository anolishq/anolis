# Anolis Core - Runtime Executable

# Generate protobuf from anolis-protocol
include(FetchContent)
FetchContent_Declare(
    anolis_protocol
    URL https://github.com/anolishq/anolis-protocol/releases/download/v1.11.0/anolis-protocol-1.11.0-source.tar.gz
    URL_HASH SHA256=272adb6db61210735a76dcda854a8f4ef77f3739f5b202097450088b3a43ed0d
)
FetchContent_MakeAvailable(anolis_protocol)
set(ADPP_PROTO_IMPORT_ROOT "${anolis_protocol_SOURCE_DIR}/proto")
set(ADPP_PROTO_V1_DIR "${ADPP_PROTO_IMPORT_ROOT}/anolis/deviceprovider/v1")
set(ADPP_PROTO_ENVELOPE "${ADPP_PROTO_V1_DIR}/envelope.proto")

if(NOT EXISTS "${ADPP_PROTO_ENVELOPE}")
    message(FATAL_ERROR
        "ADPP proto not found at: ${ADPP_PROTO_ENVELOPE}\n"
        "FetchContent source dir: ${anolis_protocol_SOURCE_DIR}\n"
        "Set FETCHCONTENT_SOURCE_DIR_ANOLIS_PROTOCOL to use a local clone."
    )
endif()

file(GLOB ADPP_PROTOS "${ADPP_PROTO_V1_DIR}/*.proto")
if(NOT ADPP_PROTOS)
    message(FATAL_ERROR
        "No ADPP v1 proto files found under: ${ADPP_PROTO_V1_DIR}\n"
        "Expected split protocol layout from anolis-protocol PR #1."
    )
endif()

# Generate build config header used by shared headers for feature-flag consistency
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/anolis_build_config.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/anolis_build_config.hpp
    @ONLY
)

# Use modern protobuf_generate instead of deprecated protobuf_generate_cpp
add_library(anolis_proto OBJECT ${ADPP_PROTOS})
target_link_libraries(anolis_proto PUBLIC protobuf::libprotobuf)
target_include_directories(anolis_proto SYSTEM PUBLIC ${CMAKE_CURRENT_BINARY_DIR})

protobuf_generate(
    TARGET anolis_proto
    LANGUAGE cpp
    IMPORT_DIRS ${ADPP_PROTO_IMPORT_ROOT}
    PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}
)

# Also disable clang-tidy on the generated protobuf target itself to prevent reruns via compile_commands
set_property(TARGET anolis_proto PROPERTY CXX_CLANG_TIDY "")

# Logging library
add_library(anolis_logging STATIC
    logging/logger.cpp
)
target_include_directories(anolis_logging PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
anolis_apply_warnings(anolis_logging)

# Which build this is (#577): the commit is read at every build.
set(ANOLIS_BUILD_ID "local" CACHE STRING "What made this build, such as a release tag or a CI run")
if(NOT ANOLIS_BUILD_ID MATCHES "^[A-Za-z0-9._/+-]+$")
    message(FATAL_ERROR "ANOLIS_BUILD_ID is '${ANOLIS_BUILD_ID}'; use letters, digits and . _ / + -")
endif()
add_custom_target(anolis_build_id
    COMMAND ${CMAKE_COMMAND}
        -D SOURCE_DIR=${PROJECT_SOURCE_DIR}
        -D BUILD_ID=${ANOLIS_BUILD_ID}
        -D OUT=${CMAKE_CURRENT_BINARY_DIR}/anolis_build_id.hpp
        -P ${CMAKE_CURRENT_SOURCE_DIR}/write_build_id.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/anolis_build_id.hpp
    COMMENT "Reading the commit being built"
    VERBATIM
)
find_package(nlohmann_json CONFIG REQUIRED)
add_library(anolis_build_info STATIC
    build_info.cpp
)
add_dependencies(anolis_build_info anolis_build_id)
target_include_directories(anolis_build_info PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(anolis_build_info PUBLIC
    nlohmann_json::nlohmann_json
)
anolis_apply_warnings(anolis_build_info)

# Run registry library (#7 run/experiment identity; append-only JSONL)
find_package(nlohmann_json CONFIG REQUIRED)
add_library(anolis_runs STATIC
    runs/run_journal.cpp
)
target_include_directories(anolis_runs PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(anolis_runs PUBLIC
    anolis_build_info
    anolis_logging
    nlohmann_json::nlohmann_json
)
anolis_apply_warnings(anolis_runs)

# Automation support library (parameter facilities without BehaviorTree dependency)
add_library(anolis_automation_support STATIC
    automation/parameter_manager.cpp
)
target_include_directories(anolis_automation_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(anolis_automation_support PUBLIC
    anolis_logging
)
anolis_apply_warnings(anolis_automation_support)

# Provider host library
add_library(anolis_provider STATIC
    provider/child_signals.cpp
    provider/framed_stdio_client.cpp
    provider/provider_process.cpp
    provider/provider_handle.cpp
    provider/provider_supervisor.cpp
    provider/value_codec.cpp
    provider/device_codec.cpp
    provider/health_codec.cpp
    provider/provider_turn.cpp
    provider/loop_progress.cpp
    provider/heartbeat_sender.cpp
)

target_include_directories(anolis_provider PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(anolis_provider PUBLIC
    anolis_proto
    anolis_logging
    protobuf::libprotobuf
)
anolis_apply_warnings(anolis_provider)

# Registry library
add_library(anolis_registry STATIC
    registry/device_registry.cpp
    registry/kept_per_inventory.cpp
    registry/provider_registry.cpp
)

if(ANOLIS_CHECK_INVENTORY)
    target_compile_definitions(anolis_registry PRIVATE ANOLIS_CHECK_INVENTORY)
endif()

target_include_directories(anolis_registry PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(anolis_registry PUBLIC
    anolis_proto
    anolis_provider
    anolis_logging
    protobuf::libprotobuf
)
anolis_apply_warnings(anolis_registry)

# Events library
add_library(anolis_events STATIC
    events/event_emitter.cpp
)

target_include_directories(anolis_events PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_include_directories(anolis_events SYSTEM PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_link_libraries(anolis_events PUBLIC
    anolis_logging
)
anolis_apply_warnings(anolis_events)

# Telemetry library (InfluxDB sink)
add_library(anolis_telemetry STATIC
    telemetry/influx_sink.cpp
)

target_include_directories(anolis_telemetry PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(anolis_telemetry PUBLIC
    anolis_events
    httplib::httplib
)
anolis_apply_warnings(anolis_telemetry)

# Shutdown latch, read by the runtime main loop, which passes it to the poll loop (#350)
add_library(anolis_signal STATIC
    runtime/signal_handler.cpp
)
target_include_directories(anolis_signal PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
anolis_apply_warnings(anolis_signal)

# State cache library
add_library(anolis_state STATIC
    state/device_loss_book.cpp
    state/state_cache.cpp
)

target_include_directories(anolis_state PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(anolis_state PUBLIC
    anolis_proto
    anolis_provider
    anolis_registry
    anolis_events
    protobuf::libprotobuf
)
anolis_apply_warnings(anolis_state)

# Health snapshot library: the shared provider/device health view consumed by
# both /v0/providers/health and the InfluxDB health ingestion (#203).
add_library(anolis_health STATIC
    health/health_snapshot.cpp
    health/health_reports.cpp
    telemetry/health_snapshot_task.cpp
)

target_include_directories(anolis_health PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(anolis_health PUBLIC
    anolis_proto
    anolis_provider
    anolis_registry
    anolis_state
    anolis_telemetry
    protobuf::libprotobuf
)
anolis_apply_warnings(anolis_health)

# Authority: what can withdraw permission, who is asking, and the pure
# functions that judge a call and a mode change (#1208). Links nothing, so it
# builds without protobuf or vcpkg.
add_library(anolis_authority STATIC
    control/authority.cpp
    control/runtime_mode.cpp
)
target_include_directories(anolis_authority PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
anolis_apply_warnings(anolis_authority)

# Call router library
add_library(anolis_control STATIC
    control/call_router.cpp
    control/latch_store.cpp
    control/latch_writer.cpp
    control/mode_manager.cpp
    control/safe_state.cpp
    control/stop_chain.cpp
)

target_include_directories(anolis_control PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(anolis_control PUBLIC
    anolis_authority
    anolis_proto
    anolis_provider
    anolis_registry
    anolis_state
    anolis_logging
    protobuf::libprotobuf
    nlohmann_json::nlohmann_json
)
anolis_apply_warnings(anolis_control)

# Automation library (Behavior Trees)
if(ANOLIS_ENABLE_AUTOMATION)
    find_package(behaviortree_cpp CONFIG REQUIRED)
    find_package(tinyxml2 CONFIG REQUIRED)

    add_library(anolis_automation STATIC
        automation/automation_engine.cpp
        automation/bt_runtime.cpp
        automation/bt_nodes.cpp
        automation/node_model.cpp
        automation/definition_check.cpp
    )

    target_include_directories(anolis_automation PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    )

    find_package(OpenSSL REQUIRED)
    find_package(nlohmann_json CONFIG REQUIRED)
    target_link_libraries(anolis_automation PUBLIC
        anolis_state
        anolis_control
        anolis_automation_support
        BT::behaviortree_cpp
        tinyxml2::tinyxml2
        nlohmann_json::nlohmann_json
        OpenSSL::Crypto
    )
    anolis_apply_warnings(anolis_automation)
endif()

# HTTP server library
find_package(httplib CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_library(anolis_http STATIC
    http/auth.cpp
    http/json.cpp
    http/server.cpp
    http/handlers/device_handlers.cpp
    http/handlers/state_handlers.cpp
    http/handlers/control_handlers.cpp
    http/handlers/system_handlers.cpp
    http/handlers/run_handlers.cpp
)

target_include_directories(anolis_http PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

find_package(OpenSSL REQUIRED)
target_link_libraries(anolis_http PRIVATE OpenSSL::Crypto)
target_link_libraries(anolis_http PUBLIC
    anolis_proto
    anolis_provider
    anolis_registry
    anolis_state
    anolis_health
    anolis_control
    anolis_automation_support
    anolis_runs
    httplib::httplib
    nlohmann_json::nlohmann_json
    protobuf::libprotobuf
)
if(ANOLIS_ENABLE_AUTOMATION)
    target_link_libraries(anolis_http PUBLIC anolis_automation)
endif()
anolis_apply_warnings(anolis_http)

# Runtime library (config + bootstrap)
find_package(yaml-cpp CONFIG REQUIRED)

add_library(anolis_runtime STATIC
    runtime/config.cpp
    runtime/runtime.cpp
    runtime/actuation_gate.cpp
    runtime/ownership_validation.cpp
    runtime/poll_hint_check.cpp
    runtime/min_rate_check.cpp
)

target_include_directories(anolis_runtime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(anolis_runtime PUBLIC
    anolis_proto
    anolis_provider
    anolis_registry
    anolis_state
    anolis_control
    anolis_http
    anolis_telemetry
    anolis_health
    anolis_automation_support
    anolis_build_info
    anolis_signal
    yaml-cpp::yaml-cpp
    protobuf::libprotobuf
)
if(ANOLIS_ENABLE_AUTOMATION)
    target_link_libraries(anolis_runtime PUBLIC anolis_automation)
endif()
anolis_apply_warnings(anolis_runtime)

# Minimal runtime executable
add_executable(anolis-runtime
    src/main.cpp
)

target_include_directories(anolis-runtime PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_include_directories(anolis-runtime SYSTEM PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}  # Generated headers
)

target_link_libraries(anolis-runtime PRIVATE
    anolis_runtime
)
anolis_apply_warnings(anolis-runtime)

if(WIN32)
    target_compile_definitions(anolis-runtime PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

/**
 * @file http_handlers_test.cpp
 * @brief Unit tests for HTTP server handlers
 *
 * Tests all HTTP endpoints with mocked dependencies to ensure:
 * - Correct JSON encoding/decoding
 * - Proper error responses (404, 400, 503)
 * - Path parameter parsing
 * - Provider availability checks
 * - CORS header inclusion
 *
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <httplib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "control/call_router.hpp"
#include "control/safe_state.hpp"
#include "control/stop_chain.hpp"
#include "events/event_emitter.hpp"
#include "http/json.hpp"
#include "http/server.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "provider/provider_supervisor.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "runs/run_journal.hpp"
#include "runtime/config.hpp"
#include "state/device_loss_book.hpp"
#include "state/state_cache.hpp"
#include "telemetry/influx_sink.hpp"

#if ANOLIS_ENABLE_AUTOMATION
#include <openssl/evp.h>

#include "automation/bt_runtime.hpp"
#include "control/mode_manager.hpp"
#endif

// HttpHandlersTest disabled under ThreadSanitizer due to cpp-httplib incompatibility.
// The library's internal threading triggers TSAN segfaults during server initialization.
// All concurrency tests (Registry, StateCache, EventEmitter) pass - the issue is specific
// to httplib's listen/bind threading model, not anolis code.
//
// This is acceptable because:
// - These tests validate HTTP endpoint functionality, not concurrency
// - The anolis HTTP code itself is straightforward without complex threading
// - The concurrency safety of kernel components is thoroughly tested elsewhere
#if defined(__SANITIZE_THREAD__)
// GCC automatically defines __SANITIZE_THREAD__ when -fsanitize=thread is used
#define ANOLIS_SKIP_HTTP_TESTS 1
#elif defined(__has_feature)
// Clang requires checking __has_feature(thread_sanitizer)
#if __has_feature(thread_sanitizer)
#define ANOLIS_SKIP_HTTP_TESTS 1
#else
#define ANOLIS_SKIP_HTTP_TESTS 0
#endif
#else
#define ANOLIS_SKIP_HTTP_TESTS 0
#endif

#if !ANOLIS_SKIP_HTTP_TESTS

using namespace anolis;
using namespace anolis::http;
using namespace testing;
using namespace anolis::tests;

// Protobuf type aliases
using Device = anolis::deviceprovider::v1::Device;
using DescribeDeviceResponse = anolis::deviceprovider::v1::DescribeDeviceResponse;
using ReadSignalsResponse = anolis::deviceprovider::v1::ReadSignalsResponse;

/**
 * @brief Test fixture for HTTP handler tests
 *
 * Creates a real HttpServer with mocked provider dependencies.
 * Binds port 0 and connects to the port the OS assigned, so parallel
 * test processes never collide on a port.
 */
class HttpHandlersTest : public Test {
protected:
    void SetUp() override {
        // Create kernel components
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);

        // Create mock provider
        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "test_provider";

        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));
        // Default: no provider-reported health; individual tests override.
        EXPECT_CALL(*mock_provider, get_health(_)).WillRepeatedly(Return(false));

        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        provider_registry->add_provider("test_provider", mock_provider);

        // Configure HTTP server for testing
        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;                      // OS-assigned port
        http_config.cors_allowed_origins = {"*"};  // Allow CORS for testing

        // Create HTTP server
        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));

        // Start server
        std::string error;
        ASSERT_TRUE(server->start(error)) << "Failed to start HTTP server: " << error;

        // Give server time to bind
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // Create HTTP client
        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);  // 1 second timeout
    }

    void TearDown() override {
        client.reset();
        server->stop();
        server.reset();
    }

    /**
     * @brief Register a mock device with the registry
     */
    void RegisterMockDevice(const std::string& device_id = "test_device", bool polled = false) {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id(device_id);
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device(device_id, _))
            .WillOnce(Invoke([device_id, polled](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id(device_id);

                auto* caps = response.mutable_capabilities();

                // Add a signal (using string signal_id)
                auto* signal = caps->add_signals();
                signal->set_signal_id("1");  // Signal ID as string
                signal->set_name("temperature");
                signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                if (polled) {
                    signal->set_poll_hint_hz(1.0);
                }

                // Add a function
                auto* fn = caps->add_functions();
                fn->set_name("reset");
                fn->set_function_id(100);

                return true;
            }));

        registry->discover_provider("test_provider", *mock_provider);
    }

    void RegisterMockDeviceWithUint64ArgRange(const std::string& device_id = "test_device") {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id(device_id);
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device(device_id, _))
            .WillOnce(Invoke([device_id](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id(device_id);

                auto* caps = response.mutable_capabilities();

                auto* fn = caps->add_functions();
                fn->set_name("set_counter");
                fn->set_function_id(200);

                auto* arg = fn->add_args();
                arg->set_name("counter");
                arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_UINT64);
                arg->set_required(true);
                arg->set_min_uint64((std::numeric_limits<uint64_t>::max() / 2) + 1);
                arg->set_max_uint64(std::numeric_limits<uint64_t>::max());

                return true;
            }));

        registry->discover_provider("test_provider", *mock_provider);
    }

    void RegisterMockDeviceWithCategories(const std::string& device_id = "test_device") {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id(device_id);
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device(device_id, _))
            .WillOnce(Invoke([device_id](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id(device_id);
                auto* caps = response.mutable_capabilities();

                auto* actuate = caps->add_functions();
                actuate->set_name("set_heater");
                actuate->set_function_id(10);
                actuate->mutable_policy()->set_category(
                    anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE);
                actuate->mutable_policy()->add_allowed_modes("MANUAL");
                actuate->mutable_policy()->add_allowed_modes("AUTO");
                actuate->mutable_policy()->set_min_interval_ms(250);

                auto* read = caps->add_functions();
                read->set_name("read_temp");
                read->set_function_id(11);
                read->mutable_policy()->set_category(anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_READ);

                auto* config = caps->add_functions();
                config->set_name("calibrate");
                config->set_function_id(12);
                config->mutable_policy()->set_category(
                    anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
                config->mutable_policy()->set_requires_lease(true);

                // An out-of-range category (e.g. a newer provider's future
                // enum value) must fail closed, not silently become safe. The
                // out-of-range cast is the scenario under test.
                auto* unknown = caps->add_functions();
                unknown->set_name("future_op");
                unknown->set_function_id(13);
                // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
                const auto future_category = static_cast<anolis::deviceprovider::v1::FunctionPolicy_Category>(99);
                unknown->mutable_policy()->set_category(future_category);

                return true;
            }));

        registry->discover_provider("test_provider", *mock_provider);
    }

    /**
     * @brief Populate state cache with test data
     *
     * Simplified version - directly calls read_signals on provider
     */
    void PopulateStateCache(const std::string& device_id = "test_device") {
        EXPECT_CALL(*mock_provider, read_signals(device_id, _, _, _))
            .WillOnce(Invoke([](const std::string&, const std::vector<std::string>&, ReadSignalsResponse& response,
                                anolis::deviceprovider::v1::Status_Code&) {
                auto* value = response.add_values();
                value->set_signal_id("1");
                value->mutable_value()->set_double_value(23.5);
                value->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
                return true;
            }));

        state_cache->poll_once(*provider_registry);
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

//=============================================================================
// Device Handler Tests
//=============================================================================

// #393: a configured port of 0 binds a port the OS assigns, and get_port()
// reports that port rather than the configured 0.
// #561: the startup route log lists every run-registry route the server
// registers, not only the older ones.
TEST(HttpServerRoutesLogTest, ListsTheRunRegistryRoutes) {
    registry::DeviceRegistry registry;
    state::StateCache state_cache(registry, 100);
    control::CallRouter call_router(registry, state_cache);
    registry::ProviderRegistry provider_registry{registry};
    runtime::HttpConfig http_config;
    http_config.enabled = true;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    HttpServer server(http_config, 100, HttpServerDependencies(registry, state_cache, call_router, provider_registry));

    std::ostringstream captured;
    std::streambuf* old_buf = std::cerr.rdbuf(captured.rdbuf());
    std::string error;
    const bool started = server.start(error);
    std::cerr.rdbuf(old_buf);
    ASSERT_TRUE(started) << error;
    // stop() before the listen thread is up never returns (it joins a listen
    // that starts after the stop), so wait until the server answers.
    httplib::Client client("127.0.0.1", server.get_port());
    bool answered = false;
    for (int i = 0; i < 100 && !answered; ++i) {
        answered = static_cast<bool>(client.Get("/v0/devices"));
        if (!answered) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    ASSERT_TRUE(answered) << "server never answered";
    server.stop();

    const std::string log = captured.str();
    for (const char* route :
         {"POST /v0/runs\n", "GET  /v0/runs\n", "GET  /v0/runs/{run_id}\n", "POST /v0/runs/{run_id}/close",
          "POST /v0/runs/{run_id}/events", "GET  /v0/runs/{run_id}/events"}) {
        EXPECT_NE(log.find(route), std::string::npos) << "missing route: " << route << "\n" << log;
    }
}

TEST_F(HttpHandlersTest, PortZeroReportsTheAssignedPort) {
    EXPECT_GT(server->get_port(), 0);
    auto res = client->Get("/v0/devices");
    ASSERT_TRUE(res) << "Request failed";
    EXPECT_EQ(res->status, 200);
}

TEST_F(HttpHandlersTest, GetDevicesEmpty) {
    auto res = client->Get("/v0/devices");

    ASSERT_TRUE(res) << "Request failed";
    EXPECT_EQ(200, res->status);
    EXPECT_EQ("application/json", res->get_header_value("Content-Type"));

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_TRUE(json["devices"].is_array());
    EXPECT_EQ(0, json["devices"].size());
}

TEST_F(HttpHandlersTest, GetDevicesWithDevice) {
    RegisterMockDevice();

    auto res = client->Get("/v0/devices");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    ASSERT_EQ(1, json["devices"].size());

    auto& device = json["devices"][0];
    EXPECT_EQ("test_provider", device["provider_id"]);
    EXPECT_EQ("test_device", device["device_id"]);
    EXPECT_TRUE(device.contains("display_name"));
    EXPECT_TRUE(device.contains("type"));
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesSuccess) {
    RegisterMockDevice();

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_EQ("test_provider", json["provider_id"]);
    EXPECT_EQ("test_device", json["device_id"]);

    ASSERT_TRUE(json.contains("capabilities"));
    auto& caps = json["capabilities"];

    ASSERT_TRUE(caps.contains("signals"));
    ASSERT_EQ(1, caps["signals"].size());
    EXPECT_EQ("1", caps["signals"][0]["signal_id"]);

    ASSERT_TRUE(caps.contains("functions"));
    ASSERT_EQ(1, caps["functions"].size());
    EXPECT_EQ("reset", caps["functions"][0]["name"]);
    EXPECT_EQ(100, caps["functions"][0]["function_id"]);
    // A function with no declared FunctionPolicy fails closed to actuating.
    EXPECT_EQ("UNSPECIFIED", caps["functions"][0]["category"]);
    EXPECT_TRUE(caps["functions"][0]["actuating"].get<bool>());
}

// #566: the policy fields the runtime enforces (allowed_modes,
// min_interval_ms) and the one it does not (requires_lease) are visible.
TEST_F(HttpHandlersTest, GetDeviceCapabilitiesSurfacesFunctionPolicy) {
    RegisterMockDeviceWithCategories();

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    const auto json = nlohmann::json::parse(res->body);
    const auto& functions = json["capabilities"]["functions"];
    ASSERT_EQ(4, functions.size());

    EXPECT_EQ("set_heater", functions[0]["name"]);
    EXPECT_EQ(nlohmann::json::array({"MANUAL", "AUTO"}), functions[0]["allowed_modes"]);
    EXPECT_EQ(250, functions[0]["min_interval_ms"]);
    EXPECT_FALSE(functions[0]["requires_lease"].get<bool>());

    // Undeclared: every mode, no interval, no lease.
    EXPECT_EQ("read_temp", functions[1]["name"]);
    EXPECT_EQ(nlohmann::json::array(), functions[1]["allowed_modes"]);
    EXPECT_EQ(0, functions[1]["min_interval_ms"]);
    EXPECT_FALSE(functions[1]["requires_lease"].get<bool>());

    EXPECT_EQ("calibrate", functions[2]["name"]);
    EXPECT_TRUE(functions[2]["requires_lease"].get<bool>());
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesSurfacesActuationCategory) {
    RegisterMockDeviceWithCategories();

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    const auto json = nlohmann::json::parse(res->body);
    const auto& functions = json["capabilities"]["functions"];
    ASSERT_EQ(4, functions.size());  // sorted by function_id: 10, 11, 12, 13

    EXPECT_EQ("set_heater", functions[0]["name"]);
    EXPECT_EQ("ACTUATE", functions[0]["category"]);
    EXPECT_TRUE(functions[0]["actuating"].get<bool>());

    // Only an explicit READ is non-actuating.
    EXPECT_EQ("read_temp", functions[1]["name"]);
    EXPECT_EQ("READ", functions[1]["category"]);
    EXPECT_FALSE(functions[1]["actuating"].get<bool>());

    // CONFIG fails closed to actuating (persistent effect).
    EXPECT_EQ("calibrate", functions[2]["name"]);
    EXPECT_EQ("CONFIG", functions[2]["category"]);
    EXPECT_TRUE(functions[2]["actuating"].get<bool>());

    // An unrecognized category maps to UNSPECIFIED and fails closed to
    // actuating, keeping the response schema-valid and safe.
    EXPECT_EQ("future_op", functions[3]["name"]);
    EXPECT_EQ("UNSPECIFIED", functions[3]["category"]);
    EXPECT_TRUE(functions[3]["actuating"].get<bool>());
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesNotFound) {
    auto res = client->Get("/v0/devices/nonexistent_provider/nonexistent_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
    EXPECT_TRUE(json["status"]["message"].get<std::string>().find("not found") != std::string::npos);
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesPreservesUint64ArgRange) {
    RegisterMockDeviceWithUint64ArgRange();

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    const auto json = nlohmann::json::parse(res->body);
    ASSERT_TRUE(json.contains("capabilities"));
    ASSERT_TRUE(json["capabilities"].contains("functions"));
    ASSERT_EQ(1, json["capabilities"]["functions"].size());

    const auto& args = json["capabilities"]["functions"][0]["args"];
    ASSERT_TRUE(args.contains("counter"));
    const auto& counter = args["counter"];

    ASSERT_TRUE(counter.contains("min"));
    ASSERT_TRUE(counter.contains("max"));
    EXPECT_TRUE(counter["min"].is_number_unsigned());
    EXPECT_TRUE(counter["max"].is_number_unsigned());
    EXPECT_EQ((std::numeric_limits<uint64_t>::max() / 2) + 1, counter["min"].get<uint64_t>());
    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), counter["max"].get<uint64_t>());
}

TEST(SignalSpecEncoding, EmitsUnitAndDescriptionWhenDeclared) {
    registry::SignalSpec spec;
    spec.signal_id = "temp";
    spec.label = "Temperature";
    spec.type = anolis::values::ValueType::Double;
    spec.unit = "C";
    spec.description = "Process temperature";

    const auto json = encode_signal_spec(spec);

    ASSERT_TRUE(json.contains("unit"));
    EXPECT_EQ("C", json["unit"]);
    ASSERT_TRUE(json.contains("description"));
    EXPECT_EQ("Process temperature", json["description"]);
}

// #524: a device is as bad as its worst signal, by the qualities the API
// reports. One the provider left unset is UNAVAILABLE for both.
TEST(DeviceStateEncoding, TheDevicesQualityIsItsWorstSignals) {
    using Q = values::Quality;
    const auto device_quality = [](const std::vector<Q>& qualities) {
        state::DeviceState state;
        state.provider_available = true;
        for (const auto quality : qualities) {
            state.signals["s" + std::to_string(state.signals.size())].quality = quality;
        }
        const auto json = http::encode_device_state(state, "p", "d");
        if (qualities.size() == 1) {
            EXPECT_EQ(json["quality"], json["values"][0]["quality"]);
        }
        return json["quality"].get<std::string>();
    };
    EXPECT_EQ(device_quality({}), "OK");
    for (const auto quality : {Q::Unspecified, Q::Ok, Q::Stale, Q::Fault, Q::Unknown}) {
        device_quality({quality});  // agrees with its one signal
    }
    EXPECT_EQ(device_quality({Q::Ok, Q::Ok}), "OK");
    EXPECT_EQ(device_quality({Q::Ok, Q::Stale}), "STALE");
    EXPECT_EQ(device_quality({Q::Unspecified, Q::Ok}), "UNAVAILABLE");
    EXPECT_EQ(device_quality({Q::Ok, Q::Unknown}), "UNAVAILABLE");
    EXPECT_EQ(device_quality({Q::Ok, Q::Stale, Q::Fault}), "FAULT");
    EXPECT_EQ(device_quality({Q::Unspecified, Q::Fault, Q::Stale}), "UNAVAILABLE");
    EXPECT_EQ(device_quality({Q::Fault, Q::Unknown, Q::Stale}), "UNAVAILABLE");
}

TEST(DeviceStateEncoding, AFilterLeavesOutTheOtherSignalsAndTheirQuality) {
    state::DeviceState state;
    state.provider_available = true;
    state.signals["good"].quality = values::Quality::Ok;
    state.signals["bad"].quality = values::Quality::Fault;
    const auto json = http::encode_device_state(state, "p", "d", {"good", "missing"});
    ASSERT_EQ(json["values"].size(), 1u);
    EXPECT_EQ(json["values"][0]["signal_id"], "good");
    EXPECT_EQ(json["quality"], "OK");
    EXPECT_EQ(http::encode_device_state(state, "p", "d")["quality"], "FAULT");
}

TEST(SignalSpecEncoding, OmitsEmptyUnitAndDescription) {
    registry::SignalSpec spec;
    spec.signal_id = "count";
    spec.label = "Count";
    spec.type = anolis::values::ValueType::Int64;

    const auto json = encode_signal_spec(spec);

    EXPECT_FALSE(json.contains("unit"));
    EXPECT_FALSE(json.contains("description"));
    EXPECT_EQ("count", json["signal_id"]);
    EXPECT_EQ("int64", json["value_type"]);
    EXPECT_EQ("Count", json["label"]);
}

// #498: what the provider declared about a signal's age and rate.
TEST(SignalSpecEncoding, EmitsTheFreshnessBoundAndPollHintOnlyWhenDeclared) {
    registry::SignalSpec spec;
    spec.signal_id = "temp";
    EXPECT_FALSE(encode_signal_spec(spec).contains("stale_after_ms"));
    EXPECT_FALSE(encode_signal_spec(spec).contains("poll_hint_hz"));

    spec.stale_after_ms = 1500;
    spec.poll_hint_hz = 0.5;
    EXPECT_EQ(encode_signal_spec(spec)["stale_after_ms"], 1500u);
    EXPECT_EQ(encode_signal_spec(spec)["poll_hint_hz"], 0.5);

    // Not a rate, and JSON has no way to write the last two.
    for (const double hint : {-1.0, std::numeric_limits<double>::infinity(), std::nan("")}) {
        spec.poll_hint_hz = hint;
        EXPECT_FALSE(encode_signal_spec(spec).contains("poll_hint_hz")) << hint;
    }
}

namespace {

// A function declaring its arguments in an order that is not alphabetical,
// the shape of anolis-provider-bread's set_pid_x10 (#731).
registry::FunctionSpec make_pid_spec() {
    registry::FunctionSpec spec;
    spec.function_id = 7;
    spec.function_name = "set_pid_x10";
    for (const char* name : {"kp1", "ki1", "kd1", "kp2", "ki2", "kd2"}) {
        registry::ArgSpec arg;
        arg.name = name;
        arg.type = anolis::values::ValueType::Int64;
        arg.required = true;
        spec.args.push_back(arg);
    }
    return spec;
}

}  // namespace

// Each arg carries its 0-based index in the provider's declared order, so a
// consumer can restore the order the object form cannot hold (#731).
TEST(FunctionSpecEncoding, ArgsCarryDeclaredPosition) {
    const auto json = encode_function_spec(make_pid_spec());
    const auto& args = json["args"];

    const std::vector<std::string> declared = {"kp1", "ki1", "kd1", "kp2", "ki2", "kd2"};
    ASSERT_EQ(declared.size(), args.size());
    for (size_t i = 0; i < declared.size(); ++i) {
        SCOPED_TRACE(declared[i]);
        ASSERT_TRUE(args.contains(declared[i]));
        ASSERT_TRUE(args[declared[i]].contains("position"));
        EXPECT_TRUE(args[declared[i]]["position"].is_number_unsigned());
        EXPECT_EQ(i, args[declared[i]]["position"].get<size_t>());
    }
}

// Why `position` is needed at all: the args object iterates, and serialises,
// in key order rather than declared order.
TEST(FunctionSpecEncoding, ArgsObjectDoesNotKeepDeclaredOrder) {
    const auto json = encode_function_spec(make_pid_spec());

    std::vector<std::string> iterated;
    for (const auto& [name, arg] : json["args"].items()) {
        (void)arg;
        iterated.push_back(name);
    }
    EXPECT_EQ((std::vector<std::string>{"kd1", "kd2", "ki1", "ki2", "kp1", "kp2"}), iterated);

    const auto wire = json["args"].dump();
    EXPECT_LT(wire.find("\"kd1\""), wire.find("\"kp1\""));
}

// The protocol does not forbid two args with one name. The object keeps the
// last one, and its position is that arg's own index. (How a call is validated
// against such a function: CallRouterTest.DuplicateArgumentNames...)
TEST(FunctionSpecEncoding, DuplicateArgNameKeepsTheLastDeclaredArgAndItsPosition) {
    registry::FunctionSpec spec;
    spec.function_name = "f";
    for (auto type :
         {anolis::values::ValueType::Double, anolis::values::ValueType::Bool, anolis::values::ValueType::Int64}) {
        registry::ArgSpec arg;
        arg.name = type == anolis::values::ValueType::Bool ? "other" : "x";
        arg.type = type;
        spec.args.push_back(arg);
    }

    const auto json = encode_function_spec(spec);
    const auto& args = json["args"];
    ASSERT_EQ(2u, args.size());
    EXPECT_EQ("int64", args["x"]["type"]);
    ASSERT_TRUE(args["x"].contains("position"));
    ASSERT_TRUE(args["other"].contains("position"));
    EXPECT_EQ(2u, args["x"]["position"].get<size_t>());
    EXPECT_EQ(1u, args["other"]["position"].get<size_t>());
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesCarriesSignalUnitAndDescription) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("test_device");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device("test_device", _))
        .WillOnce(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("test_device");
            auto* signal = response.mutable_capabilities()->add_signals();
            signal->set_signal_id("temp");
            signal->set_name("Temperature");
            signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            signal->set_unit("C");
            signal->set_description("Process temperature");
            return true;
        }));
    registry->discover_provider("test_provider", *mock_provider);

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    const auto json = nlohmann::json::parse(res->body);
    const auto& signals = json["capabilities"]["signals"];
    ASSERT_EQ(1, signals.size());
    EXPECT_EQ("C", signals[0]["unit"]);
    EXPECT_EQ("Process temperature", signals[0]["description"]);
}

//=============================================================================
// State Handler Tests
//=============================================================================

TEST_F(HttpHandlersTest, GetStateEmpty) {
    auto res = client->Get("/v0/state");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_TRUE(json.contains("generated_at_epoch_ms"));
    EXPECT_TRUE(json["devices"].is_array());
    EXPECT_EQ(0, json["devices"].size());
}

TEST_F(HttpHandlersTest, GetStateWithData) {
    RegisterMockDevice();
    ASSERT_TRUE(state_cache->initialize());
    // Note: Without poll configuration, state will be empty but request succeeds

    auto res = client->Get("/v0/state");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_TRUE(json.contains("generated_at_epoch_ms"));
    EXPECT_TRUE(json["devices"].is_array());
    // State cache without poll data returns empty devices array
}

TEST_F(HttpHandlersTest, GetDeviceStateSuccess) {
    RegisterMockDevice();
    ASSERT_TRUE(state_cache->initialize());
    // Note: Without poll configuration, device returns UNAVAILABLE quality

    auto res = client->Get("/v0/state/test_provider/test_device");

    ASSERT_TRUE(res);
    // Device exists but state is unavailable without polling
    EXPECT_EQ(503, res->status);  // Service unavailable (no state data yet)

    auto json = nlohmann::json::parse(res->body);
    // UNAVAILABLE status when no polling has occurred
    EXPECT_EQ("UNAVAILABLE", json["status"]["code"]);
}

TEST_F(HttpHandlersTest, GetDeviceStateWithSignalFilter) {
    RegisterMockDevice();
    ASSERT_TRUE(state_cache->initialize());

    // Query with signal_id filter - tests parameter parsing even without poll data
    auto res = client->Get("/v0/state/test_provider/test_device?signal_id=1");

    ASSERT_TRUE(res);
    // Service unavailable when no state data exists
    EXPECT_EQ(503, res->status);

    auto json = nlohmann::json::parse(res->body);
    // Either UNAVAILABLE or OK with empty/unavailable state is acceptable
    EXPECT_TRUE(json.contains("status"));
}

TEST_F(HttpHandlersTest, GetDeviceStateNotFound) {
    auto res = client->Get("/v0/state/nonexistent_provider/nonexistent_device");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
}

//=============================================================================
// Control Handler Tests (POST /v0/call)
//=============================================================================

TEST_F(HttpHandlersTest, PostCallSuccess) {
    RegisterMockDevice();

    // Expect call to be invoked
    EXPECT_CALL(*mock_provider, call("test_device", _, "reset", _, _)).WillOnce(Return(true));

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 100},
                                   {"args", nlohmann::json::object()}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_EQ("test_provider", json["provider_id"]);
    EXPECT_EQ("test_device", json["device_id"]);
    EXPECT_EQ(100, json["function_id"]);
    EXPECT_TRUE(json["post_call_poll_triggered"].get<bool>());
    EXPECT_EQ(nlohmann::json::object(), json["results"]) << "a call that returns nothing says so";
}

// What a provider's call returned, encoded as a signal's value is (#722).
TEST_F(HttpHandlersTest, PostCallReturnsTheProvidersResults) {
    RegisterMockDevice();
    EXPECT_CALL(*mock_provider, call("test_device", _, "reset", _, _))
        .WillOnce(Invoke([](const std::string&, uint32_t, const std::string&, const ValueMap&, CallResponse& response) {
            auto& results = *response.mutable_results();
            results["offset"].set_double_value(-1.25);
            results["low"].set_int64_value(std::numeric_limits<int64_t>::min());
            results["high"].set_uint64_value(std::numeric_limits<uint64_t>::max());
            results["done"].set_bool_value(false);
            results["serial"].set_string_value("H-\"42\"");
            results["raw"].set_bytes_value(std::string("\x00\xff", 2));
            results["not_a_number"].set_double_value(std::numeric_limits<double>::quiet_NaN());
            results["infinite"].set_double_value(std::numeric_limits<double>::infinity());
            results["unset"].set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            results[""].set_bool_value(true);
            // Covers the encoder only: a real provider's reply with text that is
            // not UTF-8 fails to parse, and the call with it.
            results["bad\xff"].set_string_value("\xfe");
            return true;
        }));

    const nlohmann::json request_body = {
        {"provider_id", "test_provider"}, {"device_id", "test_device"}, {"function_id", 100}};
    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    ASSERT_EQ(200, res->status) << res->body;
    const auto expected = nlohmann::json::parse(R"({
        "offset": {"type": "double", "double": -1.25},
        "low": {"type": "int64", "int64": -9223372036854775808},
        "high": {"type": "uint64", "uint64": 18446744073709551615},
        "done": {"type": "bool", "bool": false},
        "serial": {"type": "string", "string": "H-\"42\""},
        "raw": {"type": "bytes", "base64": "AP8="},
        "not_a_number": {"type": "double", "double": null},
        "infinite": {"type": "double", "double": null},
        "unset": null,
        "": {"type": "bool", "bool": true},
        "bad\ufffd": {"type": "string", "string": "\ufffd"}
    })");
    EXPECT_EQ(expected, nlohmann::json::parse(res->body)["results"]);
}

TEST_F(HttpHandlersTest, PostCallInvalidJSON) {
    auto res = client->Post("/v0/call", "{invalid json", "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
    EXPECT_TRUE(json["status"]["message"].get<std::string>().find("Invalid JSON") != std::string::npos);
}

TEST_F(HttpHandlersTest, PostCallMissingFields) {
    nlohmann::json request_body = {
        {"provider_id", "test_provider"}  // Missing device_id, function_id, args
    };

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
}

TEST_F(HttpHandlersTest, PostCallProviderNotFound) {
    nlohmann::json request_body = {{"provider_id", "nonexistent"},
                                   {"device_id", "test_device"},
                                   {"function_id", 100},
                                   {"args", nlohmann::json::object()}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
    EXPECT_TRUE(json["status"]["message"].get<std::string>().find("Provider not found") != std::string::npos);
}

TEST_F(HttpHandlersTest, PostCallProviderUnavailable) {
    RegisterMockDevice();

    // Override is_available to return false
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(false));

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 100},
                                   {"args", nlohmann::json::object()}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(503, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("UNAVAILABLE", json["status"]["code"]);
}

TEST_F(HttpHandlersTest, PostCallDeviceNotFound) {
    RegisterMockDevice("test_device");

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "wrong_device"},
                                   {"function_id", 100},
                                   {"args", nlohmann::json::object()}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
    EXPECT_TRUE(json["status"]["message"].get<std::string>().find("Device not found") != std::string::npos);
}

TEST_F(HttpHandlersTest, PostCallFunctionNotFound) {
    RegisterMockDevice();

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 999},  // Not registered (only 100 exists)
                                   {"args", nlohmann::json::object()}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
    EXPECT_TRUE(json["status"]["message"].get<std::string>().find("Function ID not found") != std::string::npos);
}

// A number that is not whole or not in the type's range is refused; get<Int>()
// changes it to another number (#1178). Each literal is parsed as a request is.
template <typename Int>
std::optional<Int> DecodedInteger(const std::string& literal) {
    Int value = 42;
    std::string error;
    if (decode_integer(nlohmann::json::parse(literal), "field", value, error)) {
        EXPECT_EQ("", error) << literal;
        return value;
    }
    EXPECT_EQ(42, value) << literal << " changed the value and was refused";
    EXPECT_EQ(0U, error.find("'field' must be a whole number from ")) << error;
    return std::nullopt;
}

TEST(DecodeInteger, TakesWhatTheTypeHoldsAndNothingElse) {
    for (const std::string literal : {"true", "false", "null", "\"7\"", "[7]", "{}", "7.9", "-0.5", "1e-3", "1e300",
                                      "-1e300", "18446744073709551616", "-9223372036854775809"}) {
        EXPECT_EQ(std::nullopt, DecodedInteger<uint32_t>(literal)) << literal;
        EXPECT_EQ(std::nullopt, DecodedInteger<uint64_t>(literal)) << literal;
        EXPECT_EQ(std::nullopt, DecodedInteger<int64_t>(literal)) << literal;
    }
    for (const std::string literal : {"7", "7.0", "0.7e1"}) {
        EXPECT_EQ(7U, DecodedInteger<uint32_t>(literal)) << literal;
        EXPECT_EQ(7U, DecodedInteger<uint64_t>(literal)) << literal;
        EXPECT_EQ(7, DecodedInteger<int64_t>(literal)) << literal;
    }

    EXPECT_EQ(0U, DecodedInteger<uint32_t>("-0.0"));
    EXPECT_EQ(4294967295U, DecodedInteger<uint32_t>("4294967295"));
    EXPECT_EQ(4294967295U, DecodedInteger<uint32_t>("4294967295.0"));
    for (const std::string literal : {"-1", "-1.0", "4294967296", "4294967296.0", "4294967303", "-4294967289"}) {
        EXPECT_EQ(std::nullopt, DecodedInteger<uint32_t>(literal)) << literal;
    }

    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), DecodedInteger<uint64_t>("18446744073709551615"));
    EXPECT_EQ(18446744073709549568U, DecodedInteger<uint64_t>("18446744073709549568.0"));
    EXPECT_EQ(std::nullopt, DecodedInteger<uint64_t>("18446744073709551615.0")) << "reads as 2^64";
    EXPECT_EQ(std::nullopt, DecodedInteger<uint64_t>("-1"));

    EXPECT_EQ(std::numeric_limits<int64_t>::min(), DecodedInteger<int64_t>("-9223372036854775808"));
    EXPECT_EQ(std::numeric_limits<int64_t>::max(), DecodedInteger<int64_t>("9223372036854775807"));
    EXPECT_EQ(-9223372036854774784, DecodedInteger<int64_t>("-9223372036854774784.0"));
    EXPECT_EQ(9223372036854774784, DecodedInteger<int64_t>("9223372036854774784.0"));
    EXPECT_EQ(std::nullopt, DecodedInteger<int64_t>("9223372036854775808"));
    EXPECT_EQ(std::nullopt, DecodedInteger<int64_t>("9223372036854775807.0")) << "reads as 2^63";
    EXPECT_EQ(std::nullopt, DecodedInteger<int64_t>("-9223372036854775808.0")) << "may be a rounded -2^63 - 1";
}

// What an error reply says of a call that never left the handler, that the
// session failed before it sent it, and that it failed without saying (#1170).
TEST_F(HttpHandlersTest, AFailedPostCallSaysWhetherItMayHaveRun) {
    RegisterMockDevice();
    const std::string call = R"({"provider_id": "test_provider", "device_id": "test_device", "function_id": 100})";
    const auto may_have_run = [&](const std::string& body) {
        auto res = client->Post("/v0/call", body, "application/json");
        return res ? nlohmann::json::parse(res->body).value("may_have_run", nlohmann::json()) : nlohmann::json();
    };

    EXPECT_EQ(nlohmann::json(false), may_have_run("{invalid json"));
    EXPECT_EQ(nlohmann::json(false), may_have_run("{}"));

    mock_provider->fails_before_dispatch =
        provider::ExchangeError{anolis::values::Status::Unavailable, "Provider session not healthy", false};
    EXPECT_EQ(nlohmann::json(false), may_have_run(call));
    mock_provider->fails_before_dispatch.reset();

    EXPECT_CALL(*mock_provider, call("test_device", _, "reset", _, _)).WillOnce(Return(false));
    mock_provider->own_failure = provider::ExchangeError{anolis::values::Status::Unavailable, "no reason given"};
    EXPECT_EQ(nlohmann::json(true), may_have_run(call));
}

// The provider ran the call, and the poll that follows it threw (#1170).
TEST_F(HttpHandlersTest, AnExceptionAfterTheCallWasSentSaysItMayHaveRun) {
    RegisterMockDevice("test_device", true);
    ASSERT_TRUE(state_cache->initialize());
    EXPECT_CALL(*mock_provider, call("test_device", _, "reset", _, _)).WillOnce(Return(true));
    EXPECT_CALL(*mock_provider, read_signals(_, _, _, _)).WillOnce(Throw(std::runtime_error("the poll threw")));

    auto res =
        client->Post("/v0/call", R"({"provider_id": "test_provider", "device_id": "test_device", "function_id": 100})",
                     "application/json");

    ASSERT_TRUE(res);
    ASSERT_EQ(500, res->status) << res->body;
    const auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("Exception: the poll threw", json["status"]["message"]);
    EXPECT_EQ(nlohmann::json(true), json.value("may_have_run", nlohmann::json()));
}

TEST_F(HttpHandlersTest, ProvidersHealthMergesReportedIntoRegisteredDevice) {
    // A registered device's entry carries the provider-reported DeviceHealth
    // (metrics + last_seen) alongside the runtime's freshness view (#185).
    RegisterMockDevice();

    EXPECT_CALL(*mock_provider, get_health(_))
        .WillRepeatedly(Invoke([](anolis::deviceprovider::v1::GetHealthResponse& response) {
            response.mutable_provider()->set_state(anolis::deviceprovider::v1::ProviderHealth::STATE_OK);
            auto* dh = response.add_devices();
            dh->set_device_id("test_device");
            dh->set_state(anolis::deviceprovider::v1::DeviceHealth::STATE_OK);
            (*dh->mutable_metrics())["io_ok"] = "5";
            (*dh->mutable_metrics())["io_retried_attempts"] = "2";
            dh->mutable_last_seen()->set_seconds(1710000000);
            dh->mutable_last_seen()->set_nanos(123000000);
            return true;
        }));

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& devices = json["providers"][0]["devices"];
    ASSERT_EQ(1u, devices.size());

    const auto& dev = devices[0];
    EXPECT_TRUE(dev["registered"].get<bool>());
    ASSERT_FALSE(dev["reported"].is_null());
    EXPECT_EQ("STATE_OK", dev["reported"]["state"]);
    EXPECT_EQ("5", dev["reported"]["metrics"]["io_ok"]);
    EXPECT_EQ("2", dev["reported"]["metrics"]["io_retried_attempts"]);
    EXPECT_EQ(1710000000123, dev["reported"]["last_seen_epoch_ms"].get<int64_t>());
}

TEST_F(HttpHandlersTest, GetProvidersHealthNullSupervisorShape) {
    // With nullptr supervisor, endpoint must still return a well-formed response.
    // supervision block is always present as an object (never null), containing
    // zeroed/disabled values.
    auto res = client->Get("/v0/providers/health");

    ASSERT_TRUE(res) << "Request failed";
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    ASSERT_TRUE(json["providers"].is_array());
    ASSERT_EQ(1u, json["providers"].size());

    const auto& provider = json["providers"][0];
    EXPECT_EQ("test_provider", provider["provider_id"]);
    EXPECT_EQ("RUNNING", provider["lifecycle_state"]);

    // supervision is always an object, never null — even when supervisor is nullptr
    ASSERT_TRUE(provider.contains("supervision"));
    ASSERT_TRUE(provider["supervision"].is_object());

    // Zeroed supervision when no supervisor
    EXPECT_FALSE(provider["supervision"]["enabled"].get<bool>());
    EXPECT_EQ(0, provider["supervision"]["attempt_count"].get<int>());
    EXPECT_TRUE(provider["supervision"]["next_restart_in_ms"].is_null());

    // last_seen_ago_ms present (null before first heartbeat — not the old epoch-zero placeholder)
    ASSERT_TRUE(provider.contains("last_seen_ago_ms"));
    EXPECT_TRUE(provider["last_seen_ago_ms"].is_null() || provider["last_seen_ago_ms"].is_number_integer());

    // devices array always present
    ASSERT_TRUE(provider.contains("devices"));
    EXPECT_TRUE(provider["devices"].is_array());
}

TEST_F(HttpHandlersTest, GetTelemetryStatusDisabledShape) {
    // The test harness builds the server without a telemetry sink (nullptr), so the
    // endpoint must report the disabled shape: enabled/running/connected false,
    // zeroed counters, and no backend block (nothing to report).
    auto res = client->Get("/v0/telemetry/status");

    ASSERT_TRUE(res) << "Request failed";
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);

    EXPECT_FALSE(json["enabled"].get<bool>());
    EXPECT_FALSE(json["running"].get<bool>());
    EXPECT_FALSE(json["connected"].get<bool>());
    EXPECT_EQ(0, json["total_written"].get<int>());
    EXPECT_EQ(0, json["total_failed"].get<int>());
    EXPECT_EQ(0, json["pending_batch"].get<int>());
    EXPECT_EQ(0, json["queue_depth"].get<int>());
    EXPECT_EQ(0, json["dropped_events"].get<int>());

    // No backend block when telemetry is disabled.
    EXPECT_FALSE(json.contains("backend"));
}

TEST_F(HttpHandlersTest, GetRuntimeStatus) {
    RegisterMockDevice();

    auto res = client->Get("/v0/runtime/status");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    EXPECT_EQ("MANUAL", json["mode"]);  // Default mode when mode_manager is null
    EXPECT_EQ(json["build"]["version"], json["version"]);
    EXPECT_FALSE(json["build"]["git_sha"].get<std::string>().empty());
    EXPECT_FALSE(json["build"]["build_id"].get<std::string>().empty());
    EXPECT_TRUE(json["build"]["dirty"].is_boolean());
    EXPECT_TRUE(json.contains("uptime_seconds"));
    EXPECT_EQ(100, json["polling_interval_ms"]);
    EXPECT_TRUE(json["providers"].is_array());
    EXPECT_EQ(1, json["providers"].size());

    const auto& provider = json["providers"][0];
    EXPECT_EQ("test_provider", provider["provider_id"]);
    ASSERT_TRUE(provider.contains("state"));
    ASSERT_TRUE(provider["state"].is_string());

    // Compatibility contract: runtime status remains coarse availability only.
    const std::string state = provider["state"].get<std::string>();
    EXPECT_TRUE(state == "AVAILABLE" || state == "UNAVAILABLE");
    EXPECT_EQ("AVAILABLE", state);
    EXPECT_EQ(1, provider["device_count"]);
    EXPECT_FALSE(provider.contains("supervision"));

    EXPECT_EQ(1, json["device_count"]);
}

// #870: stop() right after start() returns. start() waits for the listen
// loop, so a stop() that follows it is not lost; before, it did nothing and
// stop() then waited on the listen thread forever (a hang, so a timeout).
TEST_F(HttpHandlersTest, StopRightAfterStartReturns) {
    for (int i = 0; i < 20; ++i) {
        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;
        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        HttpServer quick(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(quick.start(error)) << error;
        quick.stop();
    }
}

TEST_F(HttpHandlersTest, GetRuntimeStatusCarriesTheStopChainWithItsExpectations) {
    // #483/#484: a stop chain whose status signal is not registered reads
    // unknown; no device has been judged, so there are no mismatches.
    runtime::StopChainConfig chain;
    chain.status = runtime::StopChainStatusConfig{"gpio0/estop/chain_open", true};
    chain.devices = {"bread0/rlht0", "bread0/dcmt1"};
    chain.expectations = {{"bread0/dcmt1", runtime::StopChainExpect::ReportsEstop}};
    control::StopChainMonitor monitor(chain, *state_cache, std::chrono::milliseconds(1000));
    monitor.update();

    client.reset();
    server->stop();
    runtime::HttpConfig http_config;
    http_config.enabled = true;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
    dependencies.stop_chain = &monitor;
    server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
    std::string error;
    ASSERT_TRUE(server->start(error)) << error;
    client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
    client->set_connection_timeout(1, 0);

    auto res = client->Get("/v0/runtime/status");
    ASSERT_TRUE(res);
    ASSERT_EQ(200, res->status);
    const auto json = nlohmann::json::parse(res->body);
    ASSERT_TRUE(json.contains("stop_chain")) << res->body;
    const auto& stop_chain = json["stop_chain"];
    EXPECT_EQ(stop_chain["state"], "unknown");
    EXPECT_EQ(stop_chain["signal"], "gpio0/estop/chain_open");
    EXPECT_EQ(stop_chain["devices"], nlohmann::json::array({"bread0/rlht0", "bread0/dcmt1"}));
    EXPECT_EQ(stop_chain["expectations"], nlohmann::json({{"bread0/dcmt1", "reports_estop"}}));
    EXPECT_EQ(stop_chain["expected_losses"], nlohmann::json::array());
    EXPECT_EQ(stop_chain["mismatches"], nlohmann::json::array());
    EXPECT_TRUE(stop_chain["since_epoch_ms"].is_number_integer()) << stop_chain.dump();

    // The server holds a pointer to the monitor: stop it before the monitor goes.
    client.reset();
    server->stop();
}

// #1077: with no journal because the data store is not there, /v0/runs says so.
TEST_F(HttpHandlersTest, RunsSayWhyTheRegistryIsUnavailable) {
    client.reset();
    server->stop();
    runtime::HttpConfig http_config;
    http_config.enabled = true;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
    dependencies.run_journal_unavailable = "the data store is not there: /mnt/data does not exist";
    server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
    std::string error;
    ASSERT_TRUE(server->start(error)) << error;
    client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
    client->set_connection_timeout(1, 0);

    auto res = client->Post("/v0/runs", "{}", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 503);
    const auto message = nlohmann::json::parse(res->body)["status"]["message"].get<std::string>();
    EXPECT_EQ(message, "Run registry unavailable: the data store is not there: /mnt/data does not exist");
}

// Review of #903: POST /v0/runs answers 409 only while another run is open,
// and 500 when the run cannot be written. Only the journal's half had a
// test, so a handler that sent 409 for both passed.
TEST_F(HttpHandlersTest, OpenRunAnswers409ForAnOpenRunAnd500ForAWriteFailure) {
#ifdef _WIN32
    GTEST_SKIP() << "the write failure is a read-only file, a POSIX permission";
#else
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root writes through a read-only file";
    }
    const auto dir = std::filesystem::temp_directory_path() /
                     ("anolis-903-runs-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    runs::RunJournal journal(dir, "rt1", 2000);
    std::string error;
    ASSERT_TRUE(journal.initialize(error)) << error;

    client.reset();
    server->stop();
    runtime::HttpConfig http_config;
    http_config.enabled = true;
    http_config.bind = "127.0.0.1";
    http_config.port = 0;
    HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
    dependencies.run_journal = &journal;
    server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
    ASSERT_TRUE(server->start(error)) << error;
    client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
    client->set_connection_timeout(1, 0);

    const auto open = [&] { return client->Post("/v0/runs", "{}", "application/json"); };
    const auto code_of = [](const httplib::Result& res) {
        return nlohmann::json::parse(res->body)["status"]["code"].get<std::string>();
    };

    auto first = open();
    ASSERT_TRUE(first);
    ASSERT_EQ(200, first->status) << first->body;
    auto second = open();
    ASSERT_TRUE(second);
    EXPECT_EQ(409, second->status) << second->body;
    EXPECT_EQ("FAILED_PRECONDITION", code_of(second));

    const auto run_id = nlohmann::json::parse(first->body)["run"]["run_id"].get<std::string>();
    ASSERT_TRUE(journal.close(run_id, runs::CloseReason::OperatorStop).ok);
    std::filesystem::path index;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
        if (entry.path().filename() == "index.jsonl") index = entry.path();
    }
    ASSERT_FALSE(index.empty()) << "no index.jsonl under " << dir;
    std::filesystem::permissions(index, std::filesystem::perms::owner_read | std::filesystem::perms::group_read |
                                            std::filesystem::perms::others_read);

    auto failed = open();
    std::filesystem::permissions(index, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    ASSERT_TRUE(failed);
    EXPECT_EQ(500, failed->status) << failed->body;
    EXPECT_EQ("INTERNAL", code_of(failed));

    // The server holds a pointer to the journal: stop it before the journal goes.
    client.reset();
    server->stop();
    std::filesystem::remove_all(dir);
#endif
}

TEST_F(HttpHandlersTest, GetRuntimeStatusUsesUnavailableWhenProviderUnavailable) {
    RegisterMockDevice();

    // Override fixture default to validate the unavailable branch.
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(false));

    auto res = client->Get("/v0/runtime/status");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    const auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    ASSERT_TRUE(json["providers"].is_array());
    ASSERT_EQ(1, json["providers"].size());

    const auto& provider = json["providers"][0];
    EXPECT_EQ("test_provider", provider["provider_id"]);
    EXPECT_EQ("UNAVAILABLE", provider["state"]);
    EXPECT_FALSE(provider.contains("supervision"));
}

TEST_F(HttpHandlersTest, GetRuntimeStatusUptimeReflectsServerStartNotFirstRequest) {
    // F5 regression: uptime_seconds used a static local start_time that was
    // initialised on the first call to the handler, not at server start.
    // This test verifies the epoch is anchored to server start.
    //
    // Strategy: wait long enough (total > 1s from server start) before making
    // the first request, so that the *second* call should report >= 1s.
    //
    // Before fix: static local initialised on first call → second call sees
    // ~500ms elapsed → uptime_seconds = 0. FAILS.
    // After fix: epoch set at server start (~100ms before test body executes
    // due to SetUp sleep) → second call at ~1200ms → uptime_seconds >= 1. PASSES.

    RegisterMockDevice();

    // Wait 500ms before the very first status request.
    // SetUp already slept 100ms, so server has been alive ~600ms at this point.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto res = client->Get("/v0/runtime/status");
    ASSERT_TRUE(res);
    ASSERT_EQ(200, res->status);

    // Wait another 600ms so total server lifetime is >= 1200ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    auto res2 = client->Get("/v0/runtime/status");
    ASSERT_TRUE(res2);
    ASSERT_EQ(200, res2->status);

    const auto json2 = nlohmann::json::parse(res2->body);
    ASSERT_TRUE(json2.contains("uptime_seconds"));

    // Server has been alive > 1s; uptime must reflect that.
    EXPECT_GE(json2["uptime_seconds"].get<int64_t>(), int64_t{1});
}

//=============================================================================
// CORS Tests
//=============================================================================

TEST_F(HttpHandlersTest, CORSHeadersPresent) {
    // Send Origin header to trigger CORS middleware
    httplib::Headers headers = {{"Origin", "http://localhost:3000"}};
    auto res = client->Get("/v0/devices", headers);

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    // Verify CORS headers are present (server configured with CORS enabled and Origin header sent)
    EXPECT_TRUE(res->has_header("Access-Control-Allow-Origin"));
    EXPECT_EQ("*", res->get_header_value("Access-Control-Allow-Origin"));  // Wildcard configured in test
    EXPECT_TRUE(res->has_header("Content-Type"));
}

//=============================================================================
// Error Response Format Tests
//=============================================================================

TEST_F(HttpHandlersTest, ErrorResponseFormat) {
    // Trigger a 404 error
    auto res = client->Get("/v0/devices/nonexistent/nonexistent/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status);

    auto json = nlohmann::json::parse(res->body);

    // Verify error response structure
    ASSERT_TRUE(json.contains("status"));
    ASSERT_TRUE(json["status"].contains("code"));
    ASSERT_TRUE(json["status"].contains("message"));

    EXPECT_EQ("NOT_FOUND", json["status"]["code"]);
    EXPECT_FALSE(json["status"]["message"].get<std::string>().empty());
}

// The 404 message quotes the request path, which a client chooses and which
// `%FF` decodes to a byte that is not valid UTF-8. Rendering it must not throw:
// the error handler runs outside cpp-httplib's routing try/catch, so a throw
// there aborts the runtime.
TEST_F(HttpHandlersTest, NonUtf8UnroutedPathIsNotFoundAndTheServerKeepsServing) {
    auto res = client->Get("/%FF");

    ASSERT_TRUE(res) << "no response: the server died";
    EXPECT_EQ(404, res->status);
    ASSERT_TRUE(nlohmann::json::accept(res->body)) << res->body;
    EXPECT_EQ("NOT_FOUND", nlohmann::json::parse(res->body)["status"]["code"]);

    auto again = client->Get("/v0/devices");
    ASSERT_TRUE(again) << "server stopped answering";
    EXPECT_EQ(200, again->status);
}

//=============================================================================
// Providers Health Handler Tests — with real ProviderSupervisor
//
// This fixture constructs HttpServer with a live ProviderSupervisor so that the
// supervision block in /v0/providers/health reflects actual registered policy data,
// not the zeroed fallback produced when supervisor_ is nullptr.
//=============================================================================

class HttpHandlersProvidersHealthTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "test_provider";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));
        // Default: no provider-reported health; individual tests override.
        EXPECT_CALL(*mock_provider, get_health(_)).WillRepeatedly(Return(false));

        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        provider_registry->add_provider("test_provider", mock_provider);

        // Real supervisor so the health endpoint returns actual policy data
        supervisor = std::make_unique<provider::ProviderSupervisor>();
        provider::RestartPolicyConfig policy;
        policy.enabled = true;
        policy.max_attempts = 3;
        policy.backoff_ms = {100, 500, 2000};
        policy.timeout_ms = 5000;
        supervisor->register_provider("test_provider", policy);

        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;  // OS-assigned port
        http_config.cors_allowed_origins = {"*"};

        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.supervisor = supervisor.get();
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));

        std::string error;
        ASSERT_TRUE(server->start(error)) << "Failed to start HTTP server: " << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);
    }

    void TearDown() override {
        client.reset();
        server->stop();
        server.reset();
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<provider::ProviderSupervisor> supervisor;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpHandlersProvidersHealthTest, ResponseSucceeds) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res) << "Request failed";
    EXPECT_EQ(200, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
    ASSERT_TRUE(json["providers"].is_array());
    ASSERT_EQ(1u, json["providers"].size());
    EXPECT_EQ("test_provider", json["providers"][0]["provider_id"]);
}

TEST_F(HttpHandlersProvidersHealthTest, SupervisionIsAlwaysAnObject) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    ASSERT_TRUE(provider.contains("supervision"));
    ASSERT_TRUE(provider["supervision"].is_object());
    EXPECT_EQ("AVAILABLE", provider["state"]);
    EXPECT_EQ("RUNNING", provider["lifecycle_state"]);
}

TEST_F(HttpHandlersProvidersHealthTest, ReportedHealthAbsentWhenRpcUnavailable) {
    // Default fixture mock returns false from get_health: the passthrough
    // fields must exist with their empty shapes (#185).
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    EXPECT_TRUE(provider["reported"].is_null());
    EXPECT_FALSE(provider["degraded"].get<bool>());
    EXPECT_EQ(0, provider["failed_device_count"].get<int>());
}

TEST_F(HttpHandlersProvidersHealthTest, DeviceCarriesDescriptorIdentity) {
    // The runtime used to read two tags for ownership validation and drop the
    // rest of the descriptor, so a provider publishing its device's revision
    // had it discarded at the registry boundary. Both keys are contract-
    // required, so a device entry must always carry them.
    EXPECT_CALL(*mock_provider, list_devices(_)).WillRepeatedly(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("dcmt0");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device(_, _))
        .WillRepeatedly(Invoke([](const std::string& id, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(id);
            device->set_type_version("1");
            device->mutable_tags()->insert({"module_version", "1.0.0"});
            device->mutable_tags()->insert({"crumbs_version", "1205"});
            return true;
        }));
    registry->discover_provider("test_provider", *mock_provider);

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& device = json["providers"][0]["devices"][0];

    EXPECT_EQ("1", device["type_version"]);
    ASSERT_TRUE(device["descriptor_tags"].is_object());
    EXPECT_EQ("1.0.0", device["descriptor_tags"]["module_version"]);
    EXPECT_EQ("1205", device["descriptor_tags"]["crumbs_version"]);
}

TEST_F(HttpHandlersProvidersHealthTest, DescriptorIdentityIsBounded) {
    // Provider-supplied data crossing into a JSON response re-serialized on
    // every request. The only limit upstream is the 1 MiB provider frame.
    EXPECT_CALL(*mock_provider, list_devices(_)).WillRepeatedly(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("hostile0");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device(_, _))
        .WillRepeatedly(Invoke([](const std::string& id, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(id);
            device->set_type_version(std::string(4096, 'v'));
            for (int i = 0; i < 500; ++i) {
                device->mutable_tags()->insert({"tag" + std::to_string(i), std::string(4096, 'x')});
            }
            return true;
        }));
    registry->discover_provider("test_provider", *mock_provider);

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& device = json["providers"][0]["devices"][0];

    EXPECT_LE(device["type_version"].get<std::string>().size(), 128u);
    EXPECT_LE(device["descriptor_tags"].size(), 32u);
    for (const auto& [key, value] : device["descriptor_tags"].items()) {
        EXPECT_LE(key.size(), 128u);
        EXPECT_LE(value.get<std::string>().size(), 128u);
    }
}

TEST_F(HttpHandlersProvidersHealthTest, MultibyteIdentityDoesNotBreakTheResponse) {
    // The 128-byte bound must not cut a UTF-8 sequence in half. Invalid UTF-8
    // makes nlohmann::json::dump() throw, which the server turns into a 500 for
    // the WHOLE response — every provider, every device. A bound added to
    // protect this endpoint from a misbehaving provider would then let a
    // well-behaved one with a long non-ASCII label take it down. 60 x U+3042 is
    // 180 bytes of perfectly valid UTF-8 that straddles byte 128.
    // Written as explicit UTF-8 bytes, not \u3042: MSVC cannot represent a
    // universal-character-name in a narrow literal under code page 1252 and
    // warns C4566, which the strict Windows preset treats as an error.
    const std::string multibyte = [] {
        std::string out;
        for (int i = 0; i < 60; ++i) out += "\xE3\x81\x82";  // U+3042, 3 bytes
        return out;
    }();
    EXPECT_CALL(*mock_provider, list_devices(_)).WillRepeatedly(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("utf8dev");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device(_, _))
        .WillRepeatedly(Invoke([&multibyte](const std::string& id, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(id);
            device->set_type_version(multibyte);
            device->mutable_tags()->insert({"label", multibyte});
            return true;
        }));
    registry->discover_provider("test_provider", *mock_provider);

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status) << res->body;
    auto json = nlohmann::json::parse(res->body);
    const auto& device = json["providers"][0]["devices"][0];
    // Truncated on a character boundary: a whole number of 3-byte codepoints.
    const auto tv = device["type_version"].get<std::string>();
    EXPECT_LE(tv.size(), 128u);
    EXPECT_EQ(tv.size() % 3, 0u) << "cut mid-codepoint";
    EXPECT_EQ(device["descriptor_tags"]["label"].get<std::string>().size() % 3, 0u);
}

TEST_F(HttpHandlersProvidersHealthTest, InvalidUtf8FromAProviderStillReturns200) {
    // Belt and braces for everything else a provider can put in this response:
    // a lone continuation byte is not something truncate_utf8 can fix, and it
    // must still not blank the operator's whole health view.
    EXPECT_CALL(*mock_provider, list_devices(_)).WillRepeatedly(Invoke([](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id("baddev");
        devices.push_back(dev);
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device(_, _))
        .WillRepeatedly(Invoke([](const std::string& id, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(id);
            // Lone continuation byte + an invalid lead byte: not valid UTF-8 in
            // any encoding, and not something a boundary-safe truncation can fix.
            const char invalid[] = {static_cast<char>(0x81), static_cast<char>(0xFF)};
            device->set_type_version(std::string(invalid, sizeof(invalid)));
            return true;
        }));
    registry->discover_provider("test_provider", *mock_provider);

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status) << res->body;
}

TEST_F(HttpHandlersProvidersHealthTest, ReportedHealthSurfacesUnregisteredFailedDevice) {
    // The provider reports a device the registry does not carry (an expected
    // device that failed its startup probe): it must appear in the devices
    // array with registered=false, and the provider must read degraded (#185).
    EXPECT_CALL(*mock_provider, get_health(_))
        .WillRepeatedly(Invoke([](anolis::deviceprovider::v1::GetHealthResponse& response) {
            response.mutable_provider()->set_state(anolis::deviceprovider::v1::ProviderHealth::STATE_OK);
            response.mutable_provider()->set_message("ok");
            (*response.mutable_provider()->mutable_metrics())["impl"] = "test";

            auto* dh = response.add_devices();
            dh->set_device_id("ghost0");
            dh->set_state(anolis::deviceprovider::v1::DeviceHealth::STATE_UNREACHABLE);
            dh->set_message("probe failed (version_read_failed): unexpected opcode in version reply: 0x80");
            (*dh->mutable_metrics())["missing"] = "true";
            return true;
        }));

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    EXPECT_TRUE(provider["degraded"].get<bool>());
    EXPECT_EQ(1, provider["failed_device_count"].get<int>());
    ASSERT_FALSE(provider["reported"].is_null());
    EXPECT_EQ("STATE_OK", provider["reported"]["state"]);
    EXPECT_EQ("test", provider["reported"]["metrics"]["impl"]);

    const nlohmann::json* ghost = nullptr;
    for (const auto& dev : provider["devices"]) {
        if (dev["device_id"] == "ghost0") ghost = &dev;
    }
    ASSERT_NE(ghost, nullptr) << "provider-reported unregistered device missing from devices array";
    EXPECT_FALSE((*ghost)["registered"].get<bool>());
    EXPECT_EQ("UNKNOWN", (*ghost)["health"]);
    EXPECT_EQ("STATE_UNREACHABLE", (*ghost)["reported"]["state"]);
    EXPECT_TRUE((*ghost)["reported"]["last_seen_epoch_ms"].is_null());
    EXPECT_NE(std::string::npos, (*ghost)["reported"]["message"].get<std::string>().find("version_read_failed"));
}

TEST_F(HttpHandlersProvidersHealthTest, SupervisionContainsAllRequiredKeys) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];
    const auto& sup = json["providers"][0]["supervision"];

    EXPECT_TRUE(provider.contains("lifecycle_state"));
    EXPECT_TRUE(provider["lifecycle_state"].is_string());

    EXPECT_TRUE(sup.contains("enabled"));
    EXPECT_TRUE(sup.contains("attempt_count"));
    EXPECT_TRUE(sup.contains("max_attempts"));
    EXPECT_TRUE(sup.contains("crash_detected"));
    EXPECT_TRUE(sup.contains("circuit_open"));
    EXPECT_TRUE(sup.contains("next_restart_in_ms"));

    EXPECT_TRUE(sup["enabled"].is_boolean());
    EXPECT_TRUE(sup["attempt_count"].is_number_integer());
    EXPECT_TRUE(sup["max_attempts"].is_number_integer());
    EXPECT_TRUE(sup["crash_detected"].is_boolean());
    EXPECT_TRUE(sup["circuit_open"].is_boolean());
    EXPECT_TRUE(sup["next_restart_in_ms"].is_null() || sup["next_restart_in_ms"].is_number_integer());
}

TEST_F(HttpHandlersProvidersHealthTest, SupervisionReflectsRegisteredPolicy) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& sup = json["providers"][0]["supervision"];

    EXPECT_TRUE(sup["enabled"].get<bool>());
    EXPECT_EQ(3, sup["max_attempts"].get<int>());
    EXPECT_EQ(0, sup["attempt_count"].get<int>());
    EXPECT_FALSE(sup["crash_detected"].get<bool>());
    EXPECT_FALSE(sup["circuit_open"].get<bool>());
    // Healthy, no crash history: next_restart_in_ms is null
    EXPECT_TRUE(sup["next_restart_in_ms"].is_null());
    EXPECT_EQ("RUNNING", json["providers"][0]["lifecycle_state"]);
}

TEST_F(HttpHandlersProvidersHealthTest, LifecycleStateRestartingWhenInBackoff) {
    ASSERT_TRUE(supervisor->mark_crash_detected("test_provider"));
    ASSERT_TRUE(supervisor->record_crash("test_provider"));
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(false));

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];
    const auto& sup = provider["supervision"];

    EXPECT_EQ("UNAVAILABLE", provider["state"]);
    EXPECT_EQ("RESTARTING", provider["lifecycle_state"]);
    EXPECT_GE(sup["attempt_count"].get<int>(), 1);
    EXPECT_FALSE(sup["circuit_open"].get<bool>());
}

TEST_F(HttpHandlersProvidersHealthTest, LifecycleStateCircuitOpenWhenAttemptsExceeded) {
    ASSERT_TRUE(supervisor->mark_crash_detected("test_provider"));
    ASSERT_TRUE(supervisor->record_crash("test_provider"));
    ASSERT_TRUE(supervisor->record_crash("test_provider"));
    ASSERT_TRUE(supervisor->record_crash("test_provider"));
    EXPECT_FALSE(supervisor->record_crash("test_provider"));
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(false));

    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];
    const auto& sup = provider["supervision"];

    EXPECT_EQ("UNAVAILABLE", provider["state"]);
    EXPECT_EQ("CIRCUIT_OPEN", provider["lifecycle_state"]);
    EXPECT_TRUE(sup["circuit_open"].get<bool>());
    EXPECT_TRUE(sup["next_restart_in_ms"].is_null());
}

TEST_F(HttpHandlersProvidersHealthTest, LastSeenAgoMsIsPresentAndCorrectType) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    ASSERT_TRUE(provider.contains("last_seen_ago_ms"));
    // null before first heartbeat; integer once heartbeats have been recorded
    EXPECT_TRUE(provider["last_seen_ago_ms"].is_null() || provider["last_seen_ago_ms"].is_number_integer());
}

TEST_F(HttpHandlersProvidersHealthTest, UptimeSecondsAndDeviceCountPresent) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    ASSERT_TRUE(provider.contains("uptime_seconds"));
    EXPECT_TRUE(provider["uptime_seconds"].is_number_integer());
    ASSERT_TRUE(provider.contains("device_count"));
    EXPECT_TRUE(provider["device_count"].is_number_integer());
}

TEST_F(HttpHandlersProvidersHealthTest, DevicesArrayAlwaysPresent) {
    auto res = client->Get("/v0/providers/health");
    ASSERT_TRUE(res);
    auto json = nlohmann::json::parse(res->body);
    const auto& provider = json["providers"][0];

    ASSERT_TRUE(provider.contains("devices"));
    EXPECT_TRUE(provider["devices"].is_array());
}

//=============================================================================
// Capability JSON encoding bug tests (F1)
//=============================================================================
// encode_function_spec() uses a single has_bounds flag that emits both min and max
// keys together, or neither. A function with only min set gets a phantom max=0
// emitted. A function with only max set gets a phantom min=0 emitted.
//
// The test below directly exposes this by registering a function with only
// set_min_uint64(5) and asserting that "max" is absent from the JSON output.
// CURRENTLY FAILS because has_bounds = (5 != 0 || 0 != 0) = true causes both
// min=5 and max=0 to be emitted.

class HttpHandlersBoundsEncodingBugTest : public HttpHandlersTest {
protected:
    void RegisterDeviceWithMinOnlyUint64(const std::string& device_id = "test_device") {
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id(device_id);
            devices.push_back(dev);
            return true;
        }));

        EXPECT_CALL(*mock_provider, describe_device(device_id, _))
            .WillOnce(Invoke([device_id](const std::string&, DescribeDeviceResponse& response) {
                auto* device = response.mutable_device();
                device->set_device_id(device_id);

                auto* caps = response.mutable_capabilities();
                auto* fn = caps->add_functions();
                fn->set_name("set_counter");
                fn->set_function_id(200);

                auto* arg = fn->add_args();
                arg->set_name("counter");
                arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_UINT64);
                arg->set_required(true);
                arg->set_min_uint64(5);
                // intentionally no set_max_uint64() — only a lower bound

                return true;
            }));

        registry->discover_provider("test_provider", *mock_provider);
    }
};

// CURRENTLY FAILS: has_bounds single-flag emits phantom max=0 alongside min=5.
// After fix: only "min" key is present; "max" is absent.
TEST_F(HttpHandlersBoundsEncodingBugTest, MinOnlyUint64_JsonHasMinButNotMax) {
    RegisterDeviceWithMinOnlyUint64();

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);

    const auto json = nlohmann::json::parse(res->body);
    ASSERT_TRUE(json.contains("capabilities"));
    ASSERT_TRUE(json["capabilities"].contains("functions"));
    ASSERT_EQ(1, json["capabilities"]["functions"].size());

    const auto& counter = json["capabilities"]["functions"][0]["args"]["counter"];

    ASSERT_TRUE(counter.contains("min"));
    EXPECT_FALSE(counter.contains("max"));  // no max was set — must not appear in JSON
    EXPECT_EQ(5ULL, counter["min"].get<uint64_t>());
}

//=============================================================================
// F2: Base64 validation tests (POST /v0/call with bytes argument)
//=============================================================================

// Registers a device with a single bytes-type function argument.
// Used by all F2 tests below.
void RegisterMockDeviceWithBytesArg(anolis::tests::MockProviderHandle& mock_provider,
                                    anolis::registry::DeviceRegistry& registry,
                                    const std::string& device_id = "test_device") {
    using Device = anolis::deviceprovider::v1::Device;
    using DescribeDeviceResponse = anolis::deviceprovider::v1::DescribeDeviceResponse;

    EXPECT_CALL(mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id(device_id);
        devices.push_back(dev);
        return true;
    }));

    EXPECT_CALL(mock_provider, describe_device(device_id, _))
        .WillOnce(Invoke([device_id](const std::string&, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(device_id);

            auto* caps = response.mutable_capabilities();
            auto* fn = caps->add_functions();
            fn->set_name("send_raw");
            fn->set_function_id(300);

            auto* arg = fn->add_args();
            arg->set_name("payload");
            arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_BYTES);
            arg->set_required(true);

            return true;
        }));

    registry.discover_provider("test_provider", mock_provider);
}

// Valid Base64 with standard padding must succeed (regression guard).
TEST_F(HttpHandlersTest, PostCallBytesArg_ValidBase64WithPadding_Succeeds) {
    RegisterMockDeviceWithBytesArg(*mock_provider, *registry);

    EXPECT_CALL(*mock_provider, call("test_device", _, "send_raw", _, _)).WillOnce(Return(true));

    // "hello" in Base64 = "aGVsbG8="
    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 300},
                                   {"args", {{"payload", {{"type", "bytes"}, {"base64", "aGVsbG8="}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
}

// Valid Base64 without padding must succeed (regression guard).
TEST_F(HttpHandlersTest, PostCallBytesArg_ValidBase64NoPadding_Succeeds) {
    RegisterMockDeviceWithBytesArg(*mock_provider, *registry);

    EXPECT_CALL(*mock_provider, call("test_device", _, "send_raw", _, _)).WillOnce(Return(true));

    // "hel" in Base64 = "aGVs" (no padding needed for 3-byte input)
    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 300},
                                   {"args", {{"payload", {{"type", "bytes"}, {"base64", "aGVs"}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
}

// Illegal characters mid-string must be rejected with 400. Currently FAILS (returns 200).
TEST_F(HttpHandlersTest, PostCallBytesArg_MalformedBase64MidString_Returns400) {
    RegisterMockDeviceWithBytesArg(*mock_provider, *registry);

    // "aGVs##bG8=" — the ## are not valid Base64 characters
    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 300},
                                   {"args", {{"payload", {{"type", "bytes"}, {"base64", "aGVs##bG8="}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
}

// Fully invalid Base64 must be rejected with 400. Currently FAILS (returns 200).
TEST_F(HttpHandlersTest, PostCallBytesArg_FullyInvalidBase64_Returns400) {
    RegisterMockDeviceWithBytesArg(*mock_provider, *registry);

    // "!!!" — no valid Base64 characters at all
    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 300},
                                   {"args", {{"payload", {{"type", "bytes"}, {"base64", "!!!"}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
}

// Space character mid-string must be rejected with 400. Currently FAILS (returns 200).
TEST_F(HttpHandlersTest, PostCallBytesArg_SpaceMidString_Returns400) {
    RegisterMockDeviceWithBytesArg(*mock_provider, *registry);

    // "aGVs bG8=" — space is not a valid Base64 character
    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 300},
                                   {"args", {{"payload", {{"type", "bytes"}, {"base64", "aGVs bG8="}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
}

//=============================================================================
// GET /v0/runtime/status - device-loss latch surface (#285)
//=============================================================================

/**
 * A latched device is an actuator that is refusing the behaviour tree's
 * commands until an operator re-enters AUTO. That state has to be readable from
 * the status endpoint: the journal is not a surface an operator watches, and an
 * impeller that silently stopped gets discovered by the culture instead.
 */
class HttpRuntimeStatusLatchTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        latch = std::make_unique<state::DeviceLossBook>();
        latch->initialize({"bread0/dcmt0"});

        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;  // OS-assigned port
        http_config.cors_allowed_origins = {"*"};

        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.device_loss_latch = latch.get();
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));

        std::string error;
        ASSERT_TRUE(server->start(error)) << "Failed to start HTTP server: " << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);
    }

    void TearDown() override {
        client.reset();
        server->stop();
        server.reset();
    }

    nlohmann::json get_status() {
        auto res = client->Get("/v0/runtime/status");
        EXPECT_TRUE(res);
        EXPECT_EQ(200, res->status);
        return nlohmann::json::parse(res->body);
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<state::DeviceLossBook> latch;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpRuntimeStatusLatchTest, ReportsEmptyArrayWhenNothingIsLatched) {
    const auto json = get_status();
    ASSERT_TRUE(json.contains("device_loss_latched"));
    // Always an array, never absent or null: a client reading this to decide
    // whether an operator must re-arm should not have to special-case "quiet".
    ASSERT_TRUE(json["device_loss_latched"].is_array());
    EXPECT_TRUE(json["device_loss_latched"].empty());
}

TEST_F(HttpRuntimeStatusLatchTest, ReportsLatchedDeviceHandles) {
    latch->read_failed("bread0/dcmt0", anolis::values::Status::Unavailable, false);

    const auto json = get_status();
    ASSERT_TRUE(json["device_loss_latched"].is_array());
    ASSERT_EQ(1u, json["device_loss_latched"].size());
    EXPECT_EQ("bread0/dcmt0", json["device_loss_latched"][0]);
}

TEST_F(HttpRuntimeStatusLatchTest, ClearsAfterRelease) {
    latch->read_failed("bread0/dcmt0", anolis::values::Status::Unavailable, false);
    ASSERT_EQ(1u, get_status()["device_loss_latched"].size());

    latch->read_succeeded("bread0/dcmt0");
    while (const auto handle = latch->take_due()) {  // its re-assert runs (D9)
        latch->finished(*handle);
    }
    latch->rearm();

    EXPECT_TRUE(get_status()["device_loss_latched"].empty());
}

//=============================================================================
// String arg allowed_values (#467)
//=============================================================================

// set_mode(mode: string in {open_loop, closed_speed}, label: string unconstrained)
void RegisterMockDeviceWithAllowedValues(anolis::tests::MockProviderHandle& mock_provider,
                                         anolis::registry::DeviceRegistry& registry,
                                         const std::string& device_id = "test_device") {
    using Device = anolis::deviceprovider::v1::Device;
    using DescribeDeviceResponse = anolis::deviceprovider::v1::DescribeDeviceResponse;

    EXPECT_CALL(mock_provider, list_devices(_)).WillOnce(Invoke([device_id](std::vector<Device>& devices) {
        Device dev;
        dev.set_device_id(device_id);
        devices.push_back(dev);
        return true;
    }));

    EXPECT_CALL(mock_provider, describe_device(device_id, _))
        .WillOnce(Invoke([device_id](const std::string&, DescribeDeviceResponse& response) {
            auto* device = response.mutable_device();
            device->set_device_id(device_id);

            auto* caps = response.mutable_capabilities();
            auto* fn = caps->add_functions();
            fn->set_name("set_mode");
            fn->set_function_id(400);

            auto* mode = fn->add_args();
            mode->set_name("mode");
            mode->set_type(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
            mode->set_required(true);
            mode->add_allowed_values("open_loop");
            mode->add_allowed_values("closed_speed");

            auto* label = fn->add_args();
            label->set_name("label");
            label->set_type(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
            label->set_required(false);

            return true;
        }));

    registry.discover_provider("test_provider", mock_provider);
}

TEST_F(HttpHandlersTest, GetDeviceCapabilitiesCarriesAllowedValues) {
    RegisterMockDeviceWithAllowedValues(*mock_provider, *registry);

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    const auto json = nlohmann::json::parse(res->body);
    const auto& args = json["capabilities"]["functions"][0]["args"];
    ASSERT_TRUE(args["mode"].contains("allowed_values"));
    EXPECT_EQ(nlohmann::json::array({"open_loop", "closed_speed"}), args["mode"]["allowed_values"]);
    EXPECT_FALSE(args["label"].contains("allowed_values"));
}

// On the wire, through the real handler: the body lists `label` before `mode`
// (key order), and `position` gives back the declared order mode, label (#731).
TEST_F(HttpHandlersTest, GetDeviceCapabilitiesArgsCarryDeclaredPosition) {
    RegisterMockDeviceWithAllowedValues(*mock_provider, *registry);

    auto res = client->Get("/v0/devices/test_provider/test_device/capabilities");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    const auto args_at = res->body.find("\"args\"");
    ASSERT_NE(std::string::npos, args_at);
    EXPECT_LT(res->body.find("\"label\"", args_at), res->body.find("\"mode\"", args_at));
    const auto json = nlohmann::json::parse(res->body);
    const auto& args = json["capabilities"]["functions"][0]["args"];
    ASSERT_TRUE(args["mode"].contains("position"));
    ASSERT_TRUE(args["label"].contains("position"));
    EXPECT_EQ(0, args["mode"]["position"]);
    EXPECT_EQ(1, args["label"]["position"]);
}

TEST_F(HttpHandlersTest, PostCallRefusesValueOutsideAllowedValues) {
    RegisterMockDeviceWithAllowedValues(*mock_provider, *registry);
    EXPECT_CALL(*mock_provider, call(_, _, _, _, _)).Times(0);

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 400},
                                   {"args", {{"mode", {{"type", "string"}, {"string", "closed_position"}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(400, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("INVALID_ARGUMENT", json["status"]["code"]);
    EXPECT_EQ("Argument 'mode': Value 'closed_position' not in allowed values: open_loop, closed_speed",
              json["status"]["message"]);
}

TEST_F(HttpHandlersTest, PostCallAcceptsAllowedValueAndUnconstrainedString) {
    RegisterMockDeviceWithAllowedValues(*mock_provider, *registry);
    EXPECT_CALL(*mock_provider, call("test_device", _, "set_mode", _, _)).WillOnce(Return(true));

    nlohmann::json request_body = {{"provider_id", "test_provider"},
                                   {"device_id", "test_device"},
                                   {"function_id", 400},
                                   {"args",
                                    {{"mode", {{"type", "string"}, {"string", "closed_speed"}}},
                                     {"label", {{"type", "string"}, {"string", "anything"}}}}}};

    auto res = client->Post("/v0/call", request_body.dump(), "application/json");

    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("OK", json["status"]["code"]);
}

// --- POST /v0/estop/clear under a stop chain (#483) ---------------------------

class HttpEstopClearTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        safe_state =
            std::make_unique<control::SafeStateController>(*registry, *call_router, *provider_registry, safety);
        safe_state->set_clear_guard([this]() -> std::optional<std::string> { return refusal; });

        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;
        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.safe_state = safe_state.get();
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(server->start(error)) << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);
    }

    void TearDown() override {
        client.reset();
        server->stop();
        server.reset();
    }

    runtime::SafetyConfig safety;
    std::optional<std::string> refusal;
    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<control::SafeStateController> safe_state;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpEstopClearTest, RefusedClearIsFailedPreconditionAndKeepsTheLatch) {
    safe_state->hold("emergency stop in_force: gpio0/estop/chain_open reads true");
    refusal = "the emergency stop is in force (gpio0/estop/chain_open reads true); release it first";

    auto res = client->Post("/v0/estop/clear", "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(409, res->status);
    const auto json = nlohmann::json::parse(res->body);
    EXPECT_EQ("FAILED_PRECONDITION", json["status"]["code"]);
    EXPECT_EQ(*refusal, json["status"]["message"].get<std::string>());
    EXPECT_TRUE(safe_state->is_engaged());

    refusal.reset();
    res = client->Post("/v0/estop/clear", "", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    EXPECT_FALSE(nlohmann::json::parse(res->body)["latched"].get<bool>());
    EXPECT_FALSE(safe_state->is_engaged());
}

// --- #540: a web page in a browser on the host must not drive the runtime ---
//
// A browser sends a text/plain or bodyless POST as a CORS "simple" request,
// with no preflight, and the runtime executed it before deciding on CORS
// headers. These requests carry what a browser would send.
class HttpBrowserGuardTest : public Test {
protected:
    void start(runtime::HttpConfig http_config) {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        safe_state =
            std::make_unique<control::SafeStateController>(*registry, *call_router, *provider_registry, safety);
        safe_state->hold("emergency stop in_force: test");

        http_config.enabled = true;
        http_config.port = 0;
        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.safe_state = safe_state.get();
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(server->start(error)) << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);
    }

    void TearDown() override {
        client.reset();
        if (server) {
            server->stop();
        }
        server.reset();
    }

    std::string host(const std::string& name) const { return name + ":" + std::to_string(server->get_port()); }

    runtime::SafetyConfig safety;
    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<control::SafeStateController> safe_state;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpBrowserGuardTest, ACrossOriginTextPlainClearIsRefusedAndTheLatchHolds) {
    start(runtime::HttpConfig{});
    const httplib::Headers headers = {{"Origin", "https://evil.example"}};
    auto res = client->Post("/v0/estop/clear", headers, "{}", "text/plain;charset=UTF-8");
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
    EXPECT_TRUE(safe_state->is_engaged());
}

TEST_F(HttpBrowserGuardTest, ACrossOriginBodylessClearIsRefused) {
    // fetch(url, {method: "POST"}) sends no body and no Content-Type, and is
    // a simple request too; the Origin it carries is what refuses it.
    start(runtime::HttpConfig{});
    const httplib::Headers headers = {{"Origin", "https://evil.example"}};
    auto res = client->Post("/v0/estop/clear", headers, "", "");
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
    EXPECT_TRUE(safe_state->is_engaged());
}

TEST_F(HttpBrowserGuardTest, ACrossOriginCallIsRefusedBeforeItIsRouted) {
    start(runtime::HttpConfig{});
    const httplib::Headers headers = {{"Origin", "https://evil.example"}};
    auto res = client->Post(
        "/v0/call", headers,
        R"({"provider_id":"sim0","device_id":"tempctl0","function_id":2,"args":{"value":{"type":"double","double":399.0}}})",
        "text/plain;charset=UTF-8");
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
}

TEST_F(HttpBrowserGuardTest, AnOriginOutsideAConfiguredListIsRefused) {
    runtime::HttpConfig config;
    config.cors_allowed_origins = {"http://localhost:3000"};
    start(config);
    const httplib::Headers headers = {{"Origin", "https://evil.example"}};
    auto res = client->Post("/v0/estop/clear", headers, "{}", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
    EXPECT_TRUE(safe_state->is_engaged());
}

TEST_F(HttpBrowserGuardTest, ABodyThatIsNotJsonIsRefused) {
    start(runtime::HttpConfig{});
    auto res = client->Post("/v0/estop/clear", "{}", "text/plain;charset=UTF-8");
    ASSERT_TRUE(res);
    EXPECT_EQ(415, res->status) << res->body;
    EXPECT_TRUE(safe_state->is_engaged());
}

TEST_F(HttpBrowserGuardTest, AForeignHostIsRefusedWithAuthOff) {
    // DNS rebinding: the page's own origin resolves to 127.0.0.1, so the
    // request arrives with the attacker's name in Host.
    start(runtime::HttpConfig{});
    const httplib::Headers headers = {{"Host", host("attacker.rebind.example")}};
    auto res = client->Get("/v0/runtime/status", headers);
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
}

TEST_F(HttpBrowserGuardTest, AToolOrProxyWithoutAnOriginStillClearsTheLatch) {
    // curl, scripts and the workbench's proxy send no Origin; the workbench
    // posts /v0/estop/clear with no body and no Content-Type.
    start(runtime::HttpConfig{});
    for (const std::string& name : {std::string("localhost"), std::string("127.0.0.1")}) {
        SCOPED_TRACE(name);
        safe_state->hold("emergency stop in_force: test");
        const httplib::Headers headers = {{"Host", host(name)}};
        auto res = client->Post("/v0/estop/clear", headers, "", "");
        ASSERT_TRUE(res);
        EXPECT_EQ(200, res->status) << res->body;
        EXPECT_FALSE(safe_state->is_engaged());
    }
}

TEST_F(HttpBrowserGuardTest, AConfiguredOriginWithAJsonBodyStillWorks) {
    runtime::HttpConfig config;
    config.cors_allowed_origins = {"http://localhost:3000"};
    start(config);
    const httplib::Headers headers = {{"Origin", "http://localhost:3000"}};
    auto res = client->Post("/v0/estop/clear", headers, "{}", "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status) << res->body;
    EXPECT_EQ("http://localhost:3000", res->get_header_value("Access-Control-Allow-Origin"));
    EXPECT_FALSE(safe_state->is_engaged());
}

// --- #460: a browser on an allowed origin calling an authenticated runtime ---
//
// A browser sends a preflight OPTIONS with no Authorization header before a
// cross-origin request that carries one, and sends the request only if the
// preflight's reply allows the origin, the method and the Authorization
// header. These requests carry what a browser would send.
class HttpCorsTest : public Test {
protected:
    static constexpr const char* kAllowedOrigin = "http://ui.example.test";
    static constexpr const char* kOtherOrigin = "https://evil.example";
    static constexpr const char* kToken = "fake-test-token-not-a-secret";

    static runtime::HttpConfig auth_on() {
        runtime::HttpConfig config;
        config.auth_enabled = true;
        config.auth_token = kToken;
        config.cors_allowed_origins = {kAllowedOrigin};
        return config;
    }

    static runtime::HttpConfig auth_off() {
        runtime::HttpConfig config;
        config.cors_allowed_origins = {kAllowedOrigin};
        return config;
    }

    void start(runtime::HttpConfig http_config) {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);

        http_config.enabled = true;
        http_config.port = 0;
        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(server->start(error)) << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);
    }

    void TearDown() override {
        client.reset();
        if (server) {
            server->stop();
        }
        server.reset();
    }

    // What a browser sends before POST /v0/call with a bearer token.
    static httplib::Headers preflight(const std::string& origin, const std::string& method = "POST") {
        return {{"Origin", origin},
                {"Access-Control-Request-Method", method},
                {"Access-Control-Request-Headers", "authorization, content-type"}};
    }

    httplib::Result options(const std::string& path, const httplib::Headers& headers) {
        return client->Options(path, headers);
    }

    // True if the comma-separated header value lists @p name (any case).
    static bool lists(const std::string& value, const std::string& name) {
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
            return s;
        };
        std::size_t start = 0;
        while (start <= value.size()) {
            const std::size_t comma = std::min(value.find(',', start), value.size());
            std::string item = value.substr(start, comma - start);
            item.erase(0, item.find_first_not_of(" \t"));
            item.erase(item.find_last_not_of(" \t") + 1);
            if (lower(item) == lower(name)) {
                return true;
            }
            start = comma + 1;
        }
        return false;
    }

    // Every CORS response header a page could act on.
    static constexpr std::array<const char*, 4> kCorsHeaders = {
        "Access-Control-Allow-Origin", "Access-Control-Allow-Methods", "Access-Control-Allow-Headers",
        "Access-Control-Allow-Credentials"};

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpCorsTest, WithAuthOnAPreflightFromAnAllowedOriginIsAnsweredWithoutAToken) {
    start(auth_on());
    for (const auto& [path, method] : {std::pair<std::string, std::string>{"/v0/call", "POST"},
                                       std::pair<std::string, std::string>{"/v0/runtime/status", "GET"}}) {
        SCOPED_TRACE(path);
        auto res = options(path, preflight(kAllowedOrigin, method));
        ASSERT_TRUE(res);
        EXPECT_EQ(204, res->status) << res->body;
        // httplib's client reads no body on a 204; Content-Length is what was sent.
        EXPECT_EQ("0", res->get_header_value("Content-Length")) << res->body;
        EXPECT_FALSE(res->has_header("WWW-Authenticate"));
        EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
        EXPECT_TRUE(lists(res->get_header_value("Access-Control-Allow-Methods"), method));
        EXPECT_TRUE(lists(res->get_header_value("Access-Control-Allow-Headers"), "Authorization"));
        EXPECT_TRUE(lists(res->get_header_value("Access-Control-Allow-Headers"), "Content-Type"));
        for (const char* name : kCorsHeaders) {
            EXPECT_LE(res->get_header_value_count(name), 1U) << name;
        }
    }
}

TEST_F(HttpCorsTest, WithAuthOnAPreflightFromAnotherOriginIsRefusedWithNoAllowHeaders) {
    start(auth_on());
    auto res = options("/v0/call", preflight(kOtherOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status);
    EXPECT_EQ(R"({"error":"unauthorized"})", res->body);
    for (const char* name : kCorsHeaders) {
        EXPECT_FALSE(res->has_header(name)) << name << ": " << res->get_header_value(name);
    }
}

TEST_F(HttpCorsTest, WithAuthOffAPreflightFromAnotherOriginGetsNoAllowHeaders) {
    start(auth_off());
    auto res = options("/v0/call", preflight(kOtherOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(204, res->status);
    EXPECT_EQ("0", res->get_header_value("Content-Length")) << res->body;
    for (const char* name : kCorsHeaders) {
        EXPECT_FALSE(res->has_header(name)) << name << ": " << res->get_header_value(name);
    }
}

TEST_F(HttpCorsTest, WithAuthOffAPreflightNamingAForeignHostIsRefused) {
    // The DNS-rebinding Host check runs before the preflight is answered.
    start(auth_off());
    httplib::Headers headers = preflight(kAllowedOrigin);
    headers.emplace("Host", "attacker.rebind.example:" + std::to_string(server->get_port()));
    auto res = options("/v0/call", headers);
    ASSERT_TRUE(res);
    EXPECT_EQ(403, res->status) << res->body;
    EXPECT_EQ(R"({"error":"host not allowed"})", res->body);
}

TEST_F(HttpCorsTest, WithAuthOnAnOptionsWithoutAccessControlRequestMethodStillNeedsAToken) {
    // Only a CORS preflight skips the token: OPTIONS with an
    // Access-Control-Request-Method, from an allowed Origin, under /v0/.
    start(auth_on());
    const httplib::Headers no_request_method = {{"Origin", kAllowedOrigin},
                                                {"Access-Control-Request-Headers", "authorization"}};
    auto res = options("/v0/call", no_request_method);
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status) << res->body;

    const httplib::Headers no_origin = {{"Access-Control-Request-Method", "POST"}};
    res = options("/v0/call", no_origin);
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status) << res->body;

    res = options("/not-the-api", preflight(kAllowedOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status) << res->body;
}

TEST_F(HttpCorsTest, WithAuthOnAPreflightDoesNotAuthorizeTheRequestItAnnounces) {
    // A GET carrying Access-Control-Request-Method is not a preflight.
    start(auth_on());
    auto res = client->Get("/v0/devices", preflight(kAllowedOrigin, "GET"));
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status) << res->body;
}

TEST_F(HttpCorsTest, WithAuthOnAnAuthenticatedCrossOriginGetWorks) {
    start(auth_on());
    const httplib::Headers headers = {{"Origin", kAllowedOrigin}, {"Authorization", std::string("Bearer ") + kToken}};
    auto res = client->Get("/v0/devices", headers);
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status) << res->body;
    EXPECT_TRUE(nlohmann::json::parse(res->body).contains("devices")) << res->body;
    EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
    for (const char* name : kCorsHeaders) {
        EXPECT_LE(res->get_header_value_count(name), 1U) << name;
    }
}

TEST_F(HttpCorsTest, WithAuthOnARefusalToAnAllowedOriginCarriesTheCorsHeadersOnce) {
    // So the page can read the 401 instead of seeing a network error.
    start(auth_on());
    const httplib::Headers headers = {{"Origin", kAllowedOrigin}};
    auto res = client->Get("/v0/devices", headers);
    ASSERT_TRUE(res);
    EXPECT_EQ(401, res->status);
    EXPECT_EQ("Bearer", res->get_header_value("WWW-Authenticate"));
    EXPECT_EQ(R"({"error":"unauthorized"})", res->body);
    EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
    for (const char* name : kCorsHeaders) {
        EXPECT_LE(res->get_header_value_count(name), 1U) << name;
    }
}

// A preflight is answered before routing; a plain OPTIONS reaches the OPTIONS
// routes. Both get each header from the CORS hook, once.
TEST_F(HttpCorsTest, WithAuthOffAPreflightSendsAccessControlAllowHeadersOnce) {
    start(auth_off());
    for (const auto& [name, headers] :
         {std::pair<std::string, httplib::Headers>{"preflight", preflight(kAllowedOrigin)},
          std::pair<std::string, httplib::Headers>{"plain OPTIONS", httplib::Headers{{"Origin", kAllowedOrigin}}}}) {
        SCOPED_TRACE(name);
        for (const std::string path : {"/v0/call", "/v0/state"}) {
            SCOPED_TRACE(path);
            auto res = options(path, headers);
            ASSERT_TRUE(res);
            EXPECT_EQ(204, res->status);
            EXPECT_EQ(1U, res->get_header_value_count("Access-Control-Allow-Headers"));
            EXPECT_TRUE(lists(res->get_header_value("Access-Control-Allow-Headers"), "Authorization"));
            EXPECT_TRUE(lists(res->get_header_value("Access-Control-Allow-Headers"), "Content-Type"));
        }
    }
}

TEST_F(HttpCorsTest, WithAuthOffAPreflightSendsAccessControlAllowMethodsOnce) {
    start(auth_off());
    for (const auto& [name, headers] :
         {std::pair<std::string, httplib::Headers>{"preflight", preflight(kAllowedOrigin)},
          std::pair<std::string, httplib::Headers>{"plain OPTIONS", httplib::Headers{{"Origin", kAllowedOrigin}}}}) {
        SCOPED_TRACE(name);
        for (const std::string path : {"/v0/call", "/v0/state"}) {
            SCOPED_TRACE(path);
            auto res = options(path, headers);
            ASSERT_TRUE(res);
            EXPECT_EQ(204, res->status);
            EXPECT_EQ(1U, res->get_header_value_count("Access-Control-Allow-Methods"));
            EXPECT_EQ("GET, POST, OPTIONS", res->get_header_value("Access-Control-Allow-Methods"));
        }
    }
}

TEST_F(HttpCorsTest, WithAuthOffAPreflightSendsAccessControlAllowOriginOnce) {
    start(auth_off());
    auto res = options("/v0/call", preflight(kAllowedOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(1U, res->get_header_value_count("Access-Control-Allow-Origin"));
    EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
}

TEST_F(HttpCorsTest, AnotherOriginGetsNoAllowOrigin) {
    for (const bool auth : {false, true}) {
        SCOPED_TRACE(auth ? "auth on" : "auth off");
        start(auth ? auth_on() : auth_off());
        httplib::Headers headers = {{"Origin", kOtherOrigin}};
        if (auth) {
            headers.emplace("Authorization", std::string("Bearer ") + kToken);
        }
        auto res = client->Get("/v0/devices", headers);
        ASSERT_TRUE(res);
        EXPECT_EQ(200, res->status) << res->body;
        for (const char* name : kCorsHeaders) {
            EXPECT_FALSE(res->has_header(name)) << name << ": " << res->get_header_value(name);
        }
        TearDown();
    }
}

TEST_F(HttpCorsTest, AnEchoedOriginIsMarkedVaryOriginOnce) {
    // The reply depends on Origin, so a cache must not serve it to another
    // origin: Vary: Origin on every reply once an allowlist is configured.
    start(auth_on());
    const std::string bearer = std::string("Bearer ") + kToken;
    const std::vector<std::pair<std::string, httplib::Headers>> requests = {
        {"allowed", {{"Origin", kAllowedOrigin}, {"Authorization", bearer}}},
        {"other", {{"Origin", kOtherOrigin}, {"Authorization", bearer}}},
        {"no origin", {{"Authorization", bearer}}},
        {"refused", {{"Origin", kAllowedOrigin}}},
    };
    for (const auto& [name, headers] : requests) {
        SCOPED_TRACE(name);
        auto res = client->Get("/v0/devices", headers);
        ASSERT_TRUE(res);
        EXPECT_EQ(1U, res->get_header_value_count("Vary"));
        EXPECT_TRUE(lists(res->get_header_value("Vary"), "Origin")) << res->get_header_value("Vary");
    }
    auto res = options("/v0/call", preflight(kAllowedOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(1U, res->get_header_value_count("Vary"));
    EXPECT_TRUE(lists(res->get_header_value("Vary"), "Origin")) << res->get_header_value("Vary");
}

TEST_F(HttpCorsTest, WithNoAllowlistNothingCorsIsSent) {
    // The default: no origin is allowed and no CORS header is sent, on any
    // reply. Before #460 the OPTIONS routes sent Allow-Headers and
    // Allow-Methods even here.
    runtime::HttpConfig config;
    start(config);
    std::vector<std::pair<std::string, httplib::Result>> replies;
    replies.emplace_back("GET", client->Get("/v0/devices", httplib::Headers{{"Origin", kAllowedOrigin}}));
    replies.emplace_back("OPTIONS", options("/v0/call", httplib::Headers{{"Origin", kAllowedOrigin}}));
    replies.emplace_back("OPTIONS without Origin", options("/v0/call", httplib::Headers{}));
    replies.emplace_back("preflight", options("/v0/call", preflight(kAllowedOrigin)));
    for (const auto& [name, res] : replies) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(res);
        EXPECT_EQ(name == "GET" ? 200 : 204, res->status);
        // cpp-httplib sends its own Vary: Accept-Encoding with a compressed body.
        EXPECT_FALSE(lists(res->get_header_value("Vary"), "Origin")) << res->get_header_value("Vary");
        for (const char* header : kCorsHeaders) {
            EXPECT_FALSE(res->has_header(header)) << header << ": " << res->get_header_value(header);
        }
    }
}

TEST_F(HttpCorsTest, CredentialsAreAllowedOnceForAnAllowedOrigin) {
    runtime::HttpConfig config = auth_on();
    config.cors_allow_credentials = true;
    start(config);
    auto res = options("/v0/call", preflight(kAllowedOrigin));
    ASSERT_TRUE(res);
    EXPECT_EQ(204, res->status);
    EXPECT_EQ(1U, res->get_header_value_count("Access-Control-Allow-Credentials"));
    EXPECT_EQ("true", res->get_header_value("Access-Control-Allow-Credentials"));
    EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
}

TEST_F(HttpCorsTest, AWildcardIsNeverSentWithCredentials) {
    // Config validation refuses "*" with cors_allow_credentials; a server
    // built from such a config anyway allows no origin rather than "*".
    runtime::HttpConfig config = auth_off();
    config.cors_allowed_origins = {"*"};
    config.cors_allow_credentials = true;
    start(config);
    auto res = client->Get("/v0/devices", httplib::Headers{{"Origin", kAllowedOrigin}});
    ASSERT_TRUE(res);
    EXPECT_EQ(200, res->status);
    for (const char* name : kCorsHeaders) {
        EXPECT_FALSE(res->has_header(name)) << name << ": " << res->get_header_value(name);
    }
}

// The 404 for a path holding a byte that is not valid UTF-8 (#594) is still a
// JSON 404 an allowed origin can read: the error handler writes the body, the
// post-routing hook adds the CORS headers once (#460).
TEST_F(HttpCorsTest, ANonUtf8UnroutedPathIsANotFoundWithTheCorsHeadersOnce) {
    for (const bool auth : {false, true}) {
        SCOPED_TRACE(auth ? "auth on" : "auth off");
        start(auth ? auth_on() : auth_off());
        httplib::Headers headers{{"Origin", kAllowedOrigin}};
        if (auth) {
            headers.emplace("Authorization", std::string("Bearer ") + kToken);
        }
        auto res = client->Get("/%FF", headers);
        ASSERT_TRUE(res) << "no response: the server died";
        EXPECT_EQ(404, res->status);
        ASSERT_TRUE(nlohmann::json::accept(res->body)) << res->body;
        EXPECT_EQ("NOT_FOUND", nlohmann::json::parse(res->body)["status"]["code"]);
        EXPECT_EQ(1U, res->get_header_value_count("Access-Control-Allow-Origin"));
        EXPECT_EQ(kAllowedOrigin, res->get_header_value("Access-Control-Allow-Origin"));
        auto again = client->Get("/v0/devices", headers);
        ASSERT_TRUE(again) << "server stopped answering";
        EXPECT_EQ(200, again->status);
        TearDown();
    }
}

//=============================================================================
// GET /v0/events: non-UTF-8 bytes and bytes values (#594)
//
// A frame carries provider- and engine-supplied strings. A byte that is not
// valid UTF-8 must not abort the runtime or end the stream, and a bytes signal
// value goes out as base64, as the REST API sends it.
//=============================================================================

class HttpEventStreamTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        emitter = std::make_shared<events::EventEmitter>(100, 8);
        state_cache->set_event_emitter(emitter);

        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        mock_provider->_id = "test_provider";
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        provider_registry->add_provider("test_provider", mock_provider);

        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;  // OS-assigned port

        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.event_emitter = emitter;
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(server->start(error)) << "Failed to start HTTP server: " << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    void TearDown() override {
        if (reader.joinable()) {
            reader.join();
        }
        server->stop();
        server.reset();
    }

    // A device "sigdev" with one signal, `signal_id`, declared as `declared_type`
    // (`value`'s type when unset), whose first read is `value`.
    void RegisterOneSignalDevice(const std::string& signal_id, const anolis::deviceprovider::v1::Value& value,
                                 std::optional<anolis::deviceprovider::v1::ValueType> declared_type = std::nullopt) {
        const auto signal_type = declared_type.value_or(value.type());
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device>& devices) {
            Device dev;
            dev.set_device_id("sigdev");
            devices.push_back(dev);
            return true;
        }));
        EXPECT_CALL(*mock_provider, describe_device("sigdev", _))
            .WillOnce(Invoke([signal_id, signal_type](const std::string&, DescribeDeviceResponse& response) {
                response.mutable_device()->set_device_id("sigdev");
                auto* signal = response.mutable_capabilities()->add_signals();
                signal->set_signal_id(signal_id);
                signal->set_name(signal_id);
                signal->set_value_type(signal_type);
                signal->set_poll_hint_hz(1.0);  // polled by default
                return true;
            }));
        registry->discover_provider("test_provider", *mock_provider);
        EXPECT_CALL(*mock_provider, read_signals("sigdev", _, _, _))
            .WillOnce(
                Invoke([signal_id, value](const std::string&, const std::vector<std::string>&,
                                          ReadSignalsResponse& response, anolis::deviceprovider::v1::Status_Code&) {
                    auto* read = response.add_values();
                    read->set_signal_id(signal_id);
                    *read->mutable_value() = value;
                    read->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
                    return true;
                }));
    }

    struct Frame {
        std::string event;
        std::string data;
    };

    // Opens /v0/events on its own connection and collects frames until `count`
    // have arrived or the stream ends; returns once the subscription exists, so
    // nothing emitted afterwards can be missed.
    void Listen(size_t count) {
        const size_t before = emitter->subscriber_count();
        reader = std::thread([this, count] {
            httplib::Client sse("127.0.0.1", server->get_port());
            sse.set_read_timeout(10, 0);
            std::string buffer;
            sse.Get("/v0/events", [&](const char* data, size_t length) {
                buffer.append(data, length);
                for (auto end = buffer.find("\n\n"); end != std::string::npos; end = buffer.find("\n\n")) {
                    const std::string block = buffer.substr(0, end);
                    buffer.erase(0, end + 2);
                    if (block.starts_with(":")) {
                        continue;  // keep-alive comment
                    }
                    Frame frame;
                    std::istringstream lines(block);
                    for (std::string line; std::getline(lines, line);) {
                        if (line.starts_with("event: ")) frame.event = line.substr(7);
                        if (line.starts_with("data: ")) frame.data = line.substr(6);
                    }
                    std::lock_guard<std::mutex> lock(frames_mutex);
                    frames.push_back(frame);
                }
                std::lock_guard<std::mutex> lock(frames_mutex);
                return frames.size() < count;
            });
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (emitter->subscriber_count() == before && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_GT(emitter->subscriber_count(), before) << "the SSE client never subscribed";
    }

    std::vector<Frame> Collected() {
        if (reader.joinable()) {
            reader.join();
        }
        std::lock_guard<std::mutex> lock(frames_mutex);
        return frames;
    }

    // Polls a reading of a double signal that carries `value`, which holds
    // nothing, and expects no value on the stream, on REST and in telemetry.
    void ExpectReadAsNoValue(const anolis::deviceprovider::v1::Value& value) {
        RegisterOneSignalDevice("temp", value, anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
        ASSERT_TRUE(state_cache->initialize());
        const auto sink_events = emitter->subscribe();
        ASSERT_TRUE(sink_events);
        Listen(1);

        state_cache->poll_once(*provider_registry);

        const auto got = Collected();
        ASSERT_EQ(got.size(), 1U);
        EXPECT_EQ(got[0].event, "state_update");
        const auto frame = nlohmann::json::parse(got[0].data);
        ASSERT_TRUE(frame.contains("value")) << got[0].data;
        EXPECT_TRUE(frame["value"].is_null()) << got[0].data;

        httplib::Client client("127.0.0.1", server->get_port());
        auto res = client.Get("/v0/state/test_provider/sigdev");
        ASSERT_TRUE(res);
        ASSERT_EQ(200, res->status) << res->body;
        const auto state = nlohmann::json::parse(res->body);
        ASSERT_EQ(state["values"].size(), 1U) << res->body;
        ASSERT_TRUE(state["values"][0].contains("value")) << res->body;
        EXPECT_TRUE(state["values"][0]["value"].is_null()) << res->body;

        const auto event = sink_events->pop(1000);
        ASSERT_TRUE(event.has_value());
        const auto* update = std::get_if<events::StateUpdateEvent>(&*event);
        ASSERT_NE(update, nullptr);
        const std::string line = telemetry::format_line_protocol(*update);
        EXPECT_NE(line.find(" quality=\"OK\" "), std::string::npos) << line;
        EXPECT_EQ(line.find("value"), std::string::npos) << line;
    }

    void EmitModeChange() { emitter->emit(events::ModeChangeEvent{0, "MANUAL", "AUTO", 0}); }

    // The server still answers a fresh request.
    void ExpectServerStillServing() {
        httplib::Client client("127.0.0.1", server->get_port());
        client.set_connection_timeout(1, 0);
        auto res = client.Get("/v0/devices");
        ASSERT_TRUE(res) << "server stopped answering";
        EXPECT_EQ(200, res->status);
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::shared_ptr<events::EventEmitter> emitter;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<HttpServer> server;
    std::thread reader;
    std::mutex frames_mutex;
    std::vector<Frame> frames;
};

TEST_F(HttpEventStreamTest, BytesValueIsSentAsBase64AndTheStreamContinues) {
    anolis::deviceprovider::v1::Value blob;
    blob.set_type(anolis::deviceprovider::v1::VALUE_TYPE_BYTES);
    blob.set_bytes_value(std::string("\xFF\x00\x10", 3));
    RegisterOneSignalDevice("blob", blob);
    ASSERT_TRUE(state_cache->initialize());
    Listen(2);

    state_cache->poll_once(*provider_registry);
    EmitModeChange();

    const auto got = Collected();
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(got[0].event, "state_update");
    ASSERT_TRUE(nlohmann::json::accept(got[0].data)) << got[0].data;
    const auto data = nlohmann::json::parse(got[0].data);
    EXPECT_EQ(data["signal_id"], "blob");
    EXPECT_EQ(data["value"], (nlohmann::json{{"type", "bytes"}, {"base64", "/wAQ"}})) << got[0].data;
    EXPECT_EQ(got[1].event, "mode_change") << "an event after the bytes value must still arrive";
    ExpectServerStillServing();
}

// A typed signal's reading can arrive with no value (a provider that omits it
// on a fault, say). REST and the SSE stream both send it as null, and telemetry
// writes no value field, so a client cannot mistake it for a reading (#1063).
TEST_F(HttpEventStreamTest, AReadingWithNoValueIsSentAsNoValue) {
    ExpectReadAsNoValue(anolis::deviceprovider::v1::Value{});
}

// The same absent value with its type still set: it must not read as that
// type's zero (#1087).
TEST_F(HttpEventStreamTest, AReadingThatSetsOnlyItsTypeIsSentAsNoValueToo) {
    anolis::deviceprovider::v1::Value type_only;
    type_only.set_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
    ExpectReadAsNoValue(type_only);
}

// A provider cannot send this today: the protobuf parser rejects a string
// field that is not valid UTF-8. The mock puts one straight into the cache to
// pin that a state_update frame with such a string is still serialized, with
// invalid sequences replaced, rather than throwing.
TEST_F(HttpEventStreamTest, NonUtf8StringSignalIsReplacedAndTheStreamContinues) {
    anolis::deviceprovider::v1::Value text;
    text.set_type(anolis::deviceprovider::v1::VALUE_TYPE_STRING);
    text.set_string_value(std::string("ok \xFF end"));
    RegisterOneSignalDevice("status", text);
    ASSERT_TRUE(state_cache->initialize());
    Listen(2);

    state_cache->poll_once(*provider_registry);
    EmitModeChange();

    const auto got = Collected();
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(got[0].event, "state_update");
    ASSERT_TRUE(nlohmann::json::accept(got[0].data)) << got[0].data;
    const auto data = nlohmann::json::parse(got[0].data);
    EXPECT_EQ(data["value"], (nlohmann::json{{"type", "string"}, {"string", "ok \xEF\xBF\xBD end"}})) << got[0].data;
    EXPECT_EQ(got[1].event, "mode_change") << "an event after the string value must still arrive";
    ExpectServerStillServing();
}

TEST_F(HttpEventStreamTest, NonUtf8FaultMessageIsReplacedAndTheStreamContinues) {
    Listen(2);

    emitter->emit(events::AutomationFaultEvent{0, "tick", std::string("tick threw: \xFF\xFE end"), 0});
    EmitModeChange();

    const auto got = Collected();
    ASSERT_EQ(got.size(), 2U);
    EXPECT_EQ(got[0].event, "automation_fault");
    ASSERT_TRUE(nlohmann::json::accept(got[0].data)) << got[0].data;
    const auto data = nlohmann::json::parse(got[0].data);
    EXPECT_EQ(data["locus"], "tick");
    // 0xFF and 0xFE are each an invalid sequence of one byte, so each becomes
    // U+FFFD; the valid text around them is kept.
    EXPECT_EQ(data["error"], "tick threw: \xEF\xBF\xBD\xEF\xBF\xBD end");
    EXPECT_EQ(got[1].event, "mode_change") << "an event after the fault must still arrive";
    ExpectServerStillServing();
}

// Captures std::cerr, where the logger writes, for one scope, and puts it back
// however the scope ends: an exception escaping the code under test must not
// leave std::cerr pointing at a destroyed buffer.
class CerrCapture {
public:
    CerrCapture() : old_(std::cerr.rdbuf(captured_.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(old_); }
    CerrCapture(const CerrCapture&) = delete;
    CerrCapture& operator=(const CerrCapture&) = delete;
    CerrCapture(CerrCapture&&) = delete;
    CerrCapture& operator=(CerrCapture&&) = delete;

    std::string str() const { return captured_.str(); }

private:
    std::ostringstream captured_;
    std::streambuf* old_;
};

// cpp-httplib calls the content provider outside its routing try/catch, so an
// exception escaping a stream step would reach std::terminate (#594). A step
// that throws ends that one stream, says why in the log, and returns.
TEST(SseStreamStep, AnExceptionEndsTheStreamAndIsLogged) {
    events::EventEmitter emitter(10, 1);
    auto subscription = emitter.subscribe();
    ASSERT_TRUE(subscription);
    emitter.emit(events::ModeChangeEvent{0, "MANUAL", "AUTO", 0});

    httplib::DataSink sink;
    bool wrote = false;
    sink.write = [&wrote](const char*, size_t) {
        wrote = true;
        return true;
    };
    int idle_polls = 0;
    const auto throwing = [](const events::Event&) -> std::string { throw std::runtime_error("formatter blew up"); };

    bool keep_streaming = true;
    std::string log;
    {
        CerrCapture capture;
        keep_streaming = sse_stream_step(*subscription, sink, idle_polls, throwing, "sse-test");
        log = capture.str();
    }

    EXPECT_FALSE(keep_streaming);
    EXPECT_FALSE(wrote);
    EXPECT_NE(log.find("sse-test"), std::string::npos) << log;
    EXPECT_NE(log.find("formatter blew up"), std::string::npos) << log;
}

TEST(SseStreamStep, ANonStandardExceptionAlsoEndsTheStream) {
    events::EventEmitter emitter(10, 1);
    auto subscription = emitter.subscribe();
    ASSERT_TRUE(subscription);
    emitter.emit(events::ModeChangeEvent{0, "MANUAL", "AUTO", 0});

    httplib::DataSink sink;
    sink.write = [](const char*, size_t) { return true; };
    int idle_polls = 0;
    const auto throwing = [](const events::Event&) -> std::string { throw 42; };

    bool keep_streaming = true;
    std::string log;
    {
        CerrCapture capture;
        keep_streaming = sse_stream_step(*subscription, sink, idle_polls, throwing, "sse-test");
        log = capture.str();
    }

    EXPECT_FALSE(keep_streaming);
    EXPECT_NE(log.find("sse-test"), std::string::npos) << log;
}

TEST(SseStreamStep, AFormattedEventIsWrittenAndTheStreamContinues) {
    events::EventEmitter emitter(10, 1);
    auto subscription = emitter.subscribe();
    ASSERT_TRUE(subscription);
    emitter.emit(events::ModeChangeEvent{0, "MANUAL", "AUTO", 0});

    httplib::DataSink sink;
    std::string written;
    sink.write = [&written](const char* data, size_t length) {
        written.append(data, length);
        return true;
    };
    int idle_polls = 3;
    const auto format = [](const events::Event&) -> std::string { return "frame\n\n"; };

    EXPECT_TRUE(sse_stream_step(*subscription, sink, idle_polls, format, "sse-test"));
    EXPECT_EQ(written, "frame\n\n");
    EXPECT_EQ(idle_polls, 0);
}

#if ANOLIS_ENABLE_AUTOMATION
//=============================================================================
// GET /v0/automation/tree serves the loaded definition (#584)
//
// The endpoint reports what is running: the bytes the engine loaded and
// digested, never a fresh read of the source file, which may since have been
// edited or removed.
//=============================================================================

namespace {

std::string sha256_hex(const std::string& data) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> md{};
    unsigned int md_len = 0;
    if (EVP_Digest(data.data(), data.size(), md.data(), &md_len, EVP_sha256(), nullptr) != 1) {
        return "";
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < md_len; ++i) {
        out.push_back(kHex[md[i] >> 4]);
        out.push_back(kHex[md[i] & 0x0F]);
    }
    return out;
}

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

constexpr char kLoadedTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
    <BehaviorTree ID="TestNoop">
        <AlwaysSuccess />
    </BehaviorTree>
</root>
)";

constexpr char kEditedTreeXml[] =
    R"(<root BTCPP_format="4"><BehaviorTree ID="EditedAfterStartup"><AlwaysFailure/></BehaviorTree></root>)";

}  // namespace

class HttpAutomationTreeTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        call_router = std::make_unique<control::CallRouter>(*registry, *state_cache);
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        mode_manager = std::make_unique<automation::ModeManager>(automation::RuntimeMode::MANUAL);
        bt_runtime = std::make_unique<automation::BTRuntime>(*state_cache, *call_router, *provider_registry,
                                                             *mode_manager, nullptr);

        runtime::HttpConfig http_config;
        http_config.enabled = true;
        http_config.bind = "127.0.0.1";
        http_config.port = 0;  // OS-assigned port

        HttpServerDependencies dependencies(*registry, *state_cache, *call_router, *provider_registry);
        dependencies.mode_manager = mode_manager.get();
        dependencies.bt_runtime = bt_runtime.get();
        dependencies.definition_check = [this] { return definition_check; };
        server = std::make_unique<HttpServer>(http_config, 100, std::move(dependencies));
        std::string error;
        ASSERT_TRUE(server->start(error)) << "Failed to start HTTP server: " << error;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        client = std::make_unique<httplib::Client>("127.0.0.1", server->get_port());
        client->set_connection_timeout(1, 0);

        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        tree_path = std::filesystem::temp_directory_path() / ("anolis-http-tree-" + std::to_string(nonce) + ".xml");
    }

    void TearDown() override {
        client.reset();
        server->stop();
        server.reset();
        std::error_code ec;
        std::filesystem::remove(tree_path, ec);
    }

    std::string status_digest() {
        auto res = client->Get("/v0/automation/status");
        EXPECT_TRUE(res);
        if (!res) return "";
        EXPECT_EQ(200, res->status) << res->body;
        return nlohmann::json::parse(res->body)["automation_version"]["digest"].get<std::string>();
    }

    // GET /v0/automation/tree must answer 200 {status, tree} with exactly the
    // loaded bytes, and those bytes must hash to the status digest.
    void ExpectServesLoadedTree(const std::string& when) {
        auto res = client->Get("/v0/automation/tree");
        ASSERT_TRUE(res) << when;
        ASSERT_EQ(200, res->status) << when << ": " << res->body;
        const auto body = nlohmann::json::parse(res->body);
        EXPECT_EQ(body.size(), 2U) << when << ": the response shape is {status, tree}";
        EXPECT_EQ(body["status"]["code"], "OK") << when;
        const auto tree = body["tree"].get<std::string>();
        EXPECT_EQ(tree, std::string(kLoadedTreeXml)) << when;
        EXPECT_EQ(sha256_hex(tree), status_digest()) << when;
    }

    automation::DefinitionCheck definition_check;  // set between requests only
    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<state::StateCache> state_cache;
    std::unique_ptr<control::CallRouter> call_router;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::unique_ptr<automation::ModeManager> mode_manager;
    std::unique_ptr<automation::BTRuntime> bt_runtime;
    std::unique_ptr<HttpServer> server;
    std::unique_ptr<httplib::Client> client;
    std::filesystem::path tree_path;
};

TEST_F(HttpAutomationTreeTest, ServesTheLoadedDefinitionAfterTheFileIsEditedOrRemoved) {
    write_file(tree_path, kLoadedTreeXml);
    const auto outcome = bt_runtime->load(automation::AutomationDefinitionRef{tree_path.string()});
    ASSERT_TRUE(outcome.ok) << outcome.error;
    ASSERT_EQ(outcome.version.digest, sha256_hex(kLoadedTreeXml));

    ExpectServesLoadedTree("at load");

    write_file(tree_path, kEditedTreeXml);
    ExpectServesLoadedTree("after the file was overwritten");

    std::filesystem::remove(tree_path);
    ASSERT_FALSE(std::filesystem::exists(tree_path));
    ExpectServesLoadedTree("after the file was removed");
}

TEST_F(HttpAutomationTreeTest, NoLoadedDefinitionIsNotFound) {
    auto res = client->Get("/v0/automation/tree");
    ASSERT_TRUE(res);
    EXPECT_EQ(404, res->status) << res->body;
    const auto body = nlohmann::json::parse(res->body);
    EXPECT_EQ(body["status"]["code"], "NOT_FOUND");
    EXPECT_EQ(body["status"]["message"], "No behavior tree loaded");
}

// #824: the findings on the wire. Where in the tree each one is stays in the log.
TEST_F(HttpAutomationTreeTest, StatusListsWhatTheDefinitionNamesAndTheMachineLacks) {
    const auto preflight = [&] {
        auto res = client->Get("/v0/automation/status");
        EXPECT_TRUE(res && res->status == 200);
        return res ? nlohmann::json::parse(res->body)["preflight"] : nlohmann::json();
    };
    const auto counts = [](int calls, int arguments, int signals) {
        return nlohmann::json{{"calls", calls}, {"call_arguments", arguments}, {"signals", signals}};
    };
    EXPECT_EQ((nlohmann::json{{"finding_count", 0},
                              {"findings", nlohmann::json::array()},
                              {"checked", counts(0, 0, 0)},
                              {"not_checked", counts(0, 0, 0)}}),
              preflight());

    using Finding = automation::DefinitionFinding;
    definition_check.checked = {4, 3, 2};
    definition_check.not_checked = {1, 2, 5};
    definition_check.unchecked = {"the arguments of p0/dev1/set"};
    definition_check.findings = {
        Finding{Finding::Cause::UnknownFunction, "p0/dev1", "sett", std::nullopt, "no sett", {"node 'x' (CallDevice)"}},
        Finding{Finding::Cause::UnknownSignal, "p0/dev1", std::nullopt, "tmep", "no tmep", {"node 'y' (ReadSignal)"}},
        Finding{Finding::Cause::DeviceAbsent, "p0/dev2", std::nullopt, std::nullopt, "gone", {}}};
    EXPECT_EQ((nlohmann::json{{"finding_count", 3},
                              {"findings",
                               {{{"device_handle", "p0/dev1"},
                                 {"function", "sett"},
                                 {"signal_id", nullptr},
                                 {"cause", "unknown_function"},
                                 {"message", "no sett"}},
                                {{"device_handle", "p0/dev1"},
                                 {"function", nullptr},
                                 {"signal_id", "tmep"},
                                 {"cause", "unknown_signal"},
                                 {"message", "no tmep"}},
                                {{"device_handle", "p0/dev2"},
                                 {"function", nullptr},
                                 {"signal_id", nullptr},
                                 {"cause", "device_absent"},
                                 {"message", "gone"}}}},
                              {"checked", counts(4, 3, 2)},
                              {"not_checked", counts(1, 2, 5)}}),
              preflight());

    // From a copy: assign() may free the old elements before it reads the value.
    const Finding first = definition_check.findings[0];
    definition_check.findings.assign(65, first);
    const auto many = preflight();
    EXPECT_EQ(65, many["finding_count"]);
    EXPECT_EQ(64U, many["findings"].size());
}

// #575: both end as `failed`; the reason says whether the engine faulted or the
// tree failed under on_terminal: stop.
TEST_F(HttpAutomationTreeTest, AFailedStatusSaysWhetherTheEngineFaultedOrTheTreeFailed) {
    const auto reason_of = [&](const std::string& root) -> std::string {
        write_file(tree_path, R"(<root BTCPP_format="4"><BehaviorTree ID="Main">)" + root + "</BehaviorTree></root>");
        const auto outcome = bt_runtime->load(automation::AutomationDefinitionRef{tree_path.string()});
        EXPECT_TRUE(outcome.ok) << outcome.error;
        std::string error;
        EXPECT_TRUE(mode_manager->set_mode(automation::RuntimeMode::MANUAL, error)) << error;
        EXPECT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, error)) << error;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            auto res = client->Get("/v0/automation/status");
            if (res && res->status == 200) {
                const auto body = nlohmann::json::parse(res->body);
                if (body["execution_status"] == "failed") {
                    return body.value("execution_reason", "(none)");
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return "(never failed)";
    };
    write_file(tree_path, kLoadedTreeXml);
    ASSERT_TRUE(bt_runtime->load(automation::AutomationDefinitionRef{tree_path.string()}).ok);
    bt_runtime->set_stop_on_terminal(true);
    std::string error;
    ASSERT_TRUE(bt_runtime->start(error)) << error;

    EXPECT_EQ("terminal_failure", reason_of("<AlwaysFailure/>"));
    // Throws at its first tick (#279).
    EXPECT_EQ("engine_fault", reason_of(R"(<SetBlackboard output_key="anolis.bt_service_context" value="no"/>)"));
    EXPECT_EQ(automation::RuntimeMode::FAULT, mode_manager->current_mode());
    EXPECT_EQ("terminal_failure", reason_of("<AlwaysFailure/>")) << "a new run after the fault";

    bt_runtime->stop();
}

// #1106: each field of the reply carries its own number, none scaled.
TEST(TickLatenessJsonTest, EachFieldCarriesItsOwnNumber) {
    EXPECT_EQ(encode_tick_lateness({.period_ms = 100,
                                    .window_ticks = 600,
                                    .p50_ms = 0.068,
                                    .p99_ms = 40.15,
                                    .max_ms = 640.141,
                                    .ticks = 987,
                                    .missed_ticks = 26,
                                    .run_max_ms = 2000.07,
                                    .overdue_ms = 0.021}),
              nlohmann::json::parse(R"({"period_ms": 100, "window_ticks": 600, "p50_ms": 0.068, "p99_ms": 40.15,
                  "max_ms": 640.141, "ticks": 987, "missed_ticks": 26, "run_max_ms": 2000.07, "overdue_ms": 0.021})"));
}

// #1106: how late the ticks start, null until the run has ticked, and answered
// while a tick hangs in a device call.
TEST_F(HttpAutomationTreeTest, StatusReportsTickLatenessWhileATickHangs) {
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> hung{false};
    auto mock = std::make_shared<NiceMock<MockProviderHandle>>();
    ON_CALL(*mock, is_available()).WillByDefault(Return(true));
    ON_CALL(*mock, list_devices(_)).WillByDefault(Invoke([](std::vector<Device>& devices) {
        devices.emplace_back().set_device_id("dev1");
        return true;
    }));
    ON_CALL(*mock, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string&, DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id("dev1");
            auto* function = response.mutable_capabilities()->add_functions();
            function->set_name("step");
            function->set_function_id(1);
            return true;
        }));
    ON_CALL(*mock, call(_, _, _, _, _)).WillByDefault(Invoke([&](auto&&...) {
        hung = true;
        released.wait();
        return true;
    }));
    provider_registry->add_provider("sim0", mock);
    registry->discover_provider("sim0", *mock);
    call_router->set_mode_manager(mode_manager.get(), "BLOCK");
    write_file(tree_path, R"(<root BTCPP_format="4"><BehaviorTree ID="Main">)"
                          R"(<CallDevice device_handle="sim0/dev1" function_name="step"/></BehaviorTree></root>)");
    ASSERT_TRUE(bt_runtime->load(automation::AutomationDefinitionRef{tree_path.string()}).ok);
    client->set_read_timeout(5, 0);

    const auto lateness = [&]() -> nlohmann::json {
        auto res = client->Get("/v0/automation/status");
        if (!res || res->status != 200) {
            ADD_FAILURE() << "no answer";
            return "(no answer)";
        }
        return nlohmann::json::parse(res->body).value("tick_lateness", nlohmann::json("(absent)"));
    };
    EXPECT_TRUE(lateness().is_null());

    std::string error;
    ASSERT_TRUE(bt_runtime->start(error)) << error;
    ASSERT_TRUE(mode_manager->set_mode(automation::RuntimeMode::AUTO, error)) << error;
    nlohmann::json late;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        late = lateness();
    } while (std::chrono::steady_clock::now() < deadline && !(late.is_object() && late["overdue_ms"] > 300.0));
    EXPECT_TRUE(hung.load());
    release.set_value();
    bt_runtime->stop();

    ASSERT_TRUE(late.is_object()) << late;
    EXPECT_GT(late["overdue_ms"], 300.0);
    EXPECT_EQ(late["period_ms"], 100);
    EXPECT_EQ(late["ticks"], 1);
    EXPECT_EQ(late["window_ticks"], 1);
    for (const char* field : {"p50_ms", "p99_ms", "max_ms", "run_max_ms"}) {
        EXPECT_TRUE(late[field].is_number_float()) << field;
    }
    EXPECT_TRUE(late["missed_ticks"].is_number_unsigned());
    EXPECT_EQ(late.size(), 9u);
}
#endif  // ANOLIS_ENABLE_AUTOMATION

#else  // ANOLIS_SKIP_HTTP_TESTS
TEST(HttpHandlersTest, DISABLED_SkippedUnderThreadSanitizer) {
    // This test exists to document that HttpHandlersTest suite is disabled
    // under TSAN due to cpp-httplib incompatibility. All 19 HTTP handler
    // tests are skipped when building with -fsanitize=thread.
    GTEST_SKIP() << "HTTP handler tests disabled under ThreadSanitizer";
}

#endif  // !ANOLIS_SKIP_HTTP_TESTS

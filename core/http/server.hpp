#pragma once

// Prevent Windows macro pollution (must be before httplib.h)
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#endif

#include <httplib.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "anolis_build_config.hpp"
#if ANOLIS_ENABLE_AUTOMATION
#include "automation/definition_check.hpp"
#endif
#include "control/stop_chain.hpp"
#include "events/event_types.hpp"
#include "health/health_snapshot.hpp"
#include "http/client_slots.hpp"
#include "http/http_config.hpp"
#include "provider/provider_session.hpp"  // Updated include
#include "registry/provider_registry.hpp"
#include "state/i_device_loss_latch.hpp"

// Forward declarations
namespace anolis {
namespace runtime {
class Runtime;
}
namespace registry {
class DeviceRegistry;
}
namespace state {
class StateCache;
}
namespace control {
class CallRouter;
class SafeStateController;
}  // namespace control
namespace events {
class EventEmitter;
class Subscription;
}  // namespace events
namespace automation {
class ModeManager;
class ParameterManager;
#if ANOLIS_ENABLE_AUTOMATION
class BTRuntime;
#endif
}  // namespace automation
namespace provider {
class ProviderSupervisor;
}  // namespace provider
namespace telemetry {
class InfluxSink;
}  // namespace telemetry
namespace runs {
class RunJournal;
}  // namespace runs
}  // namespace anolis

namespace anolis {
namespace http {

struct HttpServerDependencies {
    registry::DeviceRegistry &registry;
    state::StateCache &state_cache;
    control::CallRouter &call_router;
    registry::ProviderRegistry &provider_registry;

    HttpServerDependencies(registry::DeviceRegistry &registry_ref, state::StateCache &state_cache_ref,
                           control::CallRouter &call_router_ref, registry::ProviderRegistry &provider_registry_ref)
        : registry(registry_ref),
          state_cache(state_cache_ref),
          call_router(call_router_ref),
          provider_registry(provider_registry_ref) {}

    provider::ProviderSupervisor *supervisor = nullptr;
    std::shared_ptr<events::EventEmitter> event_emitter = nullptr;
    automation::ModeManager *mode_manager = nullptr;
    automation::ParameterManager *parameter_manager = nullptr;
    telemetry::InfluxSink *telemetry_sink = nullptr;             // optional: telemetry health surface
    runs::RunJournal *run_journal = nullptr;                     // optional: run registry
    std::string run_journal_unavailable;                         // why there is none, if one was expected
    control::SafeStateController *safe_state = nullptr;          // optional: e-stop safe-state + latch
    const state::IDeviceLossLatch *device_loss_latch = nullptr;  // optional: per-device loss latch (#285)
    const control::StopChainMonitor *stop_chain = nullptr;       // optional: observed emergency stop (#483)
    health::StalenessPolicy staleness_policy;                    // #220: device-liveness thresholds
    health::HealthReports *health_reports = nullptr;             // optional: bounds the wait for them (#454)
    // Optional (#698): the actuating functions no dispatchable AUTO->FAULT hook
    // call drives, as "provider/device/function". Set only with automation.
    std::function<std::vector<std::string>()> fault_uncovered_functions;
#if ANOLIS_ENABLE_AUTOMATION
    automation::BTRuntime *bt_runtime = nullptr;
    // Optional (#824): the names the definition uses, checked against the
    // inventory in force. Must not wait for a provider.
    std::function<automation::DefinitionCheck()> definition_check;
#endif
};

/**
 * @brief One step of a `GET /v0/events` stream.
 *
 * Waits up to a second for the subscription's next event and writes it as
 * formatted by `format`; after 15 consecutive empty waits it writes a
 * keep-alive comment instead. `idle_polls` counts those waits for this client
 * and is reset by every event sent.
 *
 * cpp-httplib calls a chunked content provider outside its routing try/catch,
 * so an exception escaping one reaches std::terminate and aborts the whole
 * runtime, not just one client's stream (#594). This step catches every
 * exception, logs it with `client_name` and ends this stream only.
 *
 * @return true to keep streaming; false to end the stream, after a failed
 *         write or an exception.
 */
bool sse_stream_step(events::Subscription &subscription, httplib::DataSink &sink, int &idle_polls,
                     const std::function<std::string(const events::Event &)> &format, const std::string &client_name);

/**
 * @brief HTTP server wrapper for Anolis runtime
 *
 * The HTTP server is an external adapter layer that exposes the
 * runtime's capabilities over REST endpoints. It runs in a separate
 * thread and delegates all operations to the kernel components
 * (Registry, StateCache, CallRouter).
 *
 * Thread model:
 * - Server runs in its own thread (via httplib::Server::listen_after_bind)
 * - Request handlers execute in httplib's thread pool
 * - All kernel operations are thread-safe (polling uses atomics/mutexes)
 *
 * Lifecycle:
 * - start() binds to configured port and spawns server thread
 * - stop() signals shutdown and joins server thread
 */
class HttpServer {
public:
    /**
     * @brief Construct HTTP server with references to kernel components
     *
     * @param config HTTP
     * configuration (bind address, port)
     * @param polling_interval_ms Polling interval from runtime config
     *
     * @param dependencies Aggregated kernel/service dependencies (required + optional pointers)
     */
    HttpServer(const runtime::HttpConfig &config, int polling_interval_ms, HttpServerDependencies dependencies);

    ~HttpServer();

    /**
     * @brief Start HTTP server
     *
     * Binds to configured address/port and starts server thread.
     * Returns true if server started successfully.
     *
     * @param error Populated with error message on failure
     * @return true if server started
     */
    bool start(std::string &error);

    /**
     * @brief Stop HTTP server
     *
     * Signals shutdown and waits for server thread to exit.
     * Safe to call multiple times.
     */
    void stop();

    /**
     * @brief Check if server is running
     */
    bool is_running() const { return running_.load(); }

    /**
     * @brief Get the port server is listening on
     *
     * With a configured port of 0 this is the port the OS assigned, valid
     * once start() has returned true.
     */
    int get_port() const { return port_; }

private:
    // Configuration
    runtime::HttpConfig config_;
    int port_ = 0;
    int polling_interval_ms_;

    // Kernel component references
    registry::DeviceRegistry &registry_;
    state::StateCache &state_cache_;
    control::CallRouter &call_router_;
    registry::ProviderRegistry &provider_registry_;
    provider::ProviderSupervisor *supervisor_;         // optional: nullptr when supervision disabled
    automation::ParameterManager *parameter_manager_;  // optional
    std::shared_ptr<events::EventEmitter> event_emitter_;
    automation::ModeManager *mode_manager_;             // optional
    telemetry::InfluxSink *telemetry_sink_;             // optional: nullptr when telemetry disabled
    runs::RunJournal *run_journal_;                     // optional: nullptr when run registry unavailable
    std::string run_journal_unavailable_;               // why it is unavailable, if known (#1077)
    control::SafeStateController *safe_state_;          // optional: e-stop safe-state + latch
    const state::IDeviceLossLatch *device_loss_latch_;  // optional: per-device loss latch (#285)
    const control::StopChainMonitor *stop_chain_;       // optional: observed emergency stop (#483)
    health::StalenessPolicy staleness_policy_;          // #220: device-liveness thresholds
    health::HealthReports *health_reports_ = nullptr;   // #454
    std::function<std::vector<std::string>()> fault_uncovered_functions_;  // optional (#698)
#if ANOLIS_ENABLE_AUTOMATION
    automation::BTRuntime *bt_runtime_;                              // optional
    std::function<automation::DefinitionCheck()> definition_check_;  // optional (#824)
#endif

    // SSE client tracking
    static constexpr int MAX_SSE_CLIENTS = 32;
    ClientSlots sse_slots_{MAX_SSE_CLIENTS};
    std::atomic<uint64_t> next_sse_client_{1};  // names the client in the log

    // Server state
    std::unique_ptr<httplib::Server> server_;
    std::unique_ptr<std::thread> server_thread_;
    std::atomic<bool> running_{false};
    std::chrono::steady_clock::time_point start_time_;

    // Route setup
    void setup_routes();

    // Route handlers (implemented in handlers.cpp)
    void handle_get_devices(const httplib::Request &req, httplib::Response &res);
    void handle_get_device_capabilities(const httplib::Request &req, httplib::Response &res);
    void handle_get_state(const httplib::Request &req, httplib::Response &res);
    void handle_get_device_state(const httplib::Request &req, httplib::Response &res);
    void handle_post_call(const httplib::Request &req, httplib::Response &res);
    void handle_get_runtime_status(const httplib::Request &req, httplib::Response &res);
    void handle_get_mode(const httplib::Request &req, httplib::Response &res);
    void handle_post_mode(const httplib::Request &req, httplib::Response &res);
    void handle_post_estop(const httplib::Request &req, httplib::Response &res);
    void handle_post_estop_clear(const httplib::Request &req, httplib::Response &res);
    void handle_get_parameters(const httplib::Request &req, httplib::Response &res);
    void handle_post_parameters(const httplib::Request &req, httplib::Response &res);
    void handle_get_automation_tree(const httplib::Request &req, httplib::Response &res);
    void handle_get_automation_status(const httplib::Request &req, httplib::Response &res);
    void handle_get_providers_health(const httplib::Request &req, httplib::Response &res);
    void handle_get_telemetry_status(const httplib::Request &req, httplib::Response &res);

    // Run registry (#7)
    void handle_post_runs(const httplib::Request &req, httplib::Response &res);
    void handle_get_runs(const httplib::Request &req, httplib::Response &res);
    void handle_get_run(const httplib::Request &req, httplib::Response &res);
    void handle_post_run_close(const httplib::Request &req, httplib::Response &res);
    void handle_post_run_events(const httplib::Request &req, httplib::Response &res);
    void handle_get_run_events(const httplib::Request &req, httplib::Response &res);

    // SSE handler
    void handle_get_events(const httplib::Request &req, httplib::Response &res);
    std::string format_sse_event(const events::Event &event);
};

}  // namespace http
}  // namespace anolis

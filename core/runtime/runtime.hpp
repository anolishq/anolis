#pragma once

/**
 * @file runtime.hpp
 * @brief Top-level runtime orchestrator for provider startup, polling, HTTP, and supervision.
 */

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "anolis_build_config.hpp"
#if ANOLIS_ENABLE_AUTOMATION
#include "automation/definition_check.hpp"
#endif
#include "config.hpp"
#include "control/call_router.hpp"
#include "control/safe_state.hpp"
#include "control/stop_chain.hpp"
#include "events/event_emitter.hpp"
#include "health/health_reports.hpp"
#include "http/server.hpp"
#include "provider/heartbeat_sender.hpp"
#include "provider/loop_progress.hpp"
#include "provider/provider_session.hpp"  // Changed to interface
#include "provider/provider_supervisor.hpp"
#include "provider/provider_turn.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "runs/run_journal.hpp"
#include "state/device_loss_book.hpp"
#include "state/state_cache.hpp"
#include "telemetry/health_snapshot_task.hpp"
#include "telemetry/influx_sink.hpp"

namespace anolis {
namespace provider {
class ProviderHandle;
}
namespace automation {
class ModeManager;
class ParameterManager;
#if ANOLIS_ENABLE_AUTOMATION
class BTRuntime;
#endif
}  // namespace automation
namespace runtime {

/**
 * @brief The top-level Anolis runtime kernel instance.
 *
 * Runtime owns the core service graph: provider registry, device registry,
 * state cache, call router, optional HTTP/automation/telemetry services, and
 * provider supervision.
 *
 * Lifecycle:
 * `initialize()` constructs services, starts providers, performs discovery,
 * validates shared-bus ownership, and primes the initial state snapshot.
 * `run()` then starts background activity and enters the main supervision loop
 * until a shutdown signal requests exit.
 */
class Runtime {
public:
    /**
     * @brief Construct a runtime from an already-loaded configuration.
     */
    Runtime(const RuntimeConfig &config);

    /**
     * @brief Stop owned services on destruction.
     */
    ~Runtime();

    /**
     * @brief Initialize the runtime and all configured services.
     *
     * Error handling:
     * Returns false on startup timeout, provider launch failure, discovery
     * failure, ownership-validation failure, automation initialization failure,
     * or HTTP startup failure.
     */
    bool initialize(std::string &error);

    /**
     * @brief Enter the blocking main loop.
     *
     * Starts background polling, optionally starts automation ticking, and then
     * supervises provider health/restart policy until shutdown is requested.
     */
    void run();

    /**
     * @brief Stop owned runtime services and clear registered providers.
     *
     * Safe to call more than once.
     */
    void shutdown();

    // Access to core components (for HTTP and automation integration points)
    registry::DeviceRegistry &get_registry() { return *registry_; }
    state::StateCache &get_state_cache() { return *state_cache_; }
    const control::SafeStateController &get_safe_state() const { return *safe_state_controller_; }
    control::SafeStateController &get_safe_state() { return *safe_state_controller_; }
    const control::StopChainMonitor &get_stop_chain() const { return *stop_chain_; }
    control::CallRouter &get_call_router() { return *call_router_; }
    const state::DeviceLossBook &get_device_loss_book() const { return *device_loss_book_; }
#if ANOLIS_ENABLE_AUTOMATION
    // Null unless automation is enabled in the config.
    automation::ModeManager *get_mode_manager() { return mode_manager_.get(); }

    /**
     * @brief The names the automation definition uses, checked against the
     *        inventory in force (#824).
     *
     * For `preflight` in `GET /v0/automation/status`. Talks to no provider and
     * waits for none: a missing device is judged by the health
     * preflight_declared_calls() read when its provider had started.
     */
    automation::DefinitionCheck check_automation_definition() const;
#endif
    events::EventEmitter &get_event_emitter() { return *event_emitter_; }
    // Null when the journal could not be opened.
    runs::RunJournal *get_run_journal() { return run_journal_.get(); }

    registry::ProviderRegistry &get_provider_registry() { return provider_registry_; }

private:
    // Staged initialization helpers
    /** @brief A handle for a provider as configured, not started: at boot and for each restart. */
    std::shared_ptr<provider::ProviderHandle> make_provider(const provider::ProviderConfig &config);

    /** @brief Start each provider's heartbeats (#987), once the main loop is about to turn. */
    void start_heartbeats();
    /** @brief End them, and wait for an exchange in progress. */
    void stop_heartbeats();
    /** @brief Why the runtime makes no progress now, or nothing when it does (#987). */
    std::optional<std::string> stalled(std::chrono::milliseconds progress_timeout,
                                       std::chrono::milliseconds heartbeat_timeout) const;
    bool init_providers(std::chrono::steady_clock::time_point deadline, std::string &error);

    /** @brief What each available provider said of its health, read once for the checks below. */
    struct HealthRead {
        std::shared_ptr<const registry::Inventory> inventory;  // whose sessions were asked
        std::map<std::string, provider::ProviderReport> reports;
        std::map<std::string, std::string> unreadable;  // a provider with no report, and why (#995)
    };
    /**
     * @brief Ask each available provider for its health once.
     *
     * At startup, in turn, each for up to its timeout. After a restart only
     * `restarted` is asked so: nothing reads it again for these checks until
     * the next restart. The others are asked together, through HealthReports
     * (#1234): one is unreadable when it is busy with something else for
     * kGetHealthSessionWait, or has not answered after about a second.
     */
    HealthRead read_health(const std::string &restarted = "") const;

    /**
     * @brief Dry-run every config-declared hook / safe-state call against the
     *        live registry, once providers have reported their capabilities.
     *
     * These calls only ever run at a mode transition or an e-stop, so an
     * unresolvable device, unknown function, or mismatched argument type stays
     * invisible until the worst possible moment (#252). `--check-config` cannot
     * catch them: it exits before any provider starts, so no ArgSpec exists.
     *
     * Reports loudly. Returns each call the plan will make whose argument has
     * the wrong type for its function, or a value that type cannot hold, on
     * which startup refuses; after a
     * provider restart the caller only reports them.
     *
     * Keeps what each provider's health said of its missing devices for
     * check_automation_definition().
     */
    std::vector<std::string> preflight_declared_calls(const HealthRead &read);

    /**
     * @brief Check that every `polling.min_rates` signal is one the runtime
     *        polls (#981).
     *
     * Config validation has already compared the rates with
     * `polling.interval_ms`. Logs and returns each signal that its device lacks
     * or that is not polled, on which startup refuses; after a provider restart
     * the caller only reports them. A device its provider reports missing is a
     * warning and is not returned.
     *
     * @param provider_id Check only this provider's entries; empty checks all.
     *        A restart names its own provider, since another that is down cannot
     *        report its devices missing.
     * @param given The health to judge a device that is not registered by. Without
     *        it the providers are asked, and only when there is such a device.
     */
    std::vector<std::string> preflight_min_rates(const std::string &provider_id = "",
                                                 const HealthRead *given = nullptr) const;

    /**
     * @brief Give StateCache each provider's read-gap limit: three quarters of
     *        the shortest command watchdog timeout its devices report (#831).
     *        At startup and after a provider restart. One whose health was not
     *        read keeps the limit it had, unless it is the one restarted (#1234).
     */
    void refresh_poll_gap_limits(const HealthRead &read);

    /**
     * @brief Devices a provider reports missing and the registry does not
     *        hold, with the provider's reason (anolishq/anolis#461).
     *
     * A device reported UNREACHABLE that is not registered is one its provider
     * expected and could not bring up, such as bread's devices on an unpowered
     * bus. Says nothing of a provider in `read.unreadable`.
     */
    static control::AbsentDevices devices_reported_missing(const HealthRead &read);
#if ANOLIS_ENABLE_AUTOMATION
    /**
     * @brief Log what check_automation_definition() finds and what it could
     *        not check, once the providers have reported and after a restart.
     *
     * Reads nothing from a provider: preflight_declared_calls() has just read
     * the health it needs. Report only.
     *
     * @param provider_id Only this provider's uses; empty for all.
     */
    void preflight_automation_definition(const std::string &provider_id = "") const;
    automation::DefinitionCheck check_definition_uses(const std::vector<automation::DeclaredUse> &uses) const;
#endif
    bool init_core_services(std::string &error);
    bool init_automation(std::string &error);
    bool init_http(std::string &error);
    bool init_telemetry(std::string &error);
    bool init_runs(std::string &error);

    /**
     * @brief Restart one provider and atomically publish its replacement inventory.
     *
     * The existing registry entry is only replaced after the new provider
     * process starts, discovery succeeds, ownership validation passes, and the
     * state cache poll plan is rebuilt. All of that up to publication runs within
     * `restart_timeout_ms(provider_config)`, which `Hello` and `WaitReady` share
     * (#556).
     */
    bool restart_provider(const std::string &provider_id, const provider::ProviderConfig &provider_config);

    /**
     * @brief Log each latch the book engages (#285, #483), and start the thread
     *        that runs its due re-asserts (#427).
     */
    void wire_device_loss_book();
    // safety.stop_chain (#483): build the monitor, and install its clear guard
    // and its expected-loss reason.
    void wire_stop_chain();
    // Re-read the stop status; on a move to in_force or unknown, hold. Then
    // re-judge the per-device expectations, raising or resolving mismatches.
    void update_stop_chain();
    // Load-time checks on the stop chain, once providers have been discovered.
    void warn_stop_chain_config() const;
    // Per-device expectations with nothing to judge them by (#484).
    void warn_unjudgeable_expectations() const;

    /** @brief Re-assert a returning latched device's declared safe state, in any mode. */
    void reissue_safe_state_for(const std::string &device_handle);

    /**
     * @brief Apply `safety.on_startup` (#362): run the safe state once, or log
     *        that outputs were left as they were. Runs after provider discovery
     *        and before the HTTP server opens.
     */
    void apply_startup_outputs();

    RuntimeConfig config_;

    // Publishes the inventory; provider_registry_ reads its sessions from it
    // (#1131), so it is made first.
    std::unique_ptr<registry::DeviceRegistry> registry_ = std::make_unique<registry::DeviceRegistry>();
    registry::ProviderRegistry provider_registry_{*registry_};
    // One turn per provider id, kept across a replacement (#1117).
    provider::ProviderTurns provider_turns_;
    std::shared_ptr<events::EventEmitter> event_emitter_;  // Shared with StateCache + HTTP
    std::unique_ptr<state::StateCache> state_cache_;
    // As given to state_cache_: by startup, then by one restart at a time.
    std::map<std::string, std::chrono::milliseconds> poll_gap_limits_;
    std::unique_ptr<control::CallRouter> call_router_;
    std::unique_ptr<control::SafeStateController> safe_state_controller_;
    // Each device's loss, the latch and its due re-asserts (#285, #1165); told
    // by state_cache_.
    std::unique_ptr<state::DeviceLossBook> device_loss_book_;
    std::unique_ptr<control::StopChainMonitor> stop_chain_;  // reads state_cache_ and config_
    // Names a loss that is not a fault (#483); set before polling starts.
    std::function<std::optional<std::string>(const std::string &)> expected_loss_;
    // Runs the book's due safe-state re-asserts, on no thread that may hold a
    // provider's turn (#427, kernel RFC D6). Joined by shutdown().
    std::thread reassert_thread_;
    // For the endpoint and the task below, which it outlives (#454), and for a
    // restart, which has ended before shutdown() stops it (#1234).
    std::unique_ptr<health::HealthReports> health_reports_ = std::make_unique<health::HealthReports>();
    std::unique_ptr<http::HttpServer> http_server_;
    std::unique_ptr<telemetry::InfluxSink> telemetry_sink_;
    std::unique_ptr<telemetry::HealthSnapshotTask> health_snapshot_task_;
    std::unique_ptr<runs::RunJournal> run_journal_;
    std::atomic<std::thread::id> main_loop_thread_{};  // the thread in run(); empty before
    std::string run_journal_unavailable_;              // why run_journal_ is null, for /v0/runs
    std::optional<std::string> store_missing_;         // data_dir is not the store (data_dir_must_exist, #1077)
#if ANOLIS_ENABLE_AUTOMATION
    std::unique_ptr<automation::ModeManager> mode_manager_;
    std::unique_ptr<automation::ParameterManager> parameter_manager_;
    std::unique_ptr<automation::BTRuntime> bt_runtime_;
    std::vector<automation::DeclaredUse> declared_uses_;  // set with the definition, before HTTP starts
    mutable std::mutex missing_reports_mutex_;            // never held during an exchange with a provider
    automation::MissingReports missing_reports_;
#endif
    std::unique_ptr<provider::ProviderSupervisor> supervisor_;
    provider::LoopProgress main_progress_;  // the main loop's, for the heartbeat (#987)
    // One per provider that is to observe the runtime; only while run() loops.
    std::vector<std::unique_ptr<provider::HeartbeatSender>> heartbeats_;

    std::atomic<bool> running_{false};
};

/**
 * The behaviour-tree part of `--check-config` (#804): when automation is
 * enabled, loads automation.behavior_tree with the node set the runtime
 * registers, then checks its literal parameter names and device handles
 * against the config (#808). Returns false with the reason when it cannot
 * load or names something the config does not declare. Sets `checked` to
 * false when this runtime is built without automation, and
 * `unchecked_ports` to the ports that read the blackboard instead.
 */
bool check_behavior_tree(const RuntimeConfig &config, bool &checked, int &unchecked_ports, std::string &error);

/// The provider ids a config declares, for checking a tree against it (#808).
std::vector<std::string> declared_provider_ids(const RuntimeConfig &config);

}  // namespace runtime
}  // namespace anolis

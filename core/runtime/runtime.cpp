/**
 * @file runtime.cpp
 * @brief Implementation of staged runtime bring-up, supervision, and provider restart flows.
 *
 * Runtime startup is intentionally staged and fail-fast: providers are started,
 * devices are discovered, ownership claims are validated, and the state cache
 * is primed before the main loop begins accepting normal traffic.
 */

#include "runtime.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <future>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>

#if ANOLIS_ENABLE_AUTOMATION
#include "automation/bt_runtime.hpp"
#include "automation/parameter_manager.hpp"
#include "control/mode_manager.hpp"
#include "values/parameter_types.hpp"
#endif
#include "health/health_snapshot.hpp"
#include "logging/logger.hpp"
#include "min_rate_check.hpp"
#include "ownership_validation.hpp"
#include "poll_hint_check.hpp"
#include "provider/child_signals.hpp"
#include "provider/provider_handle.hpp"  // Required for instantiation
#include "provider/provider_supervisor.hpp"
#include "registry/kept_per_inventory.hpp"
#include "runtime/actuation_gate.hpp"
#include "signal_handler.hpp"

namespace anolis {
namespace runtime {

namespace {
#if ANOLIS_ENABLE_AUTOMATION
// The tree-against-config refusals as one message (#808).
std::string join_refusals(const std::vector<std::string> &refusals) {
    std::string joined;
    for (const auto &refusal : refusals) {
        joined += joined.empty() ? refusal : "; " + refusal;
    }
    return joined;
}

// Gives a hook call that did not succeed to the client that asked for this mode
// change, if one did (#1184). Never throws: that would end the hook callback, and
// FAULT's remaining calls with it. The caller logs the failure in any case.
void note_failed_hook(const ModeTransitionCallConfig &call, const control::CallResult &result) noexcept {
    try {
        if (auto *failed = automation::ModeManager::failed_hook_calls(); failed != nullptr) {
            failed->push_back({call.device_handle,
                               call.function_name.empty() ? std::to_string(call.function_id) : call.function_name,
                               result.error_message, control::cause_of(result), result.may_have_been_written});
        }
    } catch (...) {
        return;  // out of memory: the list is one short
    }
}

// The same for a FAULT-entry call the e-stop latch holds, which is not made.
void note_held_hook(const ModeTransitionCallConfig &call) noexcept {
    try {
        control::CallResult not_made{};
        not_made.error_message = "Not made: the e-stop latch holds actuation (POST /v0/estop/clear releases it)";
        note_failed_hook(call, not_made);
    } catch (...) {
        return;  // as above
    }
}
#endif

// One line for the FAULT-entry hook calls the e-stop latch held, in place of a
// failure per call (#648).
void log_held_fault_hooks(const char *site, std::size_t held, automation::RuntimeMode prev,
                          automation::RuntimeMode next) {
    if (held > 0) {
        LOG_INFO("[Runtime] " << held << " " << site << " hook call(s) (" << automation::mode_to_string(prev) << " -> "
                              << automation::mode_to_string(next)
                              << ") not made: the e-stop latch holds actuation (POST /v0/estop/clear releases it)");
    }
}

}  // namespace

Runtime::Runtime(const RuntimeConfig &config) : config_(config) {}

Runtime::~Runtime() { shutdown(); }

bool Runtime::initialize(std::string &error) {
    LOG_INFO("[Runtime] Initializing Anolis Core");
    // Before any provider is spawned, and whether or not HTTP is enabled: the
    // HTTP server's construction used to be what left SIGPIPE ignored (#549).
    provider::ignore_broken_pipe();
    const auto startup_begin = std::chrono::steady_clock::now();
    const auto startup_timeout_ms = startup_budget(config_).count();

    // Startup timeout is enforced across the whole bring-up sequence rather
    // than per subsystem so partially-live runtimes fail fast instead of
    // limping forward after one slow stage.
    // A stop signal ends it at the same points (#559).
    auto continue_startup = [&](const char *stage) -> bool {
        if (SignalHandler::is_shutdown_requested()) {
            error = "Stopped by a signal after '" + std::string(stage) + "'";
            return false;
        }

        auto now = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - startup_begin).count();
        if (elapsed_ms < startup_timeout_ms) {
            return true;
        }

        error = "Runtime startup timeout exceeded after '" + std::string(stage) + "' (" + std::to_string(elapsed_ms) +
                "ms >= " + std::to_string(startup_timeout_ms) + "ms)";
        return false;
    };

    if (!init_core_services(error)) {
        return false;
    }
    if (!continue_startup("init_core_services")) {
        return false;
    }

    // What --check-config refuses about the tree and the config, refused
    // before any provider is spawned or any startup output applied (#808).
    if (config_.automation.enabled) {
        bool tree_checked = false;
        int unchecked_ports = 0;
        std::string tree_error;
        if (!check_behavior_tree(config_, tree_checked, unchecked_ports, tree_error)) {
            error = "automation.behavior_tree: " + tree_error;
            return false;
        }
        if (unchecked_ports > 0) {
            LOG_INFO("[Runtime] Behavior tree: " << unchecked_ports
                                                 << " parameter or device port(s) read the blackboard, not checked");
        }
    }

    // Until the startup safe state has run, one timeout is enough to give a
    // provider up (#986): outputs may still be on from the last run.
    std::optional<provider::MakingSafe::Scope> making_safe(provider_turns_.make_safe());
    if (!init_providers(startup_begin + startup_budget(config_), error)) {
        return false;
    }
    if (!continue_startup("init_providers")) {
        return false;
    }

    if (!state_cache_->initialize()) {
        error = "State cache initialization failed: " + state_cache_->last_error();
        return false;
    }
    if (!continue_startup("state_cache.initialize")) {
        return false;
    }

    // Prime state cache once so initial HTTP calls observe a full snapshot
    state_cache_->poll_once(provider_registry_);
    if (!continue_startup("state_cache.poll_once")) {
        return false;
    }

    // The stop status after discovery and the first poll (#483). That poll is
    // synchronous and bounded by provider timeouts, so this is the bounded
    // wait: a status not readable by now reads unknown, and holds.
    warn_stop_chain_config();
    warn_unjudgeable_expectations();
    update_stop_chain();

    apply_startup_outputs();
    making_safe.reset();
    if (!continue_startup("safety.on_startup")) {
        return false;
    }

    if (!init_automation(error)) {
        return false;
    }
    if (!continue_startup("init_automation")) {
        return false;
    }

    // Telemetry is started before HTTP so the sink handle can be injected into the
    // HTTP server's dependencies (the /v0/telemetry/status health surface). The
    // sink only needs the event emitter (from init_core_services); nothing in HTTP
    // init depends on telemetry.
    if (!init_telemetry(error)) {
        return false;
    }
    if (!continue_startup("init_telemetry")) {
        return false;
    }

    // Run registry before HTTP so its handle can be injected into the server deps
    // (the /v0/runs surface + run_id on /v0/automation/status).
    if (!init_runs(error)) {
        return false;
    }
    if (!continue_startup("init_runs")) {
        return false;
    }

    if (!init_http(error)) {
        return false;
    }
    if (!continue_startup("init_http")) {
        return false;
    }

    LOG_INFO("[Runtime] Initialization complete");
    return true;
}

bool Runtime::init_core_services(std::string & /*error*/) {
    // Create event emitter
    // Subscriber budget:
    //   32  SSE clients   (HttpServer::MAX_SSE_CLIENTS)
    //    1  telemetry sink (InfluxSink, when enabled)
    //   ─────────────────
    //   33  total
    // Using 33 keeps MAX_SSE_CLIENTS accurate: 32 SSE connections are always
    // available regardless of whether telemetry is enabled.
    static constexpr size_t kMaxEventSubscribers = 33;
    event_emitter_ = std::make_shared<events::EventEmitter>(100, kMaxEventSubscribers);
    LOG_INFO("[Runtime] Event emitter created (max " << event_emitter_->max_subscribers() << " subscribers)");

    // Create state cache
    state_cache_ = std::make_unique<state::StateCache>(*registry_, config_.polling.interval_ms,
                                                       &SignalHandler::is_shutdown_requested);

    // Each device's loss and its latch (#285, #1165), which the cache tells
    // under its lock. The latch blocks the behaviour tree from re-commanding a
    // device that went unreachable, until an operator deliberately re-enters
    // AUTO. Without automation nothing can enter AUTO, so a return releases it
    // (#565).
#if ANOLIS_ENABLE_AUTOMATION
    const bool has_auto = config_.automation.enabled;
#else
    const bool has_auto = false;
#endif
    device_loss_book_ = std::make_unique<state::DeviceLossBook>(has_auto ? state::DeviceLossBook::Release::OnAuto
                                                                         : state::DeviceLossBook::Release::OnReturn);
    state_cache_->set_device_loss_book(device_loss_book_.get());

    // Wire event emitter to state cache
    state_cache_->set_event_emitter(event_emitter_);

    // Create call router
    call_router_ = std::make_unique<control::CallRouter>(*registry_, *state_cache_);

    // Create the e-stop safe-state controller and register its latch with the
    // call router so actuating calls are refused while an e-stop is latched.
    safe_state_controller_ =
        std::make_unique<control::SafeStateController>(*registry_, *call_router_, provider_registry_, config_.safety);
    call_router_->set_actuation_latch(safe_state_controller_.get());
    safe_state_controller_->set_provider_turns(&provider_turns_);
    // The ladder leaves out a device the device-loss latch holds for a
    // transport loss: its return re-asserts the safe state (#679).
    safe_state_controller_->set_unreachable_probe(
        [this](const std::string &handle) { return device_loss_book_->is_transport_lost(handle); });
    // The latch survives a restart: one file per machine under data_dir, keyed
    // by the config file's directory (#482). Restored here, before providers
    // start and long before HTTP opens.
    {
        const std::string data_dir = config_.runtime.data_dir.empty() ? "anolis-data" : config_.runtime.data_dir;
        auto store = std::make_unique<control::LatchStore>(data_dir, config_.config_dir);
        // With runtime.data_dir_must_exist, a missing or unmarked data_dir is a
        // disk that is not there, not a new store: start latched and write
        // nothing under it (#1077).
        if (config_.runtime.data_dir_must_exist) {
            store_missing_ = control::LatchStore::missing_store(data_dir);
        }
        if (store_missing_) {
            LOG_ERROR("[Runtime] The data store is not there: "
                      << *store_missing_
                      << ". Starting latched, with no run journal, and writing "
                         "nothing under it.");
            store->mark_unavailable(*store_missing_);
        }
        safe_state_controller_->attach_latch_store(std::move(store));
    }

    call_router_->set_device_loss_latch(device_loss_book_.get());
    wire_device_loss_book();
    wire_stop_chain();

    // Create provider supervisor
    supervisor_ = std::make_unique<provider::ProviderSupervisor>();
    LOG_INFO("[Runtime] Provider supervisor created");

    return true;
}

std::shared_ptr<provider::ProviderHandle> Runtime::make_provider(const provider::ProviderConfig &config) {
    auto turn = provider_turns_.for_id(config.id);
    // An exchange may take the timeout to write and again to be answered.
    turn->set_exchange_limit(2 * std::chrono::milliseconds(config.timeout_ms));
    auto provider = std::make_shared<provider::ProviderHandle>(
        config.id, config.command, config.args, config.timeout_ms, config.hello_timeout_ms, config.ready_timeout_ms,
        config_.runtime.shutdown_timeout_ms, std::move(turn), config.executor_failures);
    provider->abandon_health_reports_when(&SignalHandler::is_shutdown_requested);
    return provider;
}

std::optional<std::string> Runtime::stalled(std::chrono::milliseconds progress_timeout,
                                            std::chrono::milliseconds heartbeat_timeout) const {
    const auto now = provider::LoopProgress::Clock::now();
    if (const auto main = main_progress_.stalled_for(now, progress_timeout, heartbeat_timeout)) {
        return std::format("the main loop has made no progress for {} ms", main->count());
    }
#if ANOLIS_ENABLE_AUTOMATION
    if (bt_runtime_ && mode_manager_ && mode_manager_->current_mode() == automation::RuntimeMode::AUTO) {
        if (const auto tick = provider_turns_.tick_progress()->stalled_for(now, progress_timeout, heartbeat_timeout)) {
            return std::format("the behavior tree has made no progress for {} ms", tick->count());
        }
    }
#endif
    return std::nullopt;
}

void Runtime::start_heartbeats() {
    for (const auto &config : config_.providers) {
        if (config.controller_loss_policy == "disabled") {
            continue;
        }
        const std::chrono::milliseconds heartbeat_timeout(provider::heartbeat_timeout_ms(config));
        const std::chrono::milliseconds progress_timeout(
            provider::progress_timeout_ms(config, tick_period_ms(config_)));
        // The heartbeat can wait behind one exchange, which may take twice the
        // provider's timeout. Said only of a value somebody chose: it holds at
        // the default too, until stage 1 has measured these.
        if (config.heartbeat_timeout_ms && heartbeat_timeout.count() <= std::int64_t{3} * config.timeout_ms) {
            LOG_WARN("[Heartbeat] Provider '" << config.id << "': controller_loss.heartbeat_timeout_ms "
                                              << heartbeat_timeout.count() << " is not more than three times its "
                                              << "timeout_ms, so a slow exchange can be reported as a lost controller");
        }
        heartbeats_.push_back(std::make_unique<provider::HeartbeatSender>(
            config.id, heartbeat_timeout,
            [this, id = config.id]() -> std::shared_ptr<provider::ProviderSession> {
                return provider_registry_.get_provider(id);
            },
            [this, progress_timeout, heartbeat_timeout] { return stalled(progress_timeout, heartbeat_timeout); }));
        heartbeats_.back()->start();
    }
}

void Runtime::stop_heartbeats() {
    // All told first, so the wait is for the longest exchange, not for their sum.
    for (const auto &heartbeat : heartbeats_) {
        heartbeat->request_stop();
    }
    for (const auto &heartbeat : heartbeats_) {
        heartbeat->stop();
    }
    if (!heartbeats_.empty()) {
        LOG_INFO("[Heartbeat] Longest time between two turns: main loop "
                 << main_progress_.longest_interval().count() << " ms, tick loop "
                 << provider_turns_.tick_progress()->longest_interval().count() << " ms");
    }
    heartbeats_.clear();
}

bool Runtime::init_providers(std::chrono::steady_clock::time_point deadline, std::string &error) {
    // Start all providers and discover. They share what is left of the startup
    // budget, so a start that cannot make it ends at the deadline (#754).
    for (const auto &provider_config : config_.providers) {
        if (SignalHandler::is_shutdown_requested()) {
            error = "Stopped by a signal before starting provider '" + provider_config.id + "'";
            return false;
        }
        LOG_INFO("[Runtime] Starting provider: " << provider_config.id);
        LOG_DEBUG("[Runtime]   Command: " << provider_config.command);

        auto provider = make_provider(provider_config);

        provider->abandon_start_when(&SignalHandler::is_shutdown_requested);
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        const auto started = provider->start(left);
        if (!started) {
            error = "Failed to start provider '" + provider_config.id + "': " + started.error().message;
            if (std::chrono::steady_clock::now() >= deadline) {
                error =
                    std::format("Runtime startup timeout exceeded ({}ms). {}", startup_budget(config_).count(), error);
            }
            return false;
        }

        LOG_INFO("[Runtime] Provider " << provider_config.id << " started");

        // Register provider with supervisor
        supervisor_->register_provider(provider_config.id, provider_config.restart_policy);

        // Discover devices, then publish them with the session (#1131).
        LOG_INFO("[Registry] Discovering provider: " << provider_config.id);
        std::vector<registry::RegisteredDevice> devices;
        std::map<std::string, std::string> unregistered;
        if (!registry_->inspect_provider_devices(provider_config.id, *provider, devices, &unregistered)) {
            error = "Discovery failed for provider '" + provider_config.id + "': " + registry_->last_error();
            return false;
        }
        registry_->publish_provider(provider_config.id, provider, std::move(devices), std::move(unregistered));
    }

    const auto all_devices = registry_->get_all_devices();
    std::string ownership_error;
    if (!validate_ownership_claims(all_devices, ownership_error)) {
        LOG_ERROR("[Runtime] " << ownership_error);
        error = ownership_error;
        return false;
    }
    for (const auto &legacy_provider : providers_with_unchecked_legacy_ownership(all_devices)) {
        LOG_WARN("[Runtime] Provider '" << legacy_provider
                                        << "' publishes the old hw.* ownership tags and no anolis.claim; its "
                                           "devices' ownership is not checked. Upgrade the provider.");
    }

    LOG_INFO("[Runtime] Ownership validation passed");

    for (const auto &line : health::unmatched_excluded_signals(config_.health.excluded_signals, *registry_)) {
        LOG_WARN("[Runtime] " << line);
    }

    // Once, at startup: a restarted provider republishing its hints is not news.
    for (const auto &line : poll_hint_mismatches(all_devices, config_.polling.interval_ms)) {
        LOG_WARN("[Runtime] " << line);
    }

    LOG_INFO("[Runtime] All providers started");
    if (const auto unsampled = preflight_min_rates(); !unsampled.empty()) {
        error = "polling.min_rates cannot be met: " + unsampled.front();
        if (unsampled.size() > 1) {
            error += " (and " + std::to_string(unsampled.size() - 1) + " more, logged above)";
        }
        return false;
    }
    // A declared call whose argument has the wrong type for the function it
    // calls, or a value that type cannot hold, can never dispatch, so it is refused now, not found out when the
    // safe state or a mode transition needs it (review of #886).
    if (const auto mismatches = preflight_declared_calls(read_health()); !mismatches.empty()) {
        error = "declared call argument has a value its function cannot take: " + mismatches.front();
        if (mismatches.size() > 1) {
            error += " (and " + std::to_string(mismatches.size() - 1) + " more, logged above)";
        }
        return false;
    }

    // The firmware command watchdog is what stops a device when the runtime or
    // its provider is lost (#297). Keyed on the SDK-reserved watchdog_armed
    // metric; a device that does not report it makes no claim and stays quiet.
    const auto watchdogs = health::actuating_devices_with_watchdog_disarmed(provider_registry_);
    for (const auto &handle : watchdogs.disarmed) {
        LOG_WARN("[Runtime] preflight: " << handle
                                         << " has ACTUATE functions and reports watchdog_armed=false; its firmware "
                                            "watchdog will not stop it if the runtime or its provider is lost");
    }
    // A cached reading older than the bound says nothing about the watchdog now (#732).
    for (const auto &entry : watchdogs.too_old) {
        LOG_INFO("[Runtime] preflight: " << entry << " has ACTUATE functions, but its watchdog reading is older than "
                                         << health::kWatchdogReadingMaxAgeMs
                                         << " ms or its age is unreadable; whether it is armed was not checked");
    }
    // Polling feeds those watchdogs once the runtime runs (#599).
    for (const auto &line :
         health::watchdog_timeouts_under_poll_margin(provider_registry_, config_.polling.interval_ms)) {
        LOG_WARN("[Runtime] " << line);
    }
    refresh_poll_gap_limits(read_health());
    return true;
}

void Runtime::refresh_poll_gap_limits(const HealthRead &read) {
    // While it runs, what a watchdog sees is the gap between two reads of its
    // device, which a slow call or read stretches past the interval (#831).
    // Three quarters of the timeout leaves #599's margin quiet: a 5000 ms
    // board polled every 2500 ms warns from 3750 ms.
    std::map<std::string, std::chrono::milliseconds> gap_limits;
    for (const auto &[provider_id, timeout_ms] : health::shortest_watchdog_timeouts(*read.inventory, read.reports)) {
        gap_limits.emplace(provider_id, std::chrono::milliseconds(timeout_ms * 3 / 4));
    }
    // A provider whose health was not read keeps the limit it had (#1234).
    for (const auto &[provider_id, why] : read.unreadable) {
        if (const auto known = poll_gap_limits_.find(provider_id); known != poll_gap_limits_.end()) {
            gap_limits.insert(*known);
        }
    }
    poll_gap_limits_ = gap_limits;
    state_cache_->set_poll_gap_limits(std::move(gap_limits));
}

Runtime::HealthRead Runtime::read_health(const std::string &restarted) const {
    HealthRead read{registry_->inventory(), {}, {}};
    health::HealthReports::Sessions others;
    for (const auto &[provider_id, published] : read.inventory->providers()) {
        const auto &provider = published.session;
        if (provider == nullptr) {
            continue;
        }
        if (!provider->is_available()) {
            read.unreadable[provider_id] = "the provider is unavailable";
            continue;
        }
        if (!restarted.empty() && provider_id != restarted) {
            others.emplace(provider_id, provider);
            continue;
        }
        if (auto health = provider->health(std::nullopt)) {
            read.reports.emplace(provider_id, std::move(health.value()));
        } else {
            // Not last_error(): after a restart another exchange can have set it
            // since (#950).
            read.unreadable[provider_id] = "get_health failed";
        }
    }
    auto answers = health_reports_->ask(others);
    for (const auto &[provider_id, session] : others) {
        if (!answers.contains(provider_id)) {
            read.unreadable[provider_id] = "no health report in time";
        }
    }
    read.reports.merge(answers);
    return read;
}

control::AbsentDevices Runtime::devices_reported_missing(const HealthRead &read) {
    control::AbsentDevices absent;
    for (const auto &[provider_id, report] : read.reports) {
        for (const auto &device : report.devices) {
            if (device.state != provider::DeviceState::Unreachable ||
                read.inventory->find_device(provider_id, device.device_id) != nullptr) {
                continue;
            }
            absent[provider_id + "/" + device.device_id] =
                device.message.empty() ? "reported unreachable by its provider" : device.message;
        }
    }
    return absent;
}

#if ANOLIS_ENABLE_AUTOMATION
automation::DefinitionCheck Runtime::check_automation_definition() const {
    return check_definition_uses(declared_uses_);
}

automation::DefinitionCheck Runtime::check_definition_uses(const std::vector<automation::DeclaredUse> &uses) const {
    // The reports first: one read under a later generation than the inventory
    // below would only make a missing device read as unverified.
    automation::MissingReports missing;
    {
        std::lock_guard<std::mutex> lock(missing_reports_mutex_);
        missing = missing_reports_;
    }
    return automation::check_definition(*registry_->inventory(), *call_router_, uses, missing);
}

void Runtime::preflight_automation_definition(const std::string &provider_id) const {
    std::vector<automation::DeclaredUse> uses = declared_uses_;
    if (!provider_id.empty()) {
        std::erase_if(uses, [&](const auto &use) {
            return !use.device_handle || !use.device_handle->starts_with(provider_id + "/");
        });
    }
    if (uses.empty()) {
        return;
    }

    const auto check = check_definition_uses(uses);
    const auto joined = [](const std::vector<std::string> &parts) {
        std::string out;
        for (const auto &part : parts) {
            out += (out.empty() ? "" : ", ") + part;
        }
        return out;
    };
    using Cause = automation::DefinitionFinding::Cause;
    for (const auto &finding : check.findings) {
        const std::string line = "[Runtime] preflight: automation.behavior_tree: " + finding.device_handle +
                                 (finding.function ? "/" + *finding.function : "") +
                                 (finding.signal_id ? "/" + *finding.signal_id : "") + ": " + finding.message + " (" +
                                 joined(finding.where) + ")";
        if (finding.cause == Cause::DeviceAbsent || finding.cause == Cause::DeviceUnverified ||
            finding.cause == Cause::SignalNotPolled) {
            LOG_WARN(line);
        } else {
            LOG_ERROR(line);
        }
    }
    LOG_INFO("[Runtime] preflight: automation.behavior_tree: checked "
             << check.checked.calls << " call(s), the arguments of " << check.checked.call_arguments << ", and "
             << check.checked.signals << " signal read(s) against the devices; not checked: "
             << (check.unchecked.empty() ? "nothing" : joined(check.unchecked)));
}
#endif

std::vector<std::string> Runtime::preflight_min_rates(const std::string &provider_id, const HealthRead *given) const {
    std::vector<MinRateConfig> min_rates = config_.polling.min_rates;
    if (!provider_id.empty()) {
        std::erase_if(min_rates, [&](const auto &rate) { return !rate.device_handle.starts_with(provider_id + "/"); });
    }
    auto [unsampled, unregistered] = find_unsampled_min_rates(min_rates, registry_->get_all_devices());
    if (!unregistered.empty()) {
        // A device its provider reports missing is a machine fault, not a wrong
        // config, and the runtime starts without it (#461).
        const HealthRead read = given != nullptr ? *given : read_health();
        const control::AbsentDevices absent = devices_reported_missing(read);
        for (const auto &rate : unregistered) {
            const std::string provider = rate.device_handle.substr(0, rate.device_handle.find('/'));
            if (const auto found = absent.find(rate.device_handle); found != absent.end()) {
                LOG_WARN("[Runtime] preflight: polling.min_rates: " << rate.device_handle << "/" << rate.signal_id
                                                                    << " is not sampled, its device is missing ("
                                                                    << found->second << ")");
            } else if (const auto down = read.unreadable.find(provider); down != read.unreadable.end()) {
                // Still refused: a misspelt device id would otherwise pass.
                unsampled.push_back(std::format(
                    "no registered device '{}', and {}'s health could not be read ({}), so whether it is missing "
                    "is unknown",
                    rate.device_handle, provider, down->second));
            } else {
                unsampled.push_back(std::format("no registered device '{}'", rate.device_handle));
            }
        }
    }
    for (const auto &line : unsampled) {
        LOG_ERROR("[Runtime] preflight: polling.min_rates: " << line);
    }
    return unsampled;
}

std::vector<std::string> Runtime::preflight_declared_calls(const HealthRead &read) {
    // Every call the config declares is dispatched at a moment when nobody is
    // watching a terminal: a mode transition, or an operator pulling the e-stop.
    // A call that cannot resolve or type-check stays invisible until then. This
    // dry-runs each one against the live registry, now that providers have
    // reported their capabilities.
    //
    // `--check-config` deliberately cannot do this: it exits before any provider
    // starts, so no ArgSpec exists to validate against.
    //
    // WHAT THIS DOES NOT CHECK. `validate_call` resolves the device and function
    // and validates argument types and ranges. It performs NO runtime gating --
    // IDLE/AUTO mode gating and the e-stop actuation latch all live in
    // `execute_call`. So a call can pass here and still be refused when it fires:
    // notably an `after_transition` hook into IDLE (blocked by the IDLE gate) or
    // a `*->FAULT` hook during an e-stop whose ladder plans a rung (refused by
    // the latch, deliberately -- see safe_state.cpp). Passing preflight means
    // "dispatchable", not "will run".
    //
    // Reports, and refuses only one kind. A machine whose safe state is partly
    // undispatchable is still far better up than down, and the operator needs
    // the runtime alive to fix it: the loud ERROR is the point. The exception is
    // an argument whose type does not match the function's (a quoted "0" for an
    // int64 argument, say) in a call the plan will make. That is wrong in the
    // config, not in the inventory, and the caller refuses startup on it; the
    // list returned names each one.
    std::vector<std::string> type_mismatches;
    if (call_router_ == nullptr) {
        return type_mismatches;
    }

    size_t checked = 0;
    size_t failed = 0;
    size_t absent_calls = 0;
    // A call to a device its provider reports missing is expected not to
    // dispatch until the device comes up: a warning, not an error (#461).
    const auto &unreadable = read.unreadable;
    const auto &inventory = read.inventory;
    const control::AbsentDevices absent = devices_reported_missing(read);
#if ANOLIS_ENABLE_AUTOMATION
    {
        std::lock_guard<std::mutex> lock(missing_reports_mutex_);
        for (const auto &[provider_id, published] : inventory->providers()) {
            auto &report = missing_reports_[provider_id];
            // What this start of the provider said stands: a later read finds one
            // that has died since unreadable. Only a failed read is replaced.
            if (report.generation == published.generation && report.unreadable.empty()) {
                continue;
            }
            const auto down = unreadable.find(provider_id);
            report = {published.generation, {}, down == unreadable.end() ? std::string() : down->second};
            for (const auto &[handle, why] : absent) {
                if (handle.starts_with(provider_id + "/")) {
                    report.absent.emplace(handle, why);
                }
            }
        }
    }
#endif

    // What `POST /v0/estop` would do. Declared hooks are the whole plan, so a
    // broken setpoint beside them is worth a warning but is not the emergency
    // an ERROR implies. Without hooks every setpoint is part of the plan: one
    // that does not dispatch leaves its output to its zero, or undriven (#640).
    const control::SafeStatePlan plan = control::plan_safe_state(*registry_, *call_router_, config_.safety);
    const std::string active_rung = control::safe_state_kind_to_string(plan.kind);
    const bool hooks_plan = plan.kind == control::SafeStateKind::Hooks;

    // `unused` says why an inactive call is not part of any plan.
    const auto check = [&](const std::string &where, bool active, const ModeTransitionCallConfig &call,
                           const char *unused) {
        control::CallRequest request;
        request.device_handle = call.device_handle;
        request.function_id = call.function_id;
        request.function_name = call.function_name;
        // `validate_call` reads neither flag; left at their defaults rather than
        // set to values that would imply this dry run models real gating.

        for (const auto &[name, value] : call.args) {
            request.args[name] = automation::parameter_to_value(value);
        }

        ++checked;
        std::string err;
        auto argument_fault = control::CallRouter::ArgumentFault::None;
        if (call_router_->validate_call(request, err, argument_fault)) {
            return;
        }

        const std::string target =
            call.function_name.empty() ? ("#" + std::to_string(call.function_id)) : call.function_name;
        if (const auto it = absent.find(call.device_handle); it != absent.end()) {
            LOG_WARN("[Runtime] " << where << " " << call.device_handle << "/" << target
                                  << " absent at startup: " << it->second);
            ++absent_calls;
            return;
        }
        // A device the inventory lacks on a provider whose health could not be
        // read may well be missing, as after a restart while it is down (#995).
        const auto slash = call.device_handle.find('/');
        const std::string provider = call.device_handle.substr(0, slash);
        const std::string device = slash == std::string::npos ? std::string() : call.device_handle.substr(slash + 1);
        if (const auto down = unreadable.find(provider);
            down != unreadable.end() && !registry_->get_device_copy(provider, device).has_value()) {
            LOG_WARN("[Runtime] " << where << " " << call.device_handle << "/" << target << " unknown: " << provider
                                  << "'s health could not be read (" << down->second
                                  << "), so whether that device is missing or misspelt is unknown");
            ++absent_calls;
            return;
        }
        // Only a call the plan will make refuses startup: an unused setpoint
        // is warned about below, as any other fault in it is (review of #896).
        if (argument_fault != control::CallRouter::ArgumentFault::None && active) {
            ++failed;
            const std::string line = where + " " + call.device_handle + "/" + target + " - " + err;
            // Quoting is the usual cause of a wrong type, but not of a value the
            // type cannot hold (#927).
            if (argument_fault == control::CallRouter::ArgumentFault::TypeMismatch) {
                LOG_ERROR("[Runtime] " << line
                                       << ". Write the value as the function's type (a quoted value is a string).");
            } else {
                LOG_ERROR("[Runtime] " << line << ". The value is outside what the argument's type can hold.");
            }
            type_mismatches.push_back(line);
            return;
        }
        if (active) {
            ++failed;
            LOG_ERROR("[Runtime] " << where << " cannot be dispatched: " << call.device_handle << "/" << target << " - "
                                   << err);
        } else {
            LOG_WARN("[Runtime] " << where << " cannot be dispatched: " << call.device_handle << "/" << target << " - "
                                  << err << " (unused: " << unused << ")");
        }
    };

    for (const auto &call : config_.safety.safe_state.hooks) {
        check("safety.safe_state.hooks", hooks_plan, call, "safety.safe_state.setpoints are the e-stop's whole plan");
    }
    for (const auto &call : config_.safety.safe_state.setpoints) {
        check("safety.safe_state.setpoints", !hooks_plan, call, "safety.safe_state.hooks are the e-stop's whole plan");
    }

    // Mode-transition hooks only ever fire on an automation machine. With
    // automation off they are checked as unused, so a broken one is still
    // reported, never refused (review of #912).
    const bool automation_on = config_.automation.enabled;
    const auto check_group = [&](const std::vector<ModeTransitionHookConfig> &hooks, const char *group) {
        for (const auto &hook : hooks) {
            const std::string where = std::string("automation.mode_transition_hooks.") + group + " (" +
                                      (hook.from.empty() ? "*" : hook.from) + "->" + (hook.to.empty() ? "*" : hook.to) +
                                      ")";
            for (const auto &call : hook.calls) {
                check(where, automation_on, call, "automation is disabled, so mode transitions never run");
            }
        }
    };
    check_group(config_.automation.mode_transition_hooks.before_transition, "before_transition");
    check_group(config_.automation.mode_transition_hooks.after_transition, "after_transition");

    if (automation_on) {
        // The refuse-hookless gate admits AUTO on a hook's from/to filters, so
        // one AUTO->FAULT hook satisfies it for every output, driven or not
        // (#246). Name the ones it leaves alone. A warning, not a refusal: an
        // output can be left alone on purpose.
        for (const auto &function : fault_hook_uncovered_functions(*registry_, *call_router_, config_.automation)) {
            LOG_WARN("[Runtime] preflight: no dispatchable AUTO->FAULT hook call drives "
                     << function << "; a fault in AUTO leaves it as it was");
        }
    }

    if (automation_on && plan.drives_no_output()) {
        // The hooks are the stop's plan then, whatever their `from` (#1195).
        for (const auto &function : contradicting_fault_hooks(*inventory, config_.automation)) {
            LOG_WARN("[Runtime] preflight: two -> FAULT hooks with a different 'from' call "
                     << function
                     << " with different arguments; POST /v0/estop can make the calls of both. If they are for the "
                        "same output, the last one decides");
        }
    }

    if (automation_on && !plan.drives_no_output()) {
        for (const auto &difference :
             safe_state_controller_->hooks_unlike_safe_state(config_.automation.mode_transition_hooks)) {
            LOG_WARN("[Runtime] preflight: a -> FAULT hook and safety.safe_state call "
                     << difference
                     << "; POST /v0/estop makes the calls of both. If they are for the same output, "
                        "safety.safe_state decides");
        }
    }

    // Stated unconditionally: "no software safe state" and "preflight did not run"
    // are otherwise indistinguishable, and the first is the one worth knowing.
    // Zero calls are derived from the live registry rather than declared; the
    // plan has already dry-run them, and any output it cannot drive is named.
    LOG_INFO("[Runtime] preflight: e-stop plan '" << active_rung << "'");
    if (!hooks_plan && plan.kind != control::SafeStateKind::None && !plan.uncovered.empty()) {
        std::string names;
        for (const auto &function : plan.uncovered) {
            names += (names.empty() ? "" : ", ") + function;
        }
        const char *reporters = config_.safety.on_startup == StartupOutputs::SafeState
                                    ? "POST /v0/estop and safety.on_startup report"
                                    : "POST /v0/estop reports";
        LOG_ERROR("[Runtime] preflight: safety.safe_state leaves "
                  << plan.uncovered.size() << " of " << plan.actuating_functions << " actuating function(s) undriven; "
                  << reporters << " them as not driven: " << names);
    }
    if (plan.kind == control::SafeStateKind::None) {
        // The sharp case (#251): the machine DOES declare a fault safe-state --
        // it had to, or the refuse-hookless gate would not have permitted AUTO --
        // but declared it in the section the e-stop does not read. With no rung
        // the e-stop lets its FAULT entry run those hooks, but the runtime cannot
        // know they make this machine safe, so it reports
        // safe_state_achieved=false. Say that, not just "nothing is declared".
        if (config_.automation.enabled && has_fault_safe_state_hook(config_.automation)) {
            LOG_WARN(
                "[Runtime] preflight: this machine declares '-> FAULT' mode-transition hooks but no "
                "safety.safe_state. POST /v0/estop reads only safety.safe_state, so its ladder will drive NOTHING; "
                "it makes only the calls of the '-> FAULT' hooks, and reports safe_state_achieved=false. Declare "
                "safety.safe_state to give the e-stop a safe state of its own.");
        } else {
            LOG_WARN(
                "[Runtime] preflight: no software safe-state is declared; POST /v0/estop will latch without driving "
                "outputs");
        }
    }

    if (failed > 0) {
        LOG_ERROR("[Runtime] " << failed << " of " << checked
                               << " declared call(s) could not be dispatched against the device inventory as it "
                                  "stands now. None of them can be dispatched as declared.");
    } else if (absent_calls > 0 && absent_calls == checked) {
        LOG_WARN("[Runtime] preflight: " << absent_calls << " of " << checked
                                         << " declared call(s) target devices absent or unknown");
    } else if (absent_calls > 0) {
        LOG_WARN("[Runtime] preflight: " << absent_calls << " of " << checked
                                         << " declared call(s) target devices absent or unknown; the rest are "
                                            "dispatchable against the current inventory");
    } else if (checked > 0) {
        // Deliberately a snapshot, not a guarantee: a provider restart can
        // republish a different inventory (see restart_provider) and invalidate
        // every statement made here.
        LOG_INFO("[Runtime] preflight: all " << checked
                                             << " declared call(s) dispatchable against the current inventory");
    }
    return type_mismatches;
}

bool Runtime::init_automation(std::string &error) {
#if ANOLIS_ENABLE_AUTOMATION
    // Create ModeManager and wire to CallRouter if automation enabled
    if (config_.automation.enabled) {
        mode_manager_ = std::make_unique<automation::ModeManager>(automation::RuntimeMode::IDLE);

        std::string policy_str =
            (config_.automation.manual_gating_policy == GatingPolicy::BLOCK) ? "BLOCK" : "OVERRIDE";
        call_router_->set_mode_manager(mode_manager_.get(), policy_str);

        // Refuse-hookless (D6): if automation is enabled with actuating outputs
        // but no safe-state mode_transition_hooks, veto any transition INTO AUTO
        // so autonomous actuation cannot start without a declared safe-state
        // path. Enforced at set_mode (the single choke point into AUTO) and
        // re-evaluated against the live registry, so it holds for the process
        // lifetime and across provider restarts. Manual control and /v0/estop
        // stay available; the veto never blocks FAULT (mode_manager honors that).
        const auto startup_gate =
            evaluate_hookless_auto_gate(*registry_, *call_router_, config_.automation, config_.safety);
        if (startup_gate.refused) {
            LOG_ERROR("[Runtime] " << startup_gate.message);
            LOG_ERROR(
                "[Runtime] AUTO is refused until safe-state hooks are declared; "
                "manual control and /v0/estop remain available.");
        }
        // Checked before the transition's hooks run, and again under the mode
        // lock as AUTO is written, so a provider restart that commits a hookless
        // inventory meanwhile cannot slip in between (#239).
        install_hookless_auto_gate(*mode_manager_, *registry_, *call_router_, config_.automation, config_.safety);
        // A software stop's latch holds until a deliberate clear, so AUTO waits
        // for it too (#481).
        install_estop_auto_gate(*mode_manager_, *safe_state_controller_);
        install_stale_request_gate(*mode_manager_, *safe_state_controller_);
        // AUTO waits for a returning device's safe-state re-assert (D9).
        install_device_loss_auto_gate(*mode_manager_, *device_loss_book_);
    }

    // Create and initialize ParameterManager BEFORE HTTP server
    if (config_.automation.enabled) {
        LOG_INFO("[Runtime] Creating parameter manager");
        parameter_manager_ = std::make_unique<automation::ParameterManager>();

        // Load parameters from config. A parameter that cannot be defined fails
        // startup: running without it leaves every tree node that reads it
        // failing in AUTO (#567). validate_config applies the same checks, so
        // a config from load_config never gets here.
        for (const auto &param_config : config_.automation.parameters) {
            if (!parameter_manager_->define(param_config.name, param_config.type, param_config.default_value,
                                            param_config.min, param_config.max,
                                            param_config.allowed_values_constraint())) {
                error = std::format("Failed to define automation parameter '{}'", param_config.name);
                return false;
            }
            // Operator changes are not persisted (#273), so a value set before
            // a restart is back at its default here. Say so where it shows.
            LOG_INFO("[Runtime] Parameter '" << param_config.name << "' at config default "
                                             << automation::parameter_value_to_string(param_config.default_value));
        }

        LOG_INFO("[Runtime] Parameter manager initialized with " << parameter_manager_->parameter_count()
                                                                 << " parameters");
    }

    // Re-arm device-loss latches on the deliberate MANUAL -> AUTO transition
    // (#285). Registered as an AFTER-change callback, not a before-change one: a
    // vetoed transition must not clear the latch. Registered BEFORE the
    // after-transition hooks below, which do provider I/O: ModeManager commits
    // the mode before running these callbacks and the tree ticks on the
    // committed mode, so every callback ahead of this one widens the window in
    // which the tree is refused for a device the operator just re-armed.
    if (mode_manager_ != nullptr) {
        mode_manager_->on_mode_change([this](automation::RuntimeMode prev, automation::RuntimeMode next) {
            if (prev != automation::RuntimeMode::MANUAL || next != automation::RuntimeMode::AUTO) {
                return;
            }
            const auto released = device_loss_book_->rearm();
            for (const auto &handle : released) {
                LOG_WARN("[Runtime] re-armed " << handle << " for automation (MANUAL -> AUTO)");
            }
            // One whose re-assert came due between the commit and here stays
            // latched until the operator enters AUTO again (D9).
            for (const auto &handle : device_loss_book_->latched()) {
                if (device_loss_book_->is_transport_lost(handle)) {
                    LOG_WARN("[Runtime] " << handle << " stays latched: still unreachable at MANUAL -> AUTO");
                } else {
                    LOG_WARN("[Runtime] " << handle
                                          << " stays latched: its safe state was being re-asserted at MANUAL -> "
                                             "AUTO; enter AUTO again once it has finished");
                }
            }
            if (!released.empty()) {
                LOG_INFO("[Runtime] " << released.size()
                                      << " device loss latch(es) released by operator re-entry into AUTO");
            }
        });
    }

    // Register transition hooks when configured.
    if (mode_manager_ != nullptr) {
        const auto before_hooks = config_.automation.mode_transition_hooks.before_transition;
        const auto after_hooks = config_.automation.mode_transition_hooks.after_transition;

        if (!before_hooks.empty()) {
            mode_manager_->on_before_mode_change([this, before_hooks](automation::RuntimeMode prev,
                                                                      automation::RuntimeMode next,
                                                                      std::string &hook_error) {
                if (safe_state_controller_->entering_fault_on_this_thread()) {
                    return true;  // the stop has seen to these calls itself (#1195, #1198)
                }
                // The others' hooks wait for a provider that does not answer once (#986).
                const auto making_safe = provider_turns_.make_safe();
                std::size_t held = 0;
                for (const auto &hook : before_hooks) {
                    if (!automation::mode_filter_matches(hook.from, prev) ||
                        !automation::mode_filter_matches(hook.to, next)) {
                        continue;
                    }

                    for (const auto &call : hook.calls) {
                        const auto request = mode_hook_request(hook, call, prev, next, *mode_manager_);
                        // The latch holds a FAULT entry's actuating hooks on
                        // purpose: the stop drives the outputs, with its ladder
                        // and with these calls (#251, #1195, #1198). Not made, so
                        // not reported as failures (#648).
                        if (request.fault_entry_hook && call_router_->latch_refuses(request)) {
                            ++held;
                            note_held_hook(call);
                            continue;
                        }
                        // A hook on an entry to FAULT makes outputs safe, so it
                        // is sent once more if its provider was published again
                        // while it waited and nothing of it was written (#1131).
                        const auto result = call_router_->execute_making_safe(request, provider_registry_);
                        if (!result.success) {
                            note_failed_hook(call, result);
                            std::stringstream hook_msg;
                            hook_msg << "Before-transition hook failed (" << automation::mode_to_string(prev) << " -> "
                                     << automation::mode_to_string(next) << "): " << call.device_handle << " "
                                     << (call.function_name.empty() ? std::to_string(call.function_id)
                                                                    : call.function_name)
                                     << " - " << result.error_message;
                            // FAULT cannot be vetoed (ModeManager commits it
                            // anyway), so returning here would only drop the
                            // safe-state calls after this one (#542).
                            if (next == automation::RuntimeMode::FAULT) {
                                LOG_ERROR("[Runtime] " << hook_msg.str());
                                continue;
                            }
                            if (hook.fail_on_error) {
                                hook_error = hook_msg.str();
                                return false;
                            }
                            LOG_WARN("[Runtime] " << hook_msg.str());
                        } else {
                            // Safe-state hooks are load-bearing during operator sessions:
                            // success must leave evidence, not just failures (#188).
                            LOG_INFO(
                                "[Runtime] Before-transition hook ("
                                << automation::mode_to_string(prev) << " -> " << automation::mode_to_string(next)
                                << "): " << call.device_handle << " "
                                << (call.function_name.empty() ? std::to_string(call.function_id) : call.function_name)
                                << " OK");
                        }
                    }
                }
                log_held_fault_hooks("before-transition", held, prev, next);
                return true;
            });
        }

        if (!after_hooks.empty()) {
            mode_manager_->on_mode_change([this, after_hooks](automation::RuntimeMode prev,
                                                              automation::RuntimeMode next) {
                if (safe_state_controller_->entering_fault_on_this_thread()) {
                    return;  // as above
                }
                // The others' hooks wait for a provider that does not answer once (#986).
                const auto making_safe = provider_turns_.make_safe();
                std::size_t held = 0;
                for (const auto &hook : after_hooks) {
                    if (!automation::mode_filter_matches(hook.from, prev) ||
                        !automation::mode_filter_matches(hook.to, next)) {
                        continue;
                    }

                    for (const auto &call : hook.calls) {
                        const auto request = mode_hook_request(hook, call, prev, next, *mode_manager_);
                        if (request.fault_entry_hook && call_router_->latch_refuses(request)) {
                            ++held;
                            note_held_hook(call);
                            continue;
                        }
                        // A hook on an entry to FAULT makes outputs safe, so it
                        // is sent once more if its provider was published again
                        // while it waited and nothing of it was written (#1131).
                        const auto result = call_router_->execute_making_safe(request, provider_registry_);
                        if (!result.success) {
                            note_failed_hook(call, result);
                            std::stringstream hook_msg;
                            hook_msg << "After-transition hook failed (" << automation::mode_to_string(prev) << " -> "
                                     << automation::mode_to_string(next) << "): " << call.device_handle << " "
                                     << (call.function_name.empty() ? std::to_string(call.function_id)
                                                                    : call.function_name)
                                     << " - " << result.error_message;
                            if (hook.fail_on_error) {
                                LOG_ERROR("[Runtime] " << hook_msg.str());
                            } else {
                                LOG_WARN("[Runtime] " << hook_msg.str());
                            }
                        } else {
                            LOG_INFO(
                                "[Runtime] After-transition hook ("
                                << automation::mode_to_string(prev) << " -> " << automation::mode_to_string(next)
                                << "): " << call.device_handle << " "
                                << (call.function_name.empty() ? std::to_string(call.function_id) : call.function_name)
                                << " OK");
                        }
                    }
                }
                log_held_fault_hooks("after-transition", held, prev, next);
            });
        }
    }

    // Register mode change callback to emit telemetry events (only if automation enabled)
    if (mode_manager_) {
        mode_manager_->on_mode_change([this](automation::RuntimeMode prev, automation::RuntimeMode next) {
            if (event_emitter_) {
                events::ModeChangeEvent event;
                event.event_id = event_emitter_->next_event_id();
                event.previous_mode = automation::mode_to_string(prev);
                event.new_mode = automation::mode_to_string(next);
                event.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count();

                event_emitter_->emit(event);
                LOG_INFO("[Runtime] Mode change event emitted: " << event.previous_mode << " -> " << event.new_mode);
            }
            // The change is queued for the open run's event stream already. Three
            // threads must not wait for the disk: the tick (#282), the main loop,
            // and a software stop, whose end the next stop and a clear wait for
            // (#910). Any other has it on disk before set_mode returns.
            const bool must_not_wait = std::this_thread::get_id() == main_loop_thread_.load() ||
                                       safe_state_controller_->entering_fault_on_this_thread() ||
                                       (bt_runtime_ != nullptr && bt_runtime_->on_tick_thread());
            if (run_journal_ && !must_not_wait) {
                run_journal_->write_queued();
            }
        });
        // Fold the mode change into the open run's event stream (if any), as it
        // commits: the callback above runs after the after-hooks, so an earlier
        // change could be recorded after a later FAULT. A tick exception's fault
        // is queued before its FAULT transition starts, so it stays ahead of it.
        mode_manager_->on_commit([this](automation::RuntimeMode prev, automation::RuntimeMode next) {
            if (run_journal_) {
                run_journal_->record_mode_change(automation::mode_to_string(prev), automation::mode_to_string(next));
            }
        });
    }

    // Register callback to emit parameter change events (if parameter manager exists)
    if (parameter_manager_) {
        parameter_manager_->on_parameter_change([this](const std::string &name,
                                                       const automation::ParameterValue &old_value,
                                                       const automation::ParameterValue &new_value) {
            if (event_emitter_) {
                events::ParameterChangeEvent event;
                event.event_id = event_emitter_->next_event_id();
                event.parameter_name = name;
                event.old_value_str = automation::parameter_value_to_string(old_value);
                event.new_value_str = automation::parameter_value_to_string(new_value);
                event.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count();

                event_emitter_->emit(event);
                LOG_INFO("[Runtime] Parameter '" << name << "' changed: " << event.old_value_str << " -> "
                                                 << event.new_value_str);
            }
            // Fold the parameter change into the open run's event stream (if any).
            if (run_journal_) {
                if (auto open_id = run_journal_->open_run_id()) {
                    run_journal_->append_event(
                        *open_id, runs::RunEventCategory::ParameterChange, name,
                        nlohmann::json{{"parameter_name", name},
                                       {"old_value", automation::parameter_value_to_string(old_value)},
                                       {"new_value", automation::parameter_value_to_string(new_value)}},
                        0);
                }
            }
        });
    }

    // Create and initialize BTRuntime if enabled
    if (config_.automation.enabled) {
        LOG_INFO("[Runtime] Creating BT runtime");
        bt_runtime_ =
            std::make_unique<automation::BTRuntime>(*state_cache_, *call_router_, provider_registry_, *mode_manager_,
                                                    parameter_manager_.get()  // Pass parameter manager
            );

        // Set event emitter for error notifications
        if (event_emitter_) {
            bt_runtime_->set_event_emitter(event_emitter_);
        }

        bt_runtime_->set_progress(provider_turns_.tick_progress());
        bt_runtime_->set_stop_on_terminal(config_.automation.on_terminal == OnTerminal::STOP);
        bt_runtime_->set_max_consecutive_call_failures(config_.automation.max_consecutive_call_failures);

        if (!bt_runtime_->load_tree(config_.automation.behavior_tree)) {
            error = "Failed to load behavior tree: " + config_.automation.behavior_tree;
            return false;
        }
        // The file is read again here, after providers have started; check
        // the tree that runs, not only the one checked before them (#808).
        const auto against = bt_runtime_->check_against_config(declared_provider_ids(config_));
        if (!against.refusals.empty()) {
            error = "automation.behavior_tree: " + join_refusals(against.refusals);
            return false;
        }

        LOG_INFO("[Runtime] Behavior tree loaded: " << config_.automation.behavior_tree);
        declared_uses_ = bt_runtime_->declared_uses();
    } else {
        LOG_INFO("[Runtime] Automation disabled in config");
    }

    // The e-stop controller drives FAULT on automation machines, with or without
    // the HTTP server. Without automation there is no mode manager, so it stays
    // latch + ladder only.
    safe_state_controller_->set_mode_manager(mode_manager_.get());
    safe_state_controller_->set_transition_hooks(&config_.automation.mode_transition_hooks);
    // A stop status that held at startup was read before the ModeManager
    // existed, so that hold latched without FAULT. Enter it now (#547).
    if (mode_manager_ && stop_chain_ && stop_chain_->configured() && stop_chain_->holds()) {
        const auto snapshot = stop_chain_->snapshot();
        const std::string state = control::stop_chain_state_to_string(snapshot.state);
        safe_state_controller_->hold("emergency stop " + state + ": " + snapshot.reason);
    }

    preflight_automation_definition();
    return true;
#else
    (void)error;
    if (config_.automation.enabled) {
        LOG_WARN("[Runtime] Automation configured but disabled at build time (ANOLIS_ENABLE_AUTOMATION=OFF)");
    } else {
        LOG_INFO("[Runtime] Automation disabled in config");
    }
    return true;
#endif
}

bool Runtime::init_http(std::string &error) {
    // Create and start HTTP server if enabled
    if (config_.http.enabled) {
        LOG_INFO("[Runtime] Creating HTTP server");
        http::HttpServerDependencies dependencies(*registry_, *state_cache_, *call_router_, provider_registry_);
        dependencies.supervisor = supervisor_.get();          // optional: supervision snapshots
        dependencies.event_emitter = event_emitter_;          // optional: SSE emitter
        dependencies.telemetry_sink = telemetry_sink_.get();  // optional: telemetry health surface
        dependencies.run_journal = run_journal_.get();        // optional: run registry
        dependencies.run_journal_unavailable = run_journal_unavailable_;
#if ANOLIS_ENABLE_AUTOMATION
        dependencies.mode_manager = mode_manager_.get();            // optional: automation mode
        dependencies.parameter_manager = parameter_manager_.get();  // optional: runtime parameters
        dependencies.bt_runtime = bt_runtime_.get();                // optional: automation runtime
        dependencies.definition_check = [this] { return check_automation_definition(); };
#endif
        // Expose the e-stop controller to the HTTP surface (POST /v0/estop and
        // the status snapshot) regardless of automation.
        dependencies.safe_state = safe_state_controller_.get();
        // Latched devices are reported on GET /v0/runtime/status (#285).
        dependencies.device_loss_latch = device_loss_book_.get();
        dependencies.stop_chain = stop_chain_.get();
        if (config_.automation.enabled) {
            // Worked out once per published inventory, not per request (#1131).
            auto kept = std::make_shared<registry::KeptPerInventory<std::vector<std::string>>>(
                "fault_hook_coverage",
                [this](const registry::Inventory &inventory) {
                    return fault_hook_uncovered_functions(inventory, *call_router_, config_.automation);
                },
                [](const std::vector<std::string> &functions) {
                    std::string out;
                    for (const auto &function : functions) {
                        out += function + ",";
                    }
                    return out;
                });
            dependencies.fault_uncovered_functions = [this, kept] { return *kept->get(registry_->inventory()); };
        }
        // Device-liveness staleness thresholds (#220): derived from the poll
        // cadence + device count unless explicitly overridden.
        dependencies.staleness_policy = {config_.polling.interval_ms, config_.health.staleness.warn_after_ms,
                                         config_.health.staleness.stale_after_ms};
        dependencies.staleness_policy.excluded_signals = config_.health.excluded_signals;
        dependencies.health_reports = health_reports_.get();
        http_server_ =
            std::make_unique<http::HttpServer>(config_.http, config_.polling.interval_ms, std::move(dependencies));

        std::string http_error;
        if (!http_server_->start(http_error)) {
            error = "HTTP server failed to start: " + http_error;
            return false;
        }
        LOG_INFO("[Runtime] HTTP server started on " << config_.http.bind << ":" << config_.http.port);
    } else {
        LOG_INFO("[Runtime] HTTP server disabled in config");
    }
    return true;
}

bool Runtime::init_telemetry(std::string & /*error*/) {
    // Start telemetry sink if enabled
    if (config_.telemetry.enabled) {
        LOG_INFO("[Runtime] Creating telemetry sink");

        telemetry::InfluxConfig influx_config;
        influx_config.enabled = true;
        influx_config.url = config_.telemetry.influx_url;
        influx_config.org = config_.telemetry.influx_org;
        influx_config.bucket = config_.telemetry.influx_bucket;
        influx_config.token = config_.telemetry.influx_token;
        influx_config.runtime_name = config_.runtime.name.empty() ? "default" : config_.runtime.name;
        influx_config.batch_size = config_.telemetry.batch_size;
        influx_config.flush_interval_ms = config_.telemetry.flush_interval_ms;
        influx_config.queue_size = config_.telemetry.queue_size;
        influx_config.max_retry_buffer_size = config_.telemetry.max_retry_buffer_size;

        telemetry_sink_ = std::make_unique<telemetry::InfluxSink>(influx_config);

        if (!telemetry_sink_->start(event_emitter_)) {
            LOG_WARN("[Runtime] Telemetry sink failed to start");
            // Don't fail runtime initialization - telemetry is optional
        } else {
            LOG_INFO("[Runtime] Telemetry sink started");

            // Health snapshot ingestion (#203) rides the running sink.
            if (config_.telemetry.health_interval_ms > 0) {
                health::StalenessPolicy health_policy{config_.polling.interval_ms,
                                                      config_.health.staleness.warn_after_ms,
                                                      config_.health.staleness.stale_after_ms};
                health_policy.excluded_signals = config_.health.excluded_signals;
                telemetry::HealthSnapshotTask::AutomationHealthSource automation_health;
#if ANOLIS_ENABLE_AUTOMATION
                if (bt_runtime_) {
                    automation_health = [engine =
                                             bt_runtime_.get()]() -> std::optional<telemetry::AutomationHealthRow> {
                        const auto view = engine->status();
                        if (!view.tick_lateness) {
                            return std::nullopt;
                        }
                        return telemetry::AutomationHealthRow{automation::to_string(view.status), *view.tick_lateness};
                    };
                }
#endif
                health_snapshot_task_ = std::make_unique<telemetry::HealthSnapshotTask>(
                    config_.telemetry.health_interval_ms, influx_config.runtime_name, provider_registry_, *state_cache_,
                    supervisor_.get(), *telemetry_sink_, *health_reports_, std::move(health_policy),
                    std::move(automation_health));
                health_snapshot_task_->start();
            }
        }
    } else {
        LOG_INFO("[Runtime] Telemetry disabled in config");
    }
    return true;
}

bool Runtime::init_runs(std::string & /*error*/) {
    const std::string data_dir = config_.runtime.data_dir.empty() ? "anolis-data" : config_.runtime.data_dir;
    const std::string runtime_name = config_.runtime.name.empty() ? "default" : config_.runtime.name;

    if (store_missing_) {
        run_journal_unavailable_ = "the data store is not there: " + *store_missing_;
        return true;
    }
    run_journal_ = std::make_unique<runs::RunJournal>(data_dir, runtime_name, config_.polling.interval_ms);

    std::string runs_error;
    if (!run_journal_->initialize(runs_error)) {
        // Non-fatal: the runtime stays up without the run registry; /v0/runs then
        // reports UNAVAILABLE rather than blocking startup on a data-dir problem.
        LOG_WARN("[Runtime] Run registry unavailable: " << runs_error);
        run_journal_unavailable_ = runs_error;
        run_journal_.reset();
    } else {
        LOG_INFO("[Runtime] Run registry ready (data_dir=" << data_dir << ")");
#if ANOLIS_ENABLE_AUTOMATION
        // Wire engine faults into the journal here (init_runs runs after
        // init_automation, so the journal now exists). enqueue_fault is
        // non-blocking, so the tick thread never fsyncs.
        if (bt_runtime_) {
            runs::RunJournal *journal = run_journal_.get();
            bt_runtime_->set_fault_sink(
                [journal](const std::string &locus, const std::string &message, int64_t occurred_at_epoch_ms) {
                    journal->enqueue_fault(locus, message, static_cast<uint64_t>(occurred_at_epoch_ms));
                });
        }
#endif
    }
    return true;
}

void Runtime::run() {
    LOG_INFO("[Runtime] Starting main loop");
    running_ = true;
    main_loop_thread_ = std::this_thread::get_id();

    // start_polling() requires initialize() to have run first.
    // initialize() already primes one synchronous poll_once() snapshot.
    state_cache_->start_polling(provider_registry_);

    LOG_INFO("[Runtime] State cache polling active");

    // The loop below holds for an observed stop, and must not wait for the
    // disk while the latch is written (#910).
    safe_state_controller_->start_latch_writer();
    // Nor for the calls of that stop (#1197).
    if (stop_chain_ && stop_chain_->configured()) {
        safe_state_controller_->start_background_calls(
            [this](const std::string &handle) { return stop_chain_->in_scope(handle); },
            [this] { return stop_chain_->snapshot().state == control::StopChainState::InForce; });
    }

    // Start BT tick loop if automation enabled
#if ANOLIS_ENABLE_AUTOMATION
    if (bt_runtime_) {
        if (!bt_runtime_->start(config_.automation.tick_rate_hz)) {
            LOG_WARN("[Runtime] BT runtime failed to start");
        } else {
            LOG_INFO("[Runtime] BT runtime started (tick rate: " << config_.automation.tick_rate_hz << " Hz)");
        }
    }
#endif

    LOG_INFO("[Runtime] Press Ctrl+C to exit");

    // A restart runs on a worker thread, one at a time, so the stop chain,
    // the other providers and the shutdown signal are still seen every
    // iteration while it waits on a slow provider (#557). Its result is
    // collected here, and the supervisor is only updated from this loop.
    std::future<bool> restart;
    std::string restarting_id;
    bool restart_is_probe = false;
    const auto start_restart = [&](const std::string &id, const provider::ProviderConfig &provider_config, bool probe) {
        restarting_id = id;
        restart_is_probe = probe;
        restart = std::async(std::launch::async,
                             [this, id, &provider_config] { return restart_provider(id, provider_config); });
    };

    main_progress_.turned();
    start_heartbeats();

    // Main loop: polling, provider health monitoring, crash recovery
    while (running_) {
        main_progress_.turned();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        update_stop_chain();

        if (restart.valid() && restart.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const bool restarted = restart.get();
            if (restart_is_probe) {
                supervisor_->record_probe_result(restarting_id, restarted);
            } else if (restarted) {
                LOG_INFO("[Runtime] Provider restarted successfully: " << restarting_id);
            } else {
                LOG_ERROR("[Runtime] Failed to restart provider: " << restarting_id);
                // Don't mark crash detected - will retry on next iteration
            }
            restarting_id.clear();
        }

        // Check for shutdown signal
        if (anolis::runtime::SignalHandler::is_shutdown_requested()) {
            LOG_INFO("[Runtime] Signal received, stopping...");
            running_ = false;
            break;
        }

        // Check provider health and handle restarts
        for (const auto &provider_config : config_.providers) {
            const std::string &id = provider_config.id;
            auto provider = provider_registry_.get_provider(id);

            if (!provider) {
                continue;  // Provider not initialized (shouldn't happen)
            }
            if (id == restarting_id) {
                continue;  // its restart is still in flight
            }

            // Check if provider is available
            if (!provider->is_available()) {
                // Provider crashed or unavailable

                // Circuit open: no restarts from the budget, but one half-open
                // probe per interval (#326), so an outage that outlasts the
                // budget does not keep the provider down until a runtime restart.
                if (supervisor_->is_circuit_open(id)) {
                    if (!restart.valid() && supervisor_->should_probe(id)) {
                        LOG_INFO("[Runtime] Circuit open; probing provider: " << id);
                        start_restart(id, provider_config, true);
                    }
                    continue;
                }

                // The main loop runs every 100ms, so outage accounting is split
                // into "new crash observed" and "restart window open". That
                // prevents attempt_count from increasing on every loop while a
                // provider remains down.
                // Mark that we've detected this crash (only records once per crash)
                if (supervisor_->mark_crash_detected(id)) {
                    // This is a new crash - record it and schedule restart
                    if (!supervisor_->record_crash(id)) {
                        // Max attempts exceeded - circuit breaker opened
                        continue;
                    }
                }

                // Check if we should attempt restart (backoff period elapsed).
                // Another provider's restart in flight makes this one wait.
                if (!restart.valid() && supervisor_->should_restart(id)) {
                    // Clear crash detected flag before restart attempt
                    // (so next crash will be properly detected)
                    supervisor_->clear_crash_detected(id);

                    LOG_INFO("[Runtime] Attempting to restart provider: " << id);
                    start_restart(id, provider_config, false);
                }
            } else {
                // Provider is healthy: record it as seen, for timing/observability.
                supervisor_->record_seen(id);
                // Reset attempts only after the provider has remained healthy for the
                // configured stability window (avoids clearing crash streak too early).
                if (supervisor_->should_mark_recovered(id)) {
                    supervisor_->record_success(id);
                }
            }
        }
    }

    // This loop turns no more, so its heartbeats end here (#987).
    stop_heartbeats();

    // The restart touches the registries shutdown() tears down, so it is
    // waited for, within its own start and discovery timeouts.
    if (restart.valid()) {
        LOG_INFO("[Runtime] Waiting for the restart of provider '" << restarting_id << "' to finish");
        restart.wait();
    }

    LOG_INFO("[Runtime] Shutting down");
    state_cache_->stop_polling();
}

void Runtime::shutdown() {
    // Stop BT runtime first
#if ANOLIS_ENABLE_AUTOMATION
    if (bt_runtime_) {
        LOG_INFO("[Runtime] Stopping BT runtime");
        bt_runtime_->stop();
    }
#endif

    // Stop HTTP server
    if (http_server_) {
        LOG_INFO("[Runtime] Stopping HTTP server");
        http_server_->stop();
    }

    // An observed stop's calls to devices that still have power (#1197), while
    // the providers and the reads after each call are still there.
    if (safe_state_controller_) {
        safe_state_controller_->finish_background_calls();
    }

    // Stop health ingestion before its sink
    if (health_snapshot_task_) {
        LOG_INFO("[Runtime] Stopping health snapshot task");
        health_snapshot_task_->stop();
    }

    // All that ask for the providers' health have ended. A question in progress
    // ends at the signal to stop (#1234); the providers are still up for it.
    health_reports_->stop();

    // Stop telemetry sink
    if (telemetry_sink_) {
        LOG_INFO("[Runtime] Stopping telemetry sink");
        telemetry_sink_->stop();
    }

    if (state_cache_) {
        state_cache_->stop_polling();
    }

    // After polling, which tells the book of returns, has stopped, and while
    // the providers are still up: re-asserts still due run now.
    if (device_loss_book_) {
        device_loss_book_->stop();
    }
    if (reassert_thread_.joinable()) {
        reassert_thread_.join();
    }

    // Provider cleanup handled by ProviderRegistry destructor
    provider_registry_.clear();
}

void Runtime::wire_device_loss_book() {
    // Logged outside the cache's lock: whether a loss was expected is asked of
    // the stop chain (#483). The latch engages either way.
    state_cache_->set_latch_engaged_sink([this](const std::string &device_handle) {
        const auto expected = expected_loss_ ? expected_loss_(device_handle) : std::nullopt;
        const auto line = state::latch_engaged_line(device_handle, device_loss_book_->release(), expected);
        if (expected) {
            LOG_INFO(line);
        } else {
            LOG_WARN(line);
        }
    });

    // A latched device's return makes the re-issue of its declared safe state
    // due in the book; it is re-asserted ONCE, in whatever mode we are in.
    //
    // A device that rebooted is already at its power-on default and these
    // calls are harmless. A device that returned WITHOUT rebooting -- a bus
    // outage shorter than the firmware watchdog -- is still running its last
    // command, and the latch now refuses the tree's next command to it,
    // including a stop. Leaving that running would be worse than the behaviour
    // this latch replaces.
    //
    // The re-assert never runs on the thread that read the return (#427).
    // That can be CallRouter's post-call read, and the re-assert goes back
    // through CallRouter to the same provider. No thread starts a re-assert
    // while it holds a turn (kernel RFC, D6); this one holds none when it
    // starts one.
    reassert_thread_ = std::thread([this] {
        state::run_reasserts(*device_loss_book_,
                             [this](const std::string &device_handle) { reissue_safe_state_for(device_handle); });
    });
}

void Runtime::wire_stop_chain() {
    // A stale reading is three poll intervals old, and never under a second:
    // a status that has stopped updating must not keep reading clear.
    const auto stale_after = std::chrono::milliseconds(std::max(1000, 3 * config_.polling.interval_ms));
    stop_chain_ = std::make_unique<control::StopChainMonitor>(config_.safety.stop_chain, *state_cache_, stale_after);
    if (!config_.safety.stop_chain.status.has_value()) {
        if (!config_.safety.stop_chain.devices.empty()) {
            LOG_WARN("[Runtime] safety.stop_chain.devices is set without a status signal; no stop is observed");
        }
        return;
    }
    safe_state_controller_->set_clear_guard([this] { return stop_chain_->clear_refusal(); });
    expected_loss_ = [this, signal = config_.safety.stop_chain.status->signal](
                         const std::string &device_handle) -> std::optional<std::string> {
        if (stop_chain_->snapshot().state != control::StopChainState::InForce ||
            !stop_chain_->in_scope(device_handle)) {
            return std::nullopt;
        }
        return "the emergency stop in force (" + signal + ")";
    };
}

void Runtime::warn_stop_chain_config() const {
    if (!stop_chain_ || !config_.safety.stop_chain.status.has_value()) {
        return;
    }
    const auto &signal = config_.safety.stop_chain.status->signal;
    const std::string device_handle = signal.substr(0, signal.rfind('/'));
    if (stop_chain_->in_scope(device_handle)) {
        LOG_WARN("[Runtime] stop_chain: the status source "
                 << signal
                 << " is a device in its own scope; it goes "
                    "silent with the stop, so a stop cannot be told from a power fault");
    }
    const auto device = registry_->get_device_by_handle_copy(device_handle);
    if (!device.has_value()) {
        LOG_WARN("[Runtime] stop_chain: the status device " << device_handle
                                                            << " is not registered; the stop status reads unknown");
        return;
    }
    const std::string signal_id = signal.substr(signal.rfind('/') + 1);
    const auto status_signal = device->capabilities.signals_by_id.find(signal_id);
    if (status_signal == device->capabilities.signals_by_id.end()) {
        LOG_WARN("[Runtime] stop_chain: " << device_handle << " has no signal " << signal_id
                                          << "; the stop status reads unknown");
    } else if (!status_signal->second.is_polled) {
        LOG_WARN("[Runtime] stop_chain: " << signal
                                          << " has no poll hint, so it is never polled and the stop "
                                             "status reads unknown; its provider must set poll_hint_hz");
    }
    for (const auto &[name, spec] : device->capabilities.functions_by_id) {
        (void)name;
        if (registry::is_actuating(spec)) {
            LOG_WARN("[Runtime] stop_chain: the status device "
                     << device_handle << " also has actuating functions (" << spec.function_name
                     << "); a status the runtime can drive would read a software action back "
                        "as a stop");
            break;
        }
    }
}

void Runtime::warn_unjudgeable_expectations() const {
    if (!stop_chain_ || !stop_chain_->configured()) {
        return;
    }
    // An expectation the runtime has nothing to judge by never raises (#484).
    // Only signals with a poll hint are polled.
    for (const auto &[handle, expect] : config_.safety.stop_chain.expectations) {
        const auto device = registry_->get_device_by_handle_copy(handle);
        if (!device.has_value()) {
            continue;  // absent at startup: judged if it registers later
        }
        const auto &signals = device->capabilities.signals_by_id;
        if (expect == StopChainExpect::ReportsEstop) {
            const auto estop = signals.find("estop");
            if (estop == signals.end() || !estop->second.is_polled || estop->second.type != values::ValueType::Bool) {
                LOG_WARN("[Runtime] stop_chain: " << handle
                                                  << " expects reports_estop but has no polled bool estop signal; "
                                                     "a mismatch is never raised for it");
            }
        } else if (std::none_of(signals.begin(), signals.end(),
                                [](const auto &entry) { return entry.second.is_polled; })) {
            LOG_WARN("[Runtime] stop_chain: " << handle
                                              << " expects power_loss but has no polled signal, so whether it "
                                                 "still answers cannot be seen; a mismatch is never raised for it");
        }
    }
}

void Runtime::update_stop_chain() {
    if (!stop_chain_ || !stop_chain_->configured()) {
        return;
    }
    if (const auto change = stop_chain_->update(); change.has_value()) {
        const auto &[before, after] = *change;
        const std::string state = control::stop_chain_state_to_string(after.state);
        if (after.state == control::StopChainState::Clear) {
            LOG_INFO("[Runtime] Emergency stop clear: " << after.reason
                                                        << ". A held latch stays until a deliberate clear.");
        } else {
            LOG_WARN("[Runtime] Emergency stop " << state << ": " << after.reason);
        }
        if (event_emitter_) {
            events::StopChainEvent event;
            event.event_id = event_emitter_->next_event_id();
            event.previous_state = control::stop_chain_state_to_string(before.state);
            event.new_state = state;
            event.reason = after.reason;
            event.timestamp_ms = after.since_epoch_ms.value_or(0);
            event_emitter_->emit(event);
        }
        if (stop_chain_->holds()) {
            safe_state_controller_->hold("emergency stop " + state + ": " + after.reason);
        }
    }

    // A declared expect contradicted while in force (#484). The hold is the
    // same either way; this is the alarm.
    for (const auto &change : stop_chain_->update_mismatches()) {
        const auto &mismatch = change.mismatch;
        const std::string expect = control::stop_chain_expect_to_string(mismatch.expect);
        if (change.raised) {
            LOG_WARN("[Runtime] Stop not reaching " << mismatch.device << " (expect " << expect
                                                    << "): " << mismatch.reason);
        } else {
            LOG_INFO("[Runtime] Stop reaching " << mismatch.device << " again (expect " << expect
                                                << "): " << mismatch.reason);
        }
        if (event_emitter_) {
            events::StopChainMismatchEvent event;
            event.event_id = event_emitter_->next_event_id();
            event.device = mismatch.device;
            event.expect = expect;
            event.raised = change.raised;
            event.reason = mismatch.reason;
            event.timestamp_ms = mismatch.since_epoch_ms;
            event_emitter_->emit(event);
        }
    }
}

void Runtime::reissue_safe_state_for(const std::string &device_handle) {
    // The controller runs the machine's safe-state plan (plan_safe_state:
    // hooks, else per output setpoint, zero or not driven), filtered to this
    // device. Walking
    // safety.safe_state.hooks here would silently do nothing on a machine
    // that declares setpoints or relies on zeroing.
    const auto result = safe_state_controller_->reassert_for(device_handle);

    int issued = 0;
    for (const auto &action : result.actions) {
        if (action.success) {
            ++issued;
        } else if (!action.sent) {
            LOG_WARN("[Runtime] safe state does not drive " << action.device_handle << "/" << action.function
                                                            << ", nothing re-issued: " << action.error);
        } else {
            LOG_WARN("[Runtime] safe-state re-issue failed for " << action.device_handle << "/" << action.function
                                                                 << ": " << action.error);
        }
    }

    if (issued > 0) {
        LOG_WARN("[Runtime] " << device_handle << " returned while latched; re-asserted " << issued << " "
                              << control::safe_state_kind_to_string(result.kind)
                              << " safe-state call(s), safe_state_achieved="
                              << (result.safe_state_achieved ? "true" : "false")
                              << (device_loss_book_->release() == state::DeviceLossBook::Release::OnAuto
                                      ? ". It stays latched until MANUAL -> AUTO."
                                      : ""));
    } else {
        LOG_WARN("[Runtime] " << device_handle << " returned while latched, but the planned safe state ("
                              << control::safe_state_kind_to_string(result.kind)
                              << ") drives nothing on it, safe_state_achieved="
                              << (result.safe_state_achieved ? "true" : "false")
                              << " -- if it did not reboot it may still be running its last command.");
    }
}

void Runtime::apply_startup_outputs() {
    // IDLE refuses new control calls but does not stop an output that is already
    // on, and a restarted runtime finds the devices as the last one left them.
    if (config_.safety.on_startup == StartupOutputs::Leave) {
        LOG_WARN("[Runtime] safety.on_startup=leave: outputs were left as they were");
        return;
    }

    // A stop chain in force at boot (#483): the devices behind it may be
    // unpowered, so their calls are skipped and reported; devices outside its
    // scope are powered and still driven. An unknown status runs it all: the
    // status source may be down while the devices are powered.
    control::AbsentDevices skip = devices_reported_missing(read_health());
    if (stop_chain_ != nullptr && stop_chain_->snapshot().state == control::StopChainState::InForce) {
        for (const auto &handle : config_.safety.stop_chain.devices) {
            skip.emplace(handle, "stop chain in force");
        }
    }
    const auto result = safe_state_controller_->drive_safe_state(skip);
    for (const auto &skipped : result.skipped) {
        LOG_WARN("[Runtime] safety.on_startup=safe_state skipped " << skipped.device_handle << "/" << skipped.function
                                                                   << ": " << skipped.reason);
    }
    if (result.kind == control::SafeStateKind::None) {
        LOG_WARN("[Runtime] safety.on_startup=safe_state: no software safe state is declared, nothing to run");
        return;
    }

    // A rung that ran and failed leaves outputs in an unknown state: ERROR.
    // The runtime still starts; GET /v0/runtime/status reports it (#362).
    for (const auto &action : result.actions) {
        if (!action.success) {
            LOG_ERROR("[Runtime] safety.on_startup=safe_state did not drive "
                      << action.device_handle << "/" << action.function << ": " << action.error);
        }
    }
    if (result.actions.empty() && !result.skipped.empty()) {
        // Nothing failed: every call was skipped above, its device absent or
        // behind a stop chain in force.
        LOG_WARN("[Runtime] safety.on_startup=safe_state: ladder="
                 << control::safe_state_kind_to_string(result.kind) << " drove nothing; all " << result.skipped.size()
                 << " call(s) target devices absent at startup or behind the stop chain, safe_state_achieved=false");
    } else if (result.safe_state_achieved) {
        LOG_INFO("[Runtime] safety.on_startup=safe_state: ladder=" << control::safe_state_kind_to_string(result.kind)
                                                                   << " actions=" << result.actions.size()
                                                                   << " safe_state_achieved=true");
    } else {
        LOG_ERROR("[Runtime] safety.on_startup=safe_state: ladder=" << control::safe_state_kind_to_string(result.kind)
                                                                    << " actions=" << result.actions.size()
                                                                    << " safe_state_achieved=false");
    }
}

bool Runtime::restart_provider(const std::string &provider_id, const provider::ProviderConfig &provider_config) {
    const int timeout_ms = provider::restart_timeout_ms(provider_config);

    LOG_INFO("[Runtime] Restarting provider: " << provider_id);
    LOG_DEBUG("[Runtime]   Command: " << provider_config.command);

    // Stop the old process before starting its replacement (#326). A provider
    // can be unavailable and still running -- wedged on a hung bus -- and
    // starting a second one beside it would put two processes on one bus. The
    // stopped handle stays registered, so a failed restart is retried as before.
    // Nor beside anything it started, such as a wrapper script's worker
    // (#563): a stop that leaves any of it running fails this attempt, and
    // supervision retries, stopping the old provider again first.
    // Withdrawn first, under its turn (#1131): a call that arrives from now on
    // is refused before it waits, and one checked against the old provider is
    // refused once its turn comes. The stopped session stays, so supervision
    // retries a failed attempt.
    {
        const auto held = provider_turns_.for_id(provider_id)->take();
        registry_->withdraw_provider(provider_id);
    }
    if (auto old_provider = provider_registry_.get_provider(provider_id)) {
        if (!old_provider->stop()) {
            LOG_ERROR("[Runtime] Provider '" << provider_id
                                             << "' or a process it started is still running after the stop; "
                                                "not starting a replacement beside it");
            return false;
        }
    }

    // Start the timeout clock only now: timeout_ms bounds the new process coming
    // up, not the old one going down, which can take shutdown_timeout_ms (#379).
    const auto restart_start_time = std::chrono::steady_clock::now();
    const auto elapsed_ms = [&restart_start_time] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                     restart_start_time)
            .count();
    };

    // Replacement is a two-phase operation: bring up and inspect the new
    // provider off to the side first, then publish the new device inventory and
    // provider handle only after restart timeout checks and ownership
    // validation pass. Failures deliberately leave the current unavailable entry
    // in place so supervision can continue retrying against the same provider ID.
    auto provider = make_provider(provider_config);

    // Nothing else holds this handle until it is published, so a replacement
    // the attempt refuses is stopped and reaped by its destructor when this
    // returns, before supervision can start another.

    // timeout_ms bounds the whole attempt: Hello and WaitReady share it, each
    // waiting at most what is left, so a replacement that cannot be ready in
    // time is refused while it starts rather than after it is up (#556).
    const auto started = provider->start(std::chrono::milliseconds(timeout_ms));
    if (!started) {
        const auto elapsed = elapsed_ms();
        if (elapsed >= timeout_ms) {
            LOG_ERROR("[Runtime] Restart timeout exceeded for provider '" << provider_id << "' during start() ("
                                                                          << elapsed << "ms >= " << timeout_ms
                                                                          << "ms): " << started.error().message);
        } else {
            LOG_ERROR("[Runtime] Failed to start provider '" << provider_id << "': " << started.error().message);
        }
        return false;
    }

    LOG_INFO("[Runtime] Provider " << provider_id << " process started");

    std::vector<registry::RegisteredDevice> replacement_devices;
    std::map<std::string, std::string> unregistered;
    if (!registry_->inspect_provider_devices(provider_id, *provider, replacement_devices, &unregistered)) {
        LOG_ERROR("[Runtime] Discovery failed for provider '" << provider_id << "': " << registry_->last_error());
        return false;
    }

    // Discovery's RPCs wait their own timeout_ms, not what is left of the
    // budget, so the attempt is checked once they are done.
    if (const auto elapsed = elapsed_ms(); elapsed >= timeout_ms) {
        LOG_ERROR("[Runtime] Restart timeout exceeded for provider '" << provider_id << "' after discovery (" << elapsed
                                                                      << "ms >= " << timeout_ms << "ms)");
        return false;
    }

    std::string ownership_error;
    if (!validate_ownership_claims_after_provider_replacement(registry_->get_all_devices(), provider_id,
                                                              replacement_devices, ownership_error)) {
        LOG_ERROR("[Runtime] " << ownership_error);
        return false;
    }

    // The cache first, from the replacement devices, then the session and its
    // devices in one publish (#1131), so no poll reaches the new session before
    // the devices are marked lost. The provider was lost, so its devices are
    // unavailable first, even when no poll has seen the loss yet: a device the
    // new inventory drops is then latched (#801). Meanwhile the old session,
    // which no longer answers, stays published with the old devices.
    // All of it under the provider's turn (#1131), which no exchange of either
    // session holds now: turn, then state, and nothing here starts a stop, a
    // mode transition or a re-assert.
    {
        const auto held = provider_turns_.for_id(provider_id)->take();
        state_cache_->mark_provider_lost(provider_id);
        state_cache_->rebuild_poll_configs(provider_id, replacement_devices);
        registry_->publish_provider(provider_id, provider, std::move(replacement_devices), std::move(unregistered));
    }
    // The stop's plan for the new inventory now, so a stop does not wait for it.
    if (safe_state_controller_) {
        safe_state_controller_->prepare_plan();
    }

    LOG_INFO("[Runtime] Provider " << provider_id << " restarted and devices rediscovered");

    // A restarted provider can republish a different inventory — renamed devices,
    // renamed functions, changed argument types — any of which silently
    // invalidates the boot-time preflight. Re-run it against what is actually
    // registered now, for the same reason the hookless gate is re-checked below.
    // The machine is running, so a type mismatch, or a declared rate for a signal
    // no longer sampled, is reported here, not refused.
    // All from one read of the providers' health, which waits about a second
    // for another that hangs (#1234).
    const HealthRead read = read_health(provider_id);
    (void)preflight_declared_calls(read);
    (void)preflight_min_rates(provider_id, &read);
    // Its devices' watchdog timeouts may have changed with its config (#831).
    refresh_poll_gap_limits(read);

#if ANOLIS_ENABLE_AUTOMATION
    // #233: a restarted provider can publish an inventory with new actuating
    // functions that have no AUTO->FAULT safe-state hook, bypassing the
    // entry-time gate. Re-check while in AUTO; a refusal forces FAULT (which
    // cannot be vetoed). Restart still succeeded, so this returns true regardless
    // (returning false would make the supervisor retry-restart a healthy
    // provider). The AUTO-check/set_mode race is benign (FAULT is legal from any
    // mode). A commit landing during an in-flight MANUAL->AUTO transition is
    // caught by the gate's commit guard, which re-runs under the mode lock as
    // AUTO is written (#239): either it sees this inventory and refuses AUTO,
    // or AUTO was already written and this re-check sees it.
    if (mode_manager_ && config_.automation.enabled) {
        enforce_hookless_gate_in_auto(*registry_, *call_router_, config_.automation, config_.safety, *mode_manager_,
                                      "provider '" + provider_id + "' restart");
    }
    preflight_automation_definition(provider_id);
#endif

    return true;
}

std::vector<std::string> declared_provider_ids(const RuntimeConfig &config) {
    std::vector<std::string> ids;
    ids.reserve(config.providers.size());
    for (const auto &provider : config.providers) {
        ids.push_back(provider.id);
    }
    return ids;
}

bool check_behavior_tree(const RuntimeConfig &config, bool &checked, int &unchecked_ports, std::string &error) {
    checked = false;
    unchecked_ports = 0;
    if (!config.automation.enabled) {
        return true;
    }
#if ANOLIS_ENABLE_AUTOMATION
    checked = true;
    registry::DeviceRegistry registry;
    state::StateCache state_cache(registry, config.polling.interval_ms);
    control::CallRouter call_router(registry, state_cache);
    registry::ProviderRegistry provider_registry{registry};
    automation::ModeManager mode_manager(automation::RuntimeMode::MANUAL);
    automation::ParameterManager parameter_manager;
    // The tree is loaded against the config's parameters, as at start.
    for (const auto &param_config : config.automation.parameters) {
        (void)parameter_manager.define(param_config.name, param_config.type, param_config.default_value,
                                       param_config.min, param_config.max, param_config.allowed_values_constraint());
    }
    automation::BTRuntime bt_runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto outcome = bt_runtime.load(automation::AutomationDefinitionRef{config.automation.behavior_tree});
    if (!outcome.ok) {
        error = outcome.error;
        return false;
    }
    const auto against = bt_runtime.check_against_config(declared_provider_ids(config));
    unchecked_ports = against.unchecked_ports;
    if (!against.refusals.empty()) {
        error = join_refusals(against.refusals);
        return false;
    }
#endif
    return true;
}

}  // namespace runtime
}  // namespace anolis

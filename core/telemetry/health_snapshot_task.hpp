#pragma once

/**
 * @file health_snapshot_task.hpp
 * @brief Periodic provider/device health ingestion into InfluxDB (#203).
 *
 * Every `interval_ms` this task collects the shared health snapshot (the same
 * view `GET /v0/providers/health` serves) and enqueues it on the InfluxSink as
 * `anolis_provider_health` / `anolis_device_health` line protocol. With
 * automation it writes an `anolis_automation_health` row first (#1106), before
 * the provider round-trips, which a hung provider can hold up for
 * kHealthReportsWait.
 *
 * Cadence is a real cost decision, not a free parameter: each snapshot is a
 * live ADPP GetHealth round-trip per provider, and a provider may answer that
 * with a live device query per device.
 */

#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "../health/health_snapshot.hpp"
#include "health_line_protocol.hpp"

namespace anolis {

namespace provider {
class ProviderSupervisor;
}  // namespace provider
namespace registry {
class ProviderRegistry;
}  // namespace registry

namespace state {
class StateCache;
}

namespace telemetry {

class InfluxSink;

class HealthSnapshotTask {
public:
    /// Nothing while there is no tick to report. Must not wait for a tick.
    using AutomationHealthSource = std::function<std::optional<AutomationHealthRow>()>;

    HealthSnapshotTask(int interval_ms, std::string runtime_name, registry::ProviderRegistry &provider_registry,
                       state::StateCache &state_cache, provider::ProviderSupervisor *supervisor, InfluxSink &sink,
                       health::StalenessPolicy staleness_policy, AutomationHealthSource automation_health = {},
                       health::HealthReports *reports = nullptr);

    ~HealthSnapshotTask();

    // Non-copyable
    HealthSnapshotTask(const HealthSnapshotTask &) = delete;
    HealthSnapshotTask &operator=(const HealthSnapshotTask &) = delete;

    void start();

    /**
     * @brief Request stop and join.
     *
     * Interrupts the interval sleep immediately, but an in-flight snapshot
     * completes first, within kHealthReportsWait when it was given `reports` (#454).
     */
    void stop();

private:
    void loop();

    int interval_ms_;
    std::string runtime_name_;
    registry::ProviderRegistry &provider_registry_;
    state::StateCache &state_cache_;
    provider::ProviderSupervisor *supervisor_;
    InfluxSink &sink_;
    health::StalenessPolicy staleness_policy_;
    AutomationHealthSource automation_health_;
    health::HealthReports *reports_;  // may be null; bounds the wait for the providers (#454)

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_requested_ = false;
    std::thread thread_;
};

}  // namespace telemetry
}  // namespace anolis

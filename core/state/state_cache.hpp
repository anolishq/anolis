#pragma once

/**
 * @file state_cache.hpp
 * @brief Polled device-state cache used as the runtime read path.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "provider/provider_session.hpp"
#include "registry/device_registry.hpp"
#include "registry/kept_per_inventory.hpp"
#include "registry/provider_registry.hpp"
#include "values/status.hpp"
#include "values/value.hpp"

// Forward declaration
namespace anolis {
namespace events {
class EventEmitter;
}
}  // namespace anolis

namespace anolis {
namespace state {

class DeviceLossBook;

/**
 * @brief Cached signal value plus timestamp and provider-reported quality.
 *
 * Staleness is derived from both age and quality. A signal can therefore be
 * stale even when its timestamp is recent if the provider explicitly reports a
 * degraded quality level.
 */
struct CachedSignalValue {
    values::Value value;
    std::chrono::system_clock::time_point timestamp;
    values::Quality quality = values::Quality::Unspecified;

    /**
     * @brief Check whether the cached value should be treated as stale.
     *
     * @param timeout Maximum allowed age before time-based staleness applies
     * @param now Optional current time override, mainly for tests
     * @return true if quality or age marks the value stale
     */
    bool is_stale(std::chrono::milliseconds timeout,
                  std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const;

    /** @brief Return the elapsed time since the cached timestamp. */
    std::chrono::milliseconds age(std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const;
};

/**
 * @brief True for a read failure that means the device could not answer.
 *
 * Only these engage the device-loss latch. Anything else, such as a decode error
 * (INTERNAL), means the device answered.
 */
inline bool is_transport_failure(values::Status status) {
    return status == values::Status::Unavailable || status == values::Status::DeadlineExceeded;
}

/**
 * @brief Snapshot of one device's cached state.
 *
 * `provider_available` reflects whether polling could currently reach the
 * provider for this device. It does not guarantee that every signal in the
 * snapshot is present or healthy.
 */
struct DeviceState {
    std::string device_handle;                                   // "provider_id/device_id"
    std::unordered_map<std::string, CachedSignalValue> signals;  // signal_id -> value
    std::chrono::system_clock::time_point last_poll_time;
    bool provider_available;
    // True from the moment the reachability sink was told this device was lost
    // until the successful poll that tells it the device is back. Kept apart
    // from `provider_available`, which also goes false on provider loss (no
    // sink call): deriving the edges from that flag would swallow the loss
    // edge of a device that is dark across a provider restart (#285).
    bool loss_reported = false;
    // True once a loss edge for the current outage carried a transport failure.
    // An outage that starts with a non-transport status reports a further loss
    // edge if it worsens to a transport failure (#764), and only that once.
    bool loss_was_transport = false;
    // True from the `device_availability` event with `available: false` until
    // the one with `available: true` (#300). Follows `provider_available` on
    // both loss paths, except that no loss is emitted once shutdown is
    // requested; recovery is emitted only while this is set, so a subscriber
    // never sees a `true` with no `false` before it.
    bool unavailable_emitted = false;
};

/**
 * @brief Background-polled snapshot cache for live device state.
 *
 * StateCache builds a poll plan from the registry's default signals, executes
 * periodic `ReadSignals` calls, and publishes copy-on-read snapshots for HTTP
 * handlers, automation, and other runtime consumers.
 *
 * Threading:
 * Polling runs on a dedicated background thread when started. Read APIs return
 * copies owned by the caller so readers are isolated from concurrent cache
 * updates.
 *
 * Invariants:
 * Only signals marked as default are included in the periodic poll plan.
 * Successful control calls may trigger a best-effort immediate refresh through
 * `poll_device_now()`.
 */
class StateCache {
public:
    /**
     * @brief Construct the cache against a published device registry.
     *
     * @param registry Device registry used to build the poll plan
     * @param poll_interval_ms Period between poll cycles
     * @param shutting_down Says whether the host is shutting down, when a failed
     *        read is the shutdown and not a loss (#350). Never, when null.
     * @param read_log_clock Times the lines about failed reads (#1144). The
     *        steady clock, when null; a test passes its own.
     */
    StateCache(const registry::DeviceRegistry &registry, int poll_interval_ms = 500, bool (*shutting_down)() = nullptr,
               std::chrono::steady_clock::time_point (*read_log_clock)() = nullptr);

    /** @brief Stop polling on destruction if the background thread is active. */
    ~StateCache();

    /**
     * @brief Set event emitter for change notifications
     *
     * When set, StateCache will emit events on value/quality changes.
     * Must be called before start_polling().
     *
     * @param emitter Shared pointer to EventEmitter (can be nullptr to disable)
     */
    void set_event_emitter(const std::shared_ptr<events::EventEmitter> &emitter);

    /**
     * @brief Sink for per-device reachability edges (#285).
     *
     * Called when a device transitions reachable <-> unreachable, with the
     * provider's status code for the failing read so the consumer can tell a
     * transport failure from a decode one. An outage that worsens to a transport
     * failure reports a second loss edge (#764). `anolis_control` links `anolis_state`
     * and not the reverse, so the loss latch is reached through this callback
     * rather than a direct dependency -- the same shape as BTRuntime's fault
     * sink.
     *
     * INVOKED OUTSIDE `mutex_`. The consumer's handler runs safe-state calls,
     * which re-enter StateCache through CallRouter's post-call poll; dispatching
     * under the lock would self-deadlock on a non-recursive mutex.
     *
     * Because of that, two edges for one device can reach the sink in the
     * opposite order to the one they were decided in: the poll loop and a
     * post-call poll read the same device on different threads (#403). Each
     * edge carries `edge_seq`, taken under `mutex_` where the edge is decided.
     * It is strictly increasing across every edge this cache emits, so it is
     * strictly increasing per device too, and the consumer drops an edge
     * older than the newest it has applied for that device.
     *
     * Must be set before start_polling().
     */
    using DeviceReachabilitySink = std::function<void(const std::string &device_handle, bool reachable,
                                                      values::Status last_status, std::uint64_t edge_seq)>;
    void set_device_reachability_sink(DeviceReachabilitySink sink);

    /**
     * @brief Tell `book` every loss input, under `mutex_`, in the order this
     *        cache decides them (#1165).
     *
     * Beside the flags this cache keeps and the edges it sends, which do not
     * change. Must be set before initialize(); the book must outlive the cache.
     */
    void set_device_loss_book(DeviceLossBook *book);

    /**
     * @brief Build poll configuration and empty device snapshots from the registry.
     *
     * Must be called before `poll_once()` or `start_polling()`.
     *
     * @return true if initialization completed
     */
    bool initialize();

    /**
     * @brief Rebuild cached poll configuration for one provider.
     *
     * This is used after provider restart or rediscovery when the published
     * device set may have changed.
     *
     * @param provider_id Provider whose poll plan should be rebuilt
     */
    void rebuild_poll_configs(const std::string &provider_id);

    /**
     * @brief Rebuild one provider's poll configuration from devices not yet
     *        published.
     *
     * A restart rebuilds from the replacement devices before it publishes them
     * with their session (#1131), so no poll reaches the new session first.
     */
    void rebuild_poll_configs(const std::string &provider_id, const std::vector<registry::RegisteredDevice> &devices);

    /**
     * @brief Mark every device of a provider unavailable, as the poll loop does
     *        when it finds the provider gone.
     *
     * Provider loss, not device loss: no reachability edge (#301). The runtime
     * calls this before rebuild_poll_configs when it restarts a provider, so a
     * restart that finishes before the next poll still leaves the devices
     * unavailable, and one the new inventory drops is latched (#801).
     *
     * @param provider_id Provider that was lost
     */
    void mark_provider_lost(const std::string &provider_id);

    /**
     * @brief Start background polling: one thread per provider.
     *
     * Each provider is polled on its own `polling.interval_ms` schedule, so a
     * slow call or read on one provider does not delay another's reads. A
     * provider holds one request at a time, so a poll of a provider busy with a
     * slow call waits for it; with one thread for all providers, every provider
     * polled after it waited too, long enough to trip a device's command
     * watchdog (#831). Providers are registered before polling starts and a
     * restart keeps the id, so the set of threads is fixed here.
     *
     * Requires `initialize()` to have completed successfully. If polling is
     * already active, the call is ignored.
     */
    void start_polling(registry::ProviderRegistry &provider_registry);

    /** @brief Stop the background polling threads and wait for them to exit. */
    void stop_polling();

    /**
     * @brief Warn when a provider's device goes longer than its limit between
     *        two successful reads.
     *
     * The runtime sets three quarters of the shortest command watchdog timeout
     * a provider's devices report (#831). Polling is what feeds those watchdogs
     * (#599), and `polling.interval_ms` is only the shortest gap: a slow call or
     * read on the provider stretches it. A provider with no entry is not
     * checked. The warning is rate-limited per provider.
     */
    void set_poll_gap_limits(std::map<std::string, std::chrono::milliseconds> limits);

    /**
     * @brief Execute one best-effort poll pass immediately.
     *
     * Requires `initialize()` to have completed successfully.
     */
    void poll_once(registry::ProviderRegistry &provider_registry);

    /**
     * @brief Get a snapshot copy of a device's cached state.
     *
     * @return Shared pointer to a copied snapshot, or `nullptr` if unknown
     */
    std::shared_ptr<DeviceState> get_device_state(const std::string &device_handle) const;

    /**
     * @brief Get a snapshot copy of one cached signal value.
     *
     * @return Shared pointer to a copied signal value, or `nullptr` if unknown
     */
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    std::shared_ptr<CachedSignalValue> get_signal_value(const std::string &device_handle,
                                                        const std::string &signal_id) const;

    /**
     * @brief Trigger an immediate best-effort refresh for one device.
     *
     * This is primarily used after a successful control call so the cache can
     * observe any resulting state change without waiting for the next full poll
     * cycle.
     */
    void poll_device_now(const std::string &device_handle, registry::ProviderRegistry &provider_registry,
                         provider::Priority priority = provider::Priority::Rest);

    /** @brief Get the number of devices currently represented in the cache. */
    size_t device_count() const;
    const std::string &last_error() const { return error_; }

private:
    const registry::DeviceRegistry &registry_;
    std::string error_;

    // Event emitter for change notifications
    std::shared_ptr<events::EventEmitter> event_emitter_;
    DeviceReachabilitySink device_reachability_sink_;
    DeviceLossBook *loss_book_ = nullptr;  // set before initialize(); told under `mutex_`

    mutable std::mutex mutex_;

    // Cached state (indexed by device_handle)
    std::unordered_map<std::string, DeviceState> device_states_;

    // Last reachability edge number handed out (#403). Guarded by `mutex_`.
    // One counter for the whole cache rather than one per DeviceState: a
    // provider rebuild drops and recreates device states, and a per-state
    // counter starting again from zero would make the device's next edges look
    // older than ones the consumer has already applied.
    std::uint64_t reachability_edge_seq_ = 0;

    // Reachability a provider rebuild carries from a device's old state to its
    // new one (#285, #424).
    struct CarriedReachability {
        bool provider_available = true;
        bool loss_reported = false;
        bool unavailable_emitted = false;
        bool loss_was_transport = false;
    };

    // A device a rebuild dropped while a loss was on record for it, by handle.
    // If a later rebuild brings it back under the same handle, its state starts
    // from this record, so its first good read is the return edge the loss
    // latch re-asserts safe state on (#424). Without it the device would come
    // back as new, and still latched with nothing to re-assert its safe state.
    // Guarded by `mutex_`.
    std::unordered_map<std::string, CarriedReachability> departed_;

    // What is polled: each device with a polled signal, and those signals.
    struct PollConfig {
        std::string provider_id;
        std::string device_id;
        std::vector<std::string> signal_ids;  // Default signals only
    };
    struct PollTargets {
        std::vector<PollConfig> all;
        std::unordered_map<std::string, size_t> by_handle;  // "provider/device" -> index in all
    };
    static PollTargets poll_targets_of(const registry::Inventory &inventory);
    static std::string describe_poll_targets(const PollTargets &targets);
    // Worked out once per published inventory, so a publish changes them in
    // one step (#1131).
    registry::KeptPerInventory<PollTargets> poll_targets_{"poll_targets", poll_targets_of, describe_poll_targets};
    std::shared_ptr<const PollTargets> poll_targets() const { return poll_targets_.get(registry_.inventory()); }

    // Polling control
    std::atomic<bool> polling_active_;
    std::atomic<bool> initialized_;
    std::atomic<bool> preinit_poll_warning_emitted_;
    std::vector<std::thread> polling_threads_;
    std::chrono::milliseconds poll_interval_;
    bool (*shutting_down_)();                                    // set once, at construction
    std::chrono::steady_clock::time_point (*read_log_clock_)();  // set once, at construction
    // Longest gap between two successful reads of a provider's device before
    // a warning, by provider; when each device was last read successfully; and
    // when each provider last warned (#831). Guarded by `mutex_`.
    std::map<std::string, std::chrono::milliseconds> poll_gap_limits_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_good_read_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_gap_warning_;

    struct ProviderOutageLogState {
        bool in_outage = false;
        bool provider_missing = false;
        std::chrono::steady_clock::time_point last_log_time{};
    };
    std::unordered_map<std::string, ProviderOutageLogState> provider_outage_log_state_;

    // What the log has said about a device whose reads fail, by handle (#1144).
    // A good read ends the outage but keeps the messages and when a line was
    // last logged, so a device that fails every other read is limited too. Kept
    // across a provider rebuild, which does not end the device's outage, and for
    // a device a rebuild drops, whose return does. Never erased: one entry for
    // each handle that has failed, with at most kMaxReadFailureMessages messages.
    // Guarded by `mutex_`.
    struct ReadFailureLogState {
        // This outage, from its first failed read to the next good one.
        std::uint64_t failed_reads = 0;
        std::chrono::steady_clock::time_point first_failure{};
        bool logged = false;  // it has a line, so its end gets one

        // Across outages.
        std::chrono::steady_clock::time_point last_log_time{};
        // Failed reads the next line that logs a failure counts, and since when.
        std::uint64_t uncounted = 0;
        std::chrono::steady_clock::time_point uncounted_since{};
        // Messages already logged, and when each was last seen. More than one,
        // so an outage that alternates between two does not log every read.
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> messages;
    };
    std::unordered_map<std::string, ReadFailureLogState> read_failure_log_state_;

    // Helper: One poll of one provider's devices, with its availability and
    // outage logging. `configs` holds only that provider's poll targets.
    void poll_provider(const std::string &provider_id, const std::vector<const PollConfig *> &configs,
                       registry::ProviderRegistry &provider_registry);

    // Helper: Record a poll read of a device and warn if it came too long
    // after the last successful one (#831).
    void note_read_gap(const std::string &provider_id, const std::string &device_handle, bool read_ok);

    // Helper: Poll single device
    bool poll_device(const std::string &provider_id, const std::string &device_id,
                     const std::vector<std::string> &signal_ids, provider::ProviderSession &provider,
                     provider::Priority priority = provider::Priority::Rest);

    // Helper: Log a failed read, or count it into a summary once a minute if
    // its message was already logged (#1144).
    void log_read_failure(const std::string &provider_id, const std::string &device_id, const std::string &message);

    // Helper: End a device's outage at a good read, and log that if the outage
    // had a line or was long.
    void log_read_recovery(const std::string &device_handle);

    // Helper: Update cached values from ReadSignalsResponse (emits events on change)
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    void update_device_state(const std::string &device_handle, const std::string &provider_id,
                             const std::string &device_id, const std::vector<provider::Sample> &samples);

    // Helper: Emit state update event
    void emit_state_update(const std::string &provider_id, const std::string &device_id, const std::string &signal_id,
                           const values::Value &value, values::Quality quality);

    // Helper: Emit device availability event. Call WITH `mutex_` held, so the
    // edges reach subscribers in the order they were decided.
    void emit_device_availability(const std::string &provider_id, const std::string &device_id, bool available);

    // Helper: Emit a device_removed event. Call WITH `mutex_` held, for the
    // same ordering reason as emit_device_availability.
    void emit_device_removed(const std::string &provider_id, const std::string &device_id);
};

}  // namespace state
}  // namespace anolis

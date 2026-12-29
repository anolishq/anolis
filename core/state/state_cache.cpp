/**
 * @file state_cache.cpp
 * @brief Implementation of polling, outage tracking, and change-driven cache updates.
 *
 * The cache favors short lock hold times: poll plans are copied before I/O,
 * provider outages are tracked per provider, and state_update events are
 * collected under lock but published after the critical section ends.
 * device_availability edges are the exception: they are published under the
 * lock, so concurrent polls cannot reorder them (see emit_device_availability).
 */

#include "state_cache.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>

#include "events/event_emitter.hpp"
#include "logging/logger.hpp"
#include "provider/value_codec.hpp"
#include "state/device_loss_book.hpp"

namespace anolis {
namespace state {

namespace {
constexpr auto kOutageLogInterval = std::chrono::seconds(30);
constexpr auto kReadFailureLogInterval = std::chrono::seconds(60);
// Different messages one device can have logged at once within an interval. A
// message with a value in it differs on every read, and must not defeat the limit.
constexpr size_t kMaxReadFailureMessages = 4;
// An outage this long has its return logged even if none of its failures were.
constexpr auto kLongReadOutage = std::chrono::seconds(10);
}  // namespace

// CachedSignalValue methods
bool CachedSignalValue::is_stale(std::chrono::milliseconds timeout, std::chrono::system_clock::time_point now) const {
    // Check quality-based staleness
    if (quality == values::Quality::Stale || quality == values::Quality::Fault || quality == values::Quality::Unknown) {
        return true;
    }

    // Time-based staleness
    auto age_ms = age(now);
    return age_ms > timeout;
}

std::chrono::milliseconds CachedSignalValue::age(std::chrono::system_clock::time_point now) const {
    if (now < timestamp) {
        return std::chrono::milliseconds(0);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - timestamp);
}

// StateCache implementation
StateCache::StateCache(const registry::DeviceRegistry &registry, int poll_interval_ms, bool (*shutting_down)(),
                       std::chrono::steady_clock::time_point (*read_log_clock)())
    : registry_(registry),
      event_emitter_(nullptr),
      polling_active_(false),
      initialized_(false),
      preinit_poll_warning_emitted_(false),
      poll_interval_(poll_interval_ms),
      shutting_down_(shutting_down != nullptr ? shutting_down : [] { return false; }),
      read_log_clock_(read_log_clock != nullptr ? read_log_clock : [] { return std::chrono::steady_clock::now(); }) {}

StateCache::~StateCache() { stop_polling(); }

StateCache::PollTargets StateCache::poll_targets_of(const registry::Inventory &inventory) {
    PollTargets targets;
    for (const auto &device : inventory.devices()) {
        PollConfig config;
        config.provider_id = device.provider_id;
        config.device_id = device.device_id;
        // Collect polled signals (is_polled = true)
        for (const auto &[signal_id, spec] : device.capabilities.signals_by_id) {
            if (spec.is_polled) {
                config.signal_ids.push_back(signal_id);
            }
        }
        if (!config.signal_ids.empty()) {
            targets.by_handle[device.get_handle()] = targets.all.size();
            targets.all.push_back(std::move(config));
        }
    }
    return targets;
}

std::string StateCache::describe_poll_targets(const PollTargets &targets) {
    std::string out;
    for (const auto &config : targets.all) {
        out += config.provider_id + "/" + config.device_id + ":";
        for (const auto &signal : config.signal_ids) {
            out += signal + ",";
        }
        out += ";";
    }
    return out;
}

void StateCache::set_event_emitter(const std::shared_ptr<events::EventEmitter> &emitter) { event_emitter_ = emitter; }

void StateCache::set_device_reachability_sink(DeviceReachabilitySink sink) {
    device_reachability_sink_ = std::move(sink);
}

void StateCache::set_device_loss_book(DeviceLossBook *book) { loss_book_ = book; }

bool StateCache::initialize() {
    std::unordered_map<std::string, DeviceState> new_device_states;
    std::vector<std::string> handles;

    // An empty state for each polled device of the published inventory.
    const auto targets = poll_targets();
    for (const auto &config : targets->all) {
        DeviceState state;
        state.device_handle = config.provider_id + "/" + config.device_id;
        state.provider_available = true;
        state.last_poll_time = std::chrono::system_clock::now();
        handles.push_back(state.device_handle);
        new_device_states[state.device_handle] = std::move(state);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        device_states_ = std::move(new_device_states);
        provider_outage_log_state_.clear();
        if (loss_book_ != nullptr) {
            loss_book_->initialize(handles);
        }
    }

    initialized_.store(true, std::memory_order_release);
    preinit_poll_warning_emitted_.store(false, std::memory_order_relaxed);
    return true;
}

void StateCache::rebuild_poll_configs(const std::string &provider_id) {
    rebuild_poll_configs(provider_id, registry_.inventory()->devices());
}

void StateCache::rebuild_poll_configs(const std::string &provider_id,
                                      const std::vector<registry::RegisteredDevice> &devices) {
    LOG_INFO("[StateCache] Rebuilding poll configs for provider: " << provider_id);

    // What is polled follows the published inventory (#1131); this resets the
    // provider's device states.

    // Remove old device states for this provider, remembering each device's
    // reachability. The fresh state below inherits it rather than resetting to
    // "reachable": a device that was unreachable before the restart has not
    // been polled since, and claiming otherwise would swallow its return edge
    // -- the one the device-loss latch (#285) re-asserts safe state on.
    std::unordered_map<std::string, CarriedReachability> carried;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = device_states_.begin(); it != device_states_.end();) {
            // Check if device_handle starts with "provider_id/"
            if (it->first.find(provider_id + "/") == 0) {
                carried[it->first] = {it->second.provider_available, it->second.loss_reported,
                                      it->second.unavailable_emitted, it->second.loss_was_transport};
                it = device_states_.erase(it);
            } else {
                ++it;
            }
        }
        provider_outage_log_state_.erase(provider_id);
    }

    // A fresh state for each of this provider's polled devices
    size_t new_device_count = 0;
    std::vector<std::string> listed;

    for (const auto &device : devices) {
        // Only process devices from the specified provider
        if (device.provider_id != provider_id) {
            continue;
        }

        const bool polled =
            std::any_of(device.capabilities.signals_by_id.begin(), device.capabilities.signals_by_id.end(),
                        [](const auto &entry) { return entry.second.is_polled; });
        if (polled) {
            new_device_count++;

            // Initialize empty device state
            DeviceState state;
            state.device_handle = device.get_handle();
            state.last_poll_time = std::chrono::system_clock::now();

            {
                std::lock_guard<std::mutex> lock(mutex_);
                // This rebuild's old state first, else the record of an earlier
                // rebuild that dropped the device while it was lost (#424).
                CarriedReachability prior;
                if (const auto it = carried.find(state.device_handle); it != carried.end()) {
                    prior = it->second;
                } else if (const auto gone = departed_.find(state.device_handle); gone != departed_.end()) {
                    prior = gone->second;
                }
                departed_.erase(state.device_handle);
                state.provider_available = prior.provider_available;
                state.loss_reported = prior.loss_reported;
                state.unavailable_emitted = prior.unavailable_emitted;
                state.loss_was_transport = prior.loss_was_transport;
                device_states_[state.device_handle] = state;
                if (loss_book_ != nullptr) {
                    loss_book_->listed(state.device_handle);
                }
            }
            listed.push_back(state.device_handle);
        }
    }

    // A device the new inventory dropped has no state now, and nothing will
    // report it again: no poll reads it, so no `available: true` can follow a
    // loss already sent for it. Say it is gone, under the lock like the
    // availability edges (#402).
    //
    // A device dropped while unavailable is a transport loss (#801). Provider
    // loss reports no edge (#301) on the promise that the first in-band read
    // after the restart will, but a device the restarted provider no longer
    // lists is never read again: on a dark bus it is the board, not just its
    // provider, that is gone. An outage already reported as a transport loss
    // needs no second edge (#764).
    std::vector<std::pair<std::string, std::uint64_t>> dropped_losses;
    const bool shutting_down = shutting_down_();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto [handle, prior] : carried) {
            if (device_states_.find(handle) == device_states_.end()) {
                emit_device_removed(provider_id, handle.substr(provider_id.size() + 1));
                if (!shutting_down && device_reachability_sink_ && !prior.provider_available &&
                    !(prior.loss_reported && prior.loss_was_transport)) {
                    prior.loss_reported = true;
                    prior.loss_was_transport = true;
                    dropped_losses.emplace_back(handle, ++reachability_edge_seq_);
                }
                // Keep the loss on record, so the device's return is a return
                // edge if it is registered again (#424).
                if (prior.loss_reported) {
                    departed_[handle] = prior;
                }
            }
        }
        if (loss_book_ != nullptr) {
            loss_book_->drop_unlisted(provider_id, listed, shutting_down);
        }
    }

    // Outside the lock, as in poll_device (#285).
    for (const auto &[handle, seq] : dropped_losses) {
        device_reachability_sink_(handle, false, values::Status::Unavailable, seq);
    }

    LOG_INFO("[StateCache] Rebuilt poll configs for " << new_device_count << " devices from provider " << provider_id);
}

void StateCache::mark_provider_lost(const std::string &provider_id) {
    // What poll_once does when it finds the provider unavailable: the devices go
    // unavailable, with a device_availability event, and the sink is not told.
    const bool shutting_down = shutting_down_();
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string prefix = provider_id + "/";
    for (auto &[handle, state] : device_states_) {
        if (handle.rfind(prefix, 0) != 0) {
            continue;
        }
        state.provider_available = false;
        if (!shutting_down && !state.unavailable_emitted) {
            state.unavailable_emitted = true;
            emit_device_availability(provider_id, handle.substr(prefix.size()), false);
        }
        if (loss_book_ != nullptr) {
            loss_book_->provider_lost(handle, shutting_down);
        }
    }
}

void StateCache::start_polling(registry::ProviderRegistry &provider_registry) {
    if (polling_active_) {
        LOG_WARN("[StateCache] Polling already active");
        return;
    }

    if (!initialized_.load(std::memory_order_acquire)) {
        LOG_ERROR("[StateCache] start_polling() called before initialize(); refusing to start");
        return;
    }

    // Every provider the registry holds, and any a poll target names that it
    // does not hold, which poll_provider then reports as not found.
    std::vector<std::string> provider_ids = provider_registry.get_provider_ids();
    const auto targets = poll_targets();
    for (const auto &config : targets->all) {
        if (std::find(provider_ids.begin(), provider_ids.end(), config.provider_id) == provider_ids.end()) {
            provider_ids.push_back(config.provider_id);
        }
    }

    polling_active_ = true;
    LOG_INFO("[StateCache] Polling starting: one thread for each of " << provider_ids.size() << " provider(s)");

    polling_threads_.reserve(provider_ids.size());
    for (const auto &provider_id : provider_ids) {
        polling_threads_.emplace_back([this, provider_id, &provider_registry]() {
            while (polling_active_) {
                const auto poll_start = std::chrono::steady_clock::now();

                // This provider's targets, from the inventory published now. A
                // restart publishes new ones between polls (#1131).
                const auto targets = poll_targets();
                std::vector<const PollConfig *> configs;
                for (const auto &config : targets->all) {
                    if (config.provider_id == provider_id) {
                        configs.push_back(&config);
                    }
                }
                // A provider with no poll targets is not polled, as before.
                if (!configs.empty()) {
                    poll_provider(provider_id, configs, provider_registry);
                }

                const auto poll_duration = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - poll_start);
                const auto sleep_time = poll_interval_ - poll_duration;
                if (sleep_time.count() > 0) {
                    std::this_thread::sleep_for(sleep_time);
                } else {
                    LOG_WARN("[StateCache] Poll of provider " << provider_id << " took longer than interval ("
                                                              << poll_duration.count() << "ms)");
                }
            }
            LOG_INFO("[StateCache] Polling thread for provider " << provider_id << " exited");
        });
    }
}

void StateCache::stop_polling() {
    polling_active_ = false;
    for (auto &thread : polling_threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    polling_threads_.clear();
}

void StateCache::set_poll_gap_limits(std::map<std::string, std::chrono::milliseconds> limits) {
    std::lock_guard<std::mutex> lock(mutex_);
    poll_gap_limits_ = std::move(limits);
}

void StateCache::poll_once(registry::ProviderRegistry &provider_registry) {
    if (!initialized_.load(std::memory_order_acquire)) {
        if (!preinit_poll_warning_emitted_.exchange(true, std::memory_order_relaxed)) {
            LOG_WARN("[StateCache] poll_once() called before initialize(); skipping");
        }
        return;
    }

    const auto targets = poll_targets();

    // Group poll targets by provider so one availability decision can cover all
    // devices exposed by the same provider process and outage logging stays
    // provider-scoped instead of repeating per device.
    std::unordered_map<std::string, std::vector<const PollConfig *>> configs_by_provider;
    configs_by_provider.reserve(targets->all.size());
    for (const auto &config : targets->all) {
        configs_by_provider[config.provider_id].push_back(&config);
    }

    for (const auto &[provider_id, configs] : configs_by_provider) {
        poll_provider(provider_id, configs, provider_registry);
    }
}

void StateCache::poll_provider(const std::string &provider_id, const std::vector<const PollConfig *> &configs,
                               registry::ProviderRegistry &provider_registry) {
    auto mark_provider_devices_unavailable = [&]() {
        // Providers exiting under a stop are the shutdown, not a loss (#350).
        const bool shutting_down = shutting_down_();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto *cfg : configs) {
                const std::string handle = cfg->provider_id + "/" + cfg->device_id;
                auto state_it = device_states_.find(handle);
                if (state_it != device_states_.end()) {
                    state_it->second.provider_available = false;
                    if (!shutting_down && !state_it->second.unavailable_emitted) {
                        state_it->second.unavailable_emitted = true;
                        emit_device_availability(cfg->provider_id, cfg->device_id, false);
                    }
                    if (loss_book_ != nullptr) {
                        loss_book_->provider_lost(handle, shutting_down);
                    }
                }
            }
        }
    };

    auto track_outage_and_maybe_log = [&](bool provider_missing) {
        const auto now = std::chrono::steady_clock::now();
        bool should_log = false;
        bool transitioned = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto &state = provider_outage_log_state_[provider_id];
            transitioned = !state.in_outage || state.provider_missing != provider_missing;
            const bool interval_elapsed = (state.last_log_time == std::chrono::steady_clock::time_point{}) ||
                                          (now - state.last_log_time >= kOutageLogInterval);

            if (transitioned || interval_elapsed) {
                should_log = true;
                state.last_log_time = now;
            }

            state.in_outage = true;
            state.provider_missing = provider_missing;
        }

        if (!should_log) {
            return;
        }

        const char *condition = provider_missing ? "not found" : "not available";
        if (transitioned) {
            LOG_WARN("[StateCache] Provider " << provider_id << " " << condition
                                              << "; polling paused for provider devices");
        } else {
            LOG_WARN("[StateCache] Provider " << provider_id << " still " << condition << " (rate-limited warning)");
        }
    };

    auto clear_outage_and_maybe_log_recovery = [&]() {
        bool recovered = false;
        bool was_missing = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = provider_outage_log_state_.find(provider_id);
            if (it != provider_outage_log_state_.end() && it->second.in_outage) {
                recovered = true;
                was_missing = it->second.provider_missing;
                provider_outage_log_state_.erase(it);
            }
        }
        if (recovered) {
            LOG_INFO("[StateCache] Provider " << provider_id << " recovered from "
                                              << (was_missing ? "missing" : "unavailable") << "; resuming polling");
        }
    };

    auto provider = provider_registry.get_provider(provider_id);
    if (!provider) {
        track_outage_and_maybe_log(true);
        mark_provider_devices_unavailable();
        return;
    }

    if (!provider->is_available()) {
        track_outage_and_maybe_log(false);
        mark_provider_devices_unavailable();
        return;
    }

    clear_outage_and_maybe_log_recovery();

    for (const auto *cfg : configs) {
        const bool read_ok = poll_device(cfg->provider_id, cfg->device_id, cfg->signal_ids, *provider);
        note_read_gap(provider_id, cfg->provider_id + "/" + cfg->device_id, read_ok);
    }
}

void StateCache::note_read_gap(const std::string &provider_id, const std::string &device_handle, bool read_ok) {
    // What a device's command watchdog sees is the time between two frames to
    // it, and a successful read is one. Measured per device, between two
    // successful polls, so it includes a wait behind a slow call (#831). A
    // failed read ends the measurement: a dark bus is not a slow poll, and the
    // device-loss latch already covers it.
    const auto now = std::chrono::steady_clock::now();
    std::optional<std::string> warning;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!read_ok) {
            last_good_read_.erase(device_handle);
            return;
        }
        const auto previous = last_good_read_.find(device_handle);
        const auto limit = poll_gap_limits_.find(provider_id);
        if (previous != last_good_read_.end() && limit != poll_gap_limits_.end()) {
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - previous->second);
            auto &last_warning = last_gap_warning_[provider_id];
            if (gap > limit->second &&
                (last_warning == std::chrono::steady_clock::time_point{} || now - last_warning >= kOutageLogInterval)) {
                last_warning = now;
                warning = std::format(
                    "[StateCache] {} went {} ms between successful reads, over {} ms, three quarters of the shortest "
                    "command watchdog timeout {}'s devices report; a gap past the timeout trips that watchdog",
                    device_handle, gap.count(), limit->second.count(), provider_id);
            }
        }
        last_good_read_[device_handle] = now;
    }
    if (warning) {
        LOG_WARN(*warning);
    }
}

void StateCache::poll_device_now(const std::string &device_handle, registry::ProviderRegistry &provider_registry,
                                 provider::Priority priority) {
    if (!initialized_.load(std::memory_order_acquire)) {
        if (!preinit_poll_warning_emitted_.exchange(true, std::memory_order_relaxed)) {
            LOG_WARN("[StateCache] poll_device_now() called before initialize(); skipping");
        }
        return;
    }

    // This device's targets, found in place, not by copying every one (#1131).
    const auto targets = poll_targets();
    if (const auto found = targets->by_handle.find(device_handle); found != targets->by_handle.end()) {
        const PollConfig &config = targets->all[found->second];
        auto provider = provider_registry.get_provider(config.provider_id);
        if (provider && provider->is_available()) {
            poll_device(config.provider_id, config.device_id, config.signal_ids, *provider, priority);
        }
        return;
    }

    LOG_WARN("[StateCache] No poll config found for " << device_handle);
}

bool StateCache::poll_device(const std::string &provider_id, const std::string &device_id,
                             const std::vector<std::string> &signal_ids, provider::ProviderSession &provider,
                             provider::Priority priority) {
    std::string device_handle = provider_id + "/" + device_id;

    // Call ReadSignals. `failure` is THIS read's code and message, not the
    // provider's shared last-value fields: the sink below classifies the loss
    // by the code, and a concurrent RPC on another thread (a health probe, a
    // tree call) could overwrite the shared fields between the read returning
    // and us looking. That is the difference between the latch engaging and
    // the impeller restarting on its own, and between logging this read's
    // error and another exchange's (#950).
    auto read = provider.read(device_id, signal_ids, priority);
    if (!read) {
        const provider::ExchangeError &failure = read.error();
        // On a stop, the providers are signalled together with the runtime
        // (systemd's default KillMode=control-group) and exit under this loop.
        // A failed read then is the shutdown, not a device fault: it is not
        // an ERROR and not a device loss (#350).
        const bool shutting_down = shutting_down_();
        if (shutting_down) {
            LOG_DEBUG("[StateCache] ReadSignals failed for " << device_id << " during shutdown: " << failure.message);
        } else {
            log_read_failure(provider_id, device_id, failure.message);
        }

        // In-band or out-of-band? An in-band failure means the PROVIDER
        // answered and reported that the DEVICE did not -- the session stays
        // healthy. An out-of-band failure means the provider itself did not
        // answer: it crashed or its pipe broke, and the handle has marked its
        // session unhealthy, or it said nothing in time, which one time or two
        // leaves the session usable (`no_reply`, #986). Only the first is a
        // device loss. The second is
        // provider loss, the same event `mark_provider_devices_unavailable`
        // handles when the poll loop notices it first, and it is reported the
        // same way: the device goes unavailable, the sink is not told. Devices
        // did not lose power because their provider did, and a supervised
        // restart must not force an operator re-arm. This keeps the outcome
        // independent of which thread happened to notice the provider die.
        const bool provider_lost = failure.no_reply || !provider.is_available();

        // A failed read invalidates the last successful snapshot for this
        // device. Clearing the signal set prevents consumers from interpreting
        // stale values as current while the provider is unavailable.
        // The loss edge is "first in-band failure since the sink was last told
        // this device was back", tracked by loss_reported -- NOT by
        // provider_available, which provider loss also clears without a sink
        // call. A board that is dark when its provider dies must still latch
        // on the first in-band failure after the provider comes back. A
        // further loss edge follows if the outage worsens to a transport
        // failure (#764).
        bool report_loss = false;
        std::uint64_t loss_seq = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = device_states_.find(device_handle);
            if (it != device_states_.end()) {
                it->second.provider_available = false;
                it->second.signals.clear();
                if (!shutting_down && !it->second.unavailable_emitted) {
                    it->second.unavailable_emitted = true;
                    emit_device_availability(provider_id, device_id, false);
                }
                // One edge per outage, plus one more if the outage worsens to a
                // transport failure: the latch ignores a non-transport loss, so
                // an outage that began with one must still reach it (#764).
                const bool transport = is_transport_failure(failure.code);
                if (!shutting_down && !provider_lost && device_reachability_sink_ &&
                    (!it->second.loss_reported || (transport && !it->second.loss_was_transport))) {
                    it->second.loss_reported = true;
                    it->second.loss_was_transport = transport;
                    report_loss = true;
                    loss_seq = ++reachability_edge_seq_;
                }
                if (loss_book_ != nullptr) {
                    if (provider_lost) {
                        loss_book_->provider_lost(device_handle, shutting_down);
                    } else {
                        loss_book_->read_failed(device_handle, failure.code, shutting_down);
                    }
                }
            }
        }

        // Dispatched OUTSIDE the lock (#285): the consumer's handler issues
        // safe-state calls, which re-enter this class via CallRouter's post-call
        // poll. Notifying under `mutex_` would self-deadlock. `loss_seq` lets
        // the consumer drop this edge if a newer one reached it first (#403).
        if (report_loss) {
            device_reachability_sink_(device_handle, false, failure.code, loss_seq);
        }

        return false;
    }

    log_read_recovery(device_handle);

    // Update cache (with change detection and event emission)
    update_device_state(device_handle, provider_id, device_id, read.value());

    return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void StateCache::log_read_failure(const std::string &provider_id, const std::string &device_id,
                                  const std::string &message) {
    const std::string device_handle = provider_id + "/" + device_id;
    bool is_new = false;
    std::uint64_t counted = 0;
    std::chrono::duration<double> counted_time{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = read_log_clock_();
        auto &state = read_failure_log_state_[device_handle];
        const bool starts_outage = state.failed_reads == 0;
        if (starts_outage) {
            state.first_failure = now;
        }
        ++state.failed_reads;
        ++state.uncounted;

        // One not seen for an interval is new again, unless this outage is
        // still failing with it: polls can be further apart than that.
        std::erase_if(state.messages, [&](const auto &entry) {
            return (starts_outage || entry.first != message) && now - entry.second >= kReadFailureLogInterval;
        });
        if (const auto known = state.messages.find(message); known != state.messages.end()) {
            known->second = now;
        } else if (state.messages.size() < kMaxReadFailureMessages) {
            state.messages.emplace(message, now);
            is_new = true;
        }

        if (!is_new && now - state.last_log_time < kReadFailureLogInterval) {
            return;
        }
        counted = std::exchange(state.uncounted, 0);
        counted_time = now - std::exchange(state.uncounted_since, now);
        state.last_log_time = now;
        state.logged = true;
    }

    std::string count;
    if (!is_new || counted > 1) {
        count = std::format(" (latest of {} failed read(s) in the last {:.1f} s)", counted, counted_time.count());
    }
    if (is_new) {
        LOG_ERROR("[StateCache] ReadSignals failed for " << device_id << ": " << message << count);
    } else {
        LOG_ERROR("[StateCache] ReadSignals failed again for " << device_handle << ": " << message << count);
    }
}

void StateCache::log_read_recovery(const std::string &device_handle) {
    std::uint64_t failed_reads = 0;
    std::chrono::duration<double> gone{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = read_failure_log_state_.find(device_handle);
        if (it == read_failure_log_state_.end()) {
            return;
        }
        auto &state = it->second;
        failed_reads = std::exchange(state.failed_reads, 0);
        const bool logged = std::exchange(state.logged, false);
        const auto now = read_log_clock_();
        if (failed_reads == 0 || (!logged && now - state.first_failure < kLongReadOutage)) {
            return;
        }
        gone = now - state.first_failure;
        // This line counts the outage's reads. If a shorter one before it left
        // some, all of them wait for the next failure that is logged.
        if (state.uncounted <= failed_reads) {
            state.uncounted = 0;
            state.uncounted_since = now;
        }
    }
    LOG_INFO(std::format("[StateCache] {} is read again after {:.1f} s and {} failed read(s)", device_handle,
                         gone.count(), failed_reads));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void StateCache::update_device_state(const std::string &device_handle, const std::string &provider_id,
                                     const std::string &device_id, const std::vector<provider::Sample> &samples) {
    // Collect events to emit outside lock
    struct PendingEvent {
        std::string signal_id;
        values::Value value;
        values::Quality quality;
    };
    std::vector<PendingEvent> pending_events;
    bool report_return = false;
    std::uint64_t return_seq = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = device_states_.find(device_handle);
        if (it == device_states_.end()) {
            LOG_WARN("[StateCache] Device state not found: " << device_handle);
            return;
        }

        auto &state = it->second;
        state.last_poll_time = std::chrono::system_clock::now();
        state.provider_available = true;
        if (state.unavailable_emitted) {
            state.unavailable_emitted = false;
            // Before this read's state_update events, which go out below.
            emit_device_availability(provider_id, device_id, true);
        }
        if (state.loss_reported) {
            state.loss_reported = false;
            state.loss_was_transport = false;
            report_return = true;
            return_seq = ++reachability_edge_seq_;
        }
        if (loss_book_ != nullptr) {
            loss_book_->read_succeeded(device_handle);
        }

        // Update signal values with change detection
        for (const auto &sample : samples) {
            const std::string &signal_id = sample.signal_id;
            const values::Value &new_value = sample.value;
            const values::Quality new_quality = sample.quality;

            // Check for existing value
            auto sig_it = state.signals.find(signal_id);
            bool is_new = (sig_it == state.signals.end());

            // Detect changes
            bool val_changed = is_new || values::value_changed(sig_it->second.value, new_value);
            bool qual_changed = is_new || sig_it->second.quality != new_quality;

            // Update cached value
            CachedSignalValue cached;
            cached.value = new_value;
            cached.quality = new_quality;

            cached.timestamp = sample.timestamp.value_or(std::chrono::system_clock::now());

            state.signals[signal_id] = cached;

            // Queue event if value or quality changed
            if (val_changed || qual_changed) {
                pending_events.push_back({signal_id, new_value, new_quality});
            }
        }
    }  // Release mutex before emitting events

    // Emit events outside critical section
    for (const auto &pending : pending_events) {
        emit_state_update(provider_id, device_id, pending.signal_id, pending.value, pending.quality);
    }

    // Reachability edge, dispatched outside the lock for the same reason as the
    // loss edge: the consumer re-issues safe state for a returning device, and
    // that call path re-enters this class.
    if (report_return && device_reachability_sink_) {
        device_reachability_sink_(device_handle, true, values::Status::Ok, return_seq);
    }
}

void StateCache::emit_state_update(const std::string &provider_id, const std::string &device_id,
                                   const std::string &signal_id, const values::Value &value, values::Quality quality) {
    if (!event_emitter_) {
        return;  // No emitter attached, skip
    }

    // Create and emit event (event_id assigned by emitter)
    auto event =
        events::StateUpdateEvent::create(0,  // event_id assigned by emitter
                                         provider_id, device_id, signal_id, value, events::to_event_quality(quality));

    event_emitter_->emit(event);
}

// Called WITH `mutex_` held, unlike the other emits. The edge is decided under
// the lock, and the poll thread and a post-call poll_device_now() can decide
// opposite edges for the same device back to back; emitting after unlocking
// let the second reach subscribers first, leaving them with the opposite of
// the cache (#300). Lock order is StateCache::mutex_ -> EventEmitter::mutex_
// -> SubscriberQueue::mutex_, as the documented hierarchy allows: emit() only
// assigns an id, matches filters and does a non-blocking drop-oldest push,
// and runs no subscriber code, so nothing in it re-enters this class.
void StateCache::emit_device_availability(const std::string &provider_id, const std::string &device_id,
                                          bool available) {
    if (!event_emitter_) {
        return;
    }

    events::DeviceAvailabilityEvent event;
    event.event_id = 0;  // assigned by emitter
    event.provider_id = provider_id;
    event.device_id = device_id;
    event.available = available;
    event.timestamp_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();

    event_emitter_->emit(event);
}

void StateCache::emit_device_removed(const std::string &provider_id, const std::string &device_id) {
    if (!event_emitter_) {
        return;
    }

    events::DeviceRemovedEvent event;
    event.event_id = 0;  // assigned by emitter
    event.provider_id = provider_id;
    event.device_id = device_id;
    event.timestamp_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();

    event_emitter_->emit(event);
}

std::shared_ptr<DeviceState> StateCache::get_device_state(const std::string &device_handle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = device_states_.find(device_handle);
    if (it == device_states_.end()) {
        LOG_DEBUG("[StateCache] get_device_state: " << device_handle << " not found");
        return nullptr;
    }

    LOG_DEBUG("[StateCache] get_device_state: " << device_handle << " found (signals=" << it->second.signals.size()
                                                << ")");
    // Return copy as shared_ptr for thread safety
    return std::make_shared<DeviceState>(it->second);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::shared_ptr<CachedSignalValue> StateCache::get_signal_value(const std::string &device_handle,
                                                                const std::string &signal_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = device_states_.find(device_handle);
    if (it == device_states_.end()) {
        return nullptr;
    }

    auto sig_it = it->second.signals.find(signal_id);
    if (sig_it == it->second.signals.end()) {
        return nullptr;
    }

    // Return copy as shared_ptr for thread safety
    return std::make_shared<CachedSignalValue>(sig_it->second);
}

size_t StateCache::device_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_states_.size();
}

}  // namespace state
}  // namespace anolis

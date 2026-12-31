#pragma once

/**
 * @file heartbeat_sender.hpp
 * @brief Tells one provider that the runtime makes progress (#987).
 *
 * Stage 1 of the controller-loss RFC: the provider is put in the observe
 * regime, where it reports that no heartbeat came in time and changes no
 * output. A heartbeat goes out only while the runtime makes progress, so a
 * stalled tick or main loop shows as a loss although the polls go on.
 */

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "provider/provider_session.hpp"

namespace anolis {
namespace provider {

/** @brief The median, 99th percentile and largest of a duration, over the last samples taken. */
class DurationSamples {
public:
    void add(std::chrono::microseconds value);
    /** @brief "median 1.2 ms, p99 3.4 ms, max 5.6 ms", or "none". The largest is over all samples. */
    std::string summary() const;

private:
    static constexpr std::size_t kKept = 4096;
    std::vector<std::chrono::microseconds> kept_;
    std::size_t next_ = 0;
    std::chrono::microseconds largest_{0};
};

/**
 * @brief One provider's heartbeats, on a thread of their own.
 *
 * A thread for each provider, so one that does not answer delays no other's.
 */
class HeartbeatSender {
public:
    /** @brief The session to use now: a restart replaces it. Null when there is none. */
    using Session = std::function<std::shared_ptr<ProviderSession>()>;
    /** @brief Why the runtime makes no progress now, or nothing when it does. */
    using Stalled = std::function<std::optional<std::string>()>;

    /** @brief A heartbeat goes out every third of `heartbeat_timeout`. */
    HeartbeatSender(std::string provider_id, std::chrono::milliseconds heartbeat_timeout, Session session,
                    Stalled stalled);
    ~HeartbeatSender();
    HeartbeatSender(const HeartbeatSender &) = delete;
    HeartbeatSender &operator=(const HeartbeatSender &) = delete;

    void start();
    /** @brief Send nothing more. An exchange in progress is still finished; does not wait for it. */
    void request_stop();
    /** @brief request_stop(), then wait for the thread, and log what was measured. */
    void stop();

private:
    void loop();
    bool stopping();
    // One look: arm a new session, or send the heartbeat that is due.
    void step();
    void observe(const std::shared_ptr<ProviderSession> &session);
    void beat(const std::shared_ptr<ProviderSession> &session);
    void not_sent(const std::shared_ptr<ProviderSession> &session, const ExchangeError &error);
    void note_stall(const std::optional<std::string> &why);
    void log_measurements() const;

    const std::string provider_id_;
    const std::chrono::milliseconds heartbeat_timeout_;
    const std::chrono::milliseconds interval_;
    const Session session_;
    const Stalled stalled_;
    const DispatchCheck may_send_;

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;  // under mutex_
    std::thread thread_;

    // The sender's thread only, until it has been joined.
    std::weak_ptr<ProviderSession> asked_;     // the session `due_` is for
    std::weak_ptr<ProviderSession> observed_;  // the session that observes this runtime
    std::weak_ptr<ProviderSession> refused_;   // one that answered with an error, not asked again
    std::chrono::steady_clock::time_point due_;
    std::optional<std::chrono::steady_clock::time_point> last_written_;
    std::optional<std::chrono::steady_clock::time_point> stalled_since_;
    std::uint64_t answered_ = 0;
    std::uint64_t missed_ = 0;
    std::uint64_t held_back_ = 0;  // not sent, since too many had no answer
    std::uint64_t losses_ = 0;
    DurationSamples intervals_;
    DurationSamples queue_waits_;
    DurationSamples writes_;
    DurationSamples replies_;
};

}  // namespace provider
}  // namespace anolis

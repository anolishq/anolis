#pragma once

/**
 * @file health_reports.hpp
 * @brief Asks the providers for their health without waiting for one that hangs (#454).
 */

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "provider/provider_session.hpp"

namespace anolis {
namespace health {

/** @brief How long a request waits for a provider's health report, unless that provider is known to need longer (#454).
 */
inline constexpr std::chrono::milliseconds kHealthReportWait{1000};

/** @brief How many of a provider's last answers say how long to wait for the next (#454). */
inline constexpr std::size_t kAnswersRemembered = 5;

/**
 * @brief The providers' own health reports, asked for on threads of their own.
 *
 * All are asked together, and each request waits kHealthReportWait for them, or
 * twice as long as the slowest of a provider's last answers took when that is
 * longer. So one that is slow and well has a report, unless it is slower than it
 * was before: on its first question, and when an answer takes more than twice
 * the longest one remembered. A question without an answer forgets them.
 *
 * A request takes the answers of the questions it waited for and no others: a
 * provider that has begun to hang has none, and another request's question
 * changes nothing for this one. Requests that come while a provider is being
 * asked share that question, so it is asked one at a time. The question keeps
 * the provider's own timeout and its place in the count of missed replies; only
 * the request stops waiting. Safe to call from several threads.
 */
class HealthReports {
public:
    using Sessions = std::map<std::string, std::shared_ptr<provider::ProviderSession>>;

    explicit HealthReports(std::chrono::milliseconds wait = kHealthReportWait) : wait_(wait) {}
    ~HealthReports() { stop(); }
    HealthReports(const HealthReports &) = delete;
    HealthReports &operator=(const HealthReports &) = delete;

    /** @brief The report of each of `sessions` that gave one in time, by provider id. */
    std::map<std::string, provider::ProviderReport> ask(const Sessions &sessions);

    /** @brief Ask nothing more, and wait for the questions in progress. Keeps no session. */
    void stop();

private:
    using Duration = std::chrono::steady_clock::duration;

    struct Question {
        explicit Question(std::shared_ptr<provider::ProviderSession> asked) : session(std::move(asked)) {}
        std::shared_ptr<provider::ProviderSession> session;  // until it ends
        bool ended = false;
        std::optional<provider::ProviderReport> report;
    };
    struct Provider {
        std::thread asking;
        std::shared_ptr<Question> question;                   // the last one; it may have ended
        std::weak_ptr<provider::ProviderSession> asked_last;  // whom it was for
        std::deque<Duration> took;                            // the last answers, at most kAnswersRemembered
    };

    // Under mutex_. Starts a question; false when no thread could be had.
    bool start_asking(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session);
    // The question itself, on its own thread.
    void answer(Provider &provider, const std::shared_ptr<Question> &question);

    const std::chrono::milliseconds wait_;
    std::mutex mutex_;
    std::condition_variable answered_;
    bool stopped_ = false;
    std::map<std::string, Provider> providers_;  // an entry stays where it is, for its thread
};

}  // namespace health
}  // namespace anolis

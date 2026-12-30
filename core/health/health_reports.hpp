#pragma once

/**
 * @file health_reports.hpp
 * @brief Asks the providers for their health without waiting for one that hangs (#454).
 */

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "provider/provider_session.hpp"

namespace anolis {
namespace health {

/** @brief How long a request waits for a provider's health report, unless that provider is known to need longer (#454).
 */
inline constexpr std::chrono::milliseconds kHealthReportWait{1000};

/**
 * @brief The providers' own health reports, asked for on threads of their own.
 *
 * All are asked together, and each request waits kHealthReportWait for them. For
 * a provider whose last answer took longer it waits twice as long as that one
 * took, so one that is slow and well has a report from its second question on.
 * After a question without an answer it is back to kHealthReportWait. A report
 * is never an earlier question's: a provider that has begun to hang has none.
 *
 * The question itself keeps the provider's own timeout and its place in the
 * count of missed replies. Only the request stops waiting. Requests that come
 * while a provider is being asked share that question, so it is asked one at a
 * time. Safe to call from several threads.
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
    struct Provider {
        std::thread asking;
        bool being_asked = false;
        std::uint64_t answers = 0;  // how many questions have ended, answered or not
        // Of the last question that ended:
        std::weak_ptr<provider::ProviderSession> session;
        std::optional<provider::ProviderReport> report;
        // How long the last answer took; zero after a question without one.
        std::chrono::steady_clock::duration took{0};
    };

    // Under mutex_. Starts a question; false when no thread could be had.
    bool start_asking(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session);
    // The question itself, on its own thread.
    void answer(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session);

    const std::chrono::milliseconds wait_;
    std::mutex mutex_;
    std::condition_variable answered_;
    bool stopped_ = false;
    std::map<std::string, Provider> providers_;  // an entry stays where it is, for its thread
};

}  // namespace health
}  // namespace anolis

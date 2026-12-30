#pragma once

/**
 * @file health_reports.hpp
 * @brief Asks the providers for their health without waiting for one that hangs (#454).
 */

#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "provider/provider_session.hpp"

namespace anolis {
namespace health {

/** @brief How long a request for the providers' health waits for their reports, all together (#454). */
inline constexpr std::chrono::milliseconds kHealthReportsWait{1000};

/** @brief How old a report may be that came too late for the request that asked for it (#454). */
inline constexpr std::chrono::seconds kLateReportMaxAge{30};

/**
 * @brief The providers' own health reports, asked for on threads of their own.
 *
 * A provider that hangs is asked once at a time, and the question keeps the
 * provider's own timeout and its place in the count of missed replies. Only the
 * request stops waiting. A report that came too late for the request that asked
 * goes to those of the next kLateReportMaxAge that get no newer one, so a provider
 * that always needs longer still has one. One that came in time is not used again:
 * a provider that has begun to hang must not look well.
 *
 * Shared by the HTTP endpoint and the telemetry task, so both ask at most one
 * question of a provider between them. Safe to call from several threads.
 */
class HealthReports {
public:
    using Sessions = std::map<std::string, std::shared_ptr<provider::ProviderSession>>;

    explicit HealthReports(std::chrono::milliseconds wait = kHealthReportsWait) : wait_(wait) {}
    ~HealthReports() { stop(); }
    HealthReports(const HealthReports &) = delete;
    HealthReports &operator=(const HealthReports &) = delete;

    /** @brief The report of each of `sessions` that has one, by provider id, within the wait. */
    std::map<std::string, provider::ProviderReport> ask(const Sessions &sessions);

    /** @brief Ask nothing more, and wait for the questions in progress. */
    void stop();

private:
    struct Provider {
        std::thread asking;
        bool answered = true;                                // no question is in progress
        std::shared_ptr<provider::ProviderSession> session;  // the last one asked
        std::optional<provider::ProviderReport> report;      // its last report
        std::chrono::steady_clock::time_point reported_at;
        bool in_time = false;  // a request that waited for it got it
    };

    const std::chrono::milliseconds wait_;
    std::mutex mutex_;
    std::condition_variable answered_;
    bool stopped_ = false;
    std::map<std::string, Provider> providers_;  // a node stays where it is, for its thread
};

}  // namespace health
}  // namespace anolis

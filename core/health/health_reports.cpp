#include "health/health_reports.hpp"

#include <algorithm>
#include <exception>
#include <system_error>
#include <utility>
#include <vector>

#include "health/health_snapshot.hpp"
#include "logging/logger.hpp"

namespace anolis {
namespace health {

std::map<std::string, provider::ProviderReport> HealthReports::ask(const Sessions &sessions) {
    struct Awaited {
        const std::string *provider_id;
        Provider *provider;
        std::shared_ptr<provider::ProviderSession> session;
        std::uint64_t answers;  // before the question this request waits for ends
        std::chrono::steady_clock::time_point until;
    };
    const auto asked_at = std::chrono::steady_clock::now();
    std::vector<Awaited> awaited;

    std::unique_lock<std::mutex> lock(mutex_);
    if (stopped_) {
        return {};
    }
    for (const auto &[provider_id, session] : sessions) {
        Provider &provider = providers_[provider_id];
        if (!provider.being_asked && !start_asking(provider, session)) {
            continue;
        }
        const auto wait = std::max<std::chrono::steady_clock::duration>(wait_, 2 * provider.took);
        awaited.push_back({&provider_id, &provider, session, provider.answers, asked_at + wait});
    }

    std::map<std::string, provider::ProviderReport> reports;
    for (const auto &one : awaited) {
        // All waits run from `asked_at`, so together they last as long as the longest.
        const bool ended = answered_.wait_until(lock, one.until, [&] { return one.provider->answers != one.answers; });
        // One asked of a session that has been replaced since is not this one's.
        if (ended && one.provider->report && one.provider->session.lock() == one.session) {
            reports[*one.provider_id] = *one.provider->report;
        }
    }
    return reports;
}

bool HealthReports::start_asking(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session) {
    if (provider.asking.joinable()) {
        provider.asking.join();  // its question has ended, which was its last use of the lock
    }
    try {
        // It cannot end its question before this returns: that takes the lock.
        provider.asking = std::thread([this, &provider, session] { answer(provider, session); });
    } catch (const std::system_error &e) {
        LOG_WARN("[Health] Could not start a thread to ask a provider for its health: " << e.what());
        return false;
    }
    provider.being_asked = true;
    return true;
}

void HealthReports::answer(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session) {
    const auto began = std::chrono::steady_clock::now();
    std::optional<provider::ProviderReport> report;
    bool asked = true;  // not when its session stayed busy, which says nothing about its answers
    try {
        auto read = session->health(kGetHealthSessionWait);
        if (read) {
            report = std::move(read.value());
        } else {
            asked = read.error().may_have_been_written;
        }
    } catch (const std::exception &e) {
        LOG_ERROR("[Health] Asking a provider for its health failed: " << e.what());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (report) {
        provider.took = std::chrono::steady_clock::now() - began;
    } else if (asked) {
        provider.took = std::chrono::steady_clock::duration{0};
    }
    provider.report = std::move(report);
    provider.session = session;
    provider.being_asked = false;
    ++provider.answers;
    answered_.notify_all();
}

void HealthReports::stop() {
    std::vector<std::thread> asking;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        for (auto &[provider_id, provider] : providers_) {
            if (provider.asking.joinable()) {
                asking.push_back(std::move(provider.asking));
            }
        }
    }
    for (auto &thread : asking) {
        thread.join();
    }
}

}  // namespace health
}  // namespace anolis

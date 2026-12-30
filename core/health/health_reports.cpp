#include "health/health_reports.hpp"

#include <utility>
#include <vector>

#include "health/health_snapshot.hpp"

namespace anolis {
namespace health {

std::map<std::string, provider::ProviderReport> HealthReports::ask(const Sessions &sessions) {
    const auto asked_at = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopped_) {
        return {};
    }
    for (const auto &[provider_id, session] : sessions) {
        Provider &provider = providers_[provider_id];
        if (!provider.answered) {
            continue;  // still being asked, for another request
        }
        if (provider.asking.joinable()) {
            provider.asking.join();  // it has set `answered`, its last act but giving up the lock
        }
        if (provider.session != session) {
            provider.session = session;
            provider.report.reset();  // a replaced provider's
        }
        provider.answered = false;
        provider.asking = std::thread([this, &provider, session] {
            auto read = session->health(kGetHealthSessionWait);
            std::lock_guard<std::mutex> answer(mutex_);
            if (read) {
                provider.report = std::move(read.value());
                provider.reported_at = std::chrono::steady_clock::now();
                provider.in_time = false;
            }
            provider.answered = true;
            answered_.notify_all();
        });
    }
    answered_.wait_until(lock, asked_at + wait_, [&] {
        for (const auto &[provider_id, session] : sessions) {
            if (!providers_[provider_id].answered) {
                return false;
            }
        }
        return true;
    });

    std::map<std::string, provider::ProviderReport> reports;
    for (const auto &[provider_id, session] : sessions) {
        Provider &provider = providers_[provider_id];
        if (!provider.report || provider.session != session) {
            continue;
        }
        // A late one from before this request only stands in for an answer that
        // is still to come: a provider that answered with an error has none.
        const bool newer = provider.reported_at >= asked_at;
        const bool late =
            !provider.answered && !provider.in_time && asked_at - provider.reported_at <= kLateReportMaxAge;
        provider.in_time = provider.in_time || newer;
        if (newer || late) {
            reports[provider_id] = *provider.report;
        }
    }
    return reports;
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

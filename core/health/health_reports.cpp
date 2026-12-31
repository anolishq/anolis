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
        std::shared_ptr<Question> question;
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
        const bool being_asked = provider.question != nullptr && !provider.question->ended;
        if (being_asked ? provider.asked_last.lock() != session : !start_asking(provider, session)) {
            continue;  // still asking the one this replaced, or no thread to ask with
        }
        Duration wait = wait_;
        for (const auto &took : provider.took) {
            wait = std::max(wait, 2 * took);
        }
        awaited.push_back({&provider_id, provider.question, asked_at + wait});
    }

    std::map<std::string, provider::ProviderReport> reports;
    for (const auto &one : awaited) {
        // All waits run from `asked_at`, so together they last as long as the longest.
        if (!answered_.wait_until(lock, one.until, [&] { return one.question->ended; })) {
            continue;
        }
        if (const auto &report = one.question->report; report.has_value()) {
            reports.emplace(*one.provider_id, *report);
        }
    }
    return reports;
}

bool HealthReports::start_asking(Provider &provider, const std::shared_ptr<provider::ProviderSession> &session) {
    if (provider.asking.joinable()) {
        provider.asking.join();  // its question has ended, which was its last use of the lock
    }
    const auto question = std::make_shared<Question>(session);
    try {
        // It cannot end its question before this returns: that takes the lock.
        provider.asking = std::thread([this, &provider, question] { answer(provider, question); });
    } catch (const std::system_error &e) {
        LOG_WARN("[Health] Could not start a thread to ask a provider for its health: " << e.what());
        return false;
    }
    if (provider.asked_last.lock() != session) {
        provider.took.clear();  // a replaced provider's
    }
    provider.asked_last = session;
    provider.question = question;
    return true;
}

void HealthReports::answer(Provider &provider, const std::shared_ptr<Question> &question) {
    const auto began = std::chrono::steady_clock::now();
    std::optional<provider::ProviderReport> report;
    bool asked = true;  // not when its session stayed busy, which says nothing about its answers
    try {
        auto read = question->session->health(kGetHealthSessionWait);
        if (read) {
            report = std::move(read.value());
        } else {
            asked = read.error().may_have_been_written;
        }
    } catch (const std::exception &e) {
        LOG_ERROR("[Health] Asking a provider for its health failed: " << e.what());
    }
    std::shared_ptr<provider::ProviderSession> done_with;  // given up once the lock is
    std::lock_guard<std::mutex> lock(mutex_);
    if (report) {
        provider.took.push_back(std::chrono::steady_clock::now() - began);
        if (provider.took.size() > kAnswersRemembered) {
            provider.took.pop_front();
        }
    } else if (asked) {
        provider.took.clear();
    }
    question->report = std::move(report);
    question->ended = true;
    done_with.swap(question->session);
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

// Asking providers for their health without waiting for one that hangs (#454).

#include "health/health_reports.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using anolis::health::HealthReports;
using anolis::provider::ProviderReport;
using anolis::provider::Result;
using Clock = std::chrono::steady_clock;

namespace {

// Answers a health request when told to, with a report that says which it was.
class Provider : public anolis::provider::ProviderSession {
public:
    bool is_available() const override { return true; }
    Result<std::vector<anolis::provider::Sample>> read(const std::string &, const std::vector<std::string> &,
                                                       anolis::provider::Priority) override {
        return std::vector<anolis::provider::Sample>{};
    }
    Result<anolis::provider::Done> call(const std::string &, const anolis::values::FunctionSpec &,
                                        const std::map<std::string, anolis::values::Value> &,
                                        const anolis::provider::DispatchCheck &, anolis::provider::Priority) override {
        return anolis::provider::Done{};
    }
    Result<ProviderReport> health(std::optional<std::chrono::milliseconds>) override {
        const int number = ++asked;
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return !hung_; });
        if (fails) {
            return anolis::provider::ExchangeError{anolis::values::Status::Internal, "no"};
        }
        ProviderReport report;
        report.message = std::to_string(number);
        ++answered;
        return report;
    }
    void hang(bool hung) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hung_ = hung;
        }
        changed_.notify_all();
    }

    std::atomic<int> asked{0};
    std::atomic<int> answered{0};
    std::atomic<bool> fails{false};

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool hung_ = false;
};

bool eventually(const std::function<bool()> &holds) {
    for (int i = 0; i < 5000; ++i) {
        if (holds()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

// Asks `provider`, which answers only once this request has given up.
void leave_a_late_report(HealthReports &reports, const std::shared_ptr<Provider> &provider) {
    provider->hang(true);
    EXPECT_TRUE(reports.ask({{"a", provider}}).empty());
    provider->hang(false);
    ASSERT_TRUE(eventually([&] { return provider->answered == 1; }));
    std::this_thread::sleep_for(100ms);  // its thread has yet to hand it in
}

}  // namespace

TEST(HealthReportsTest, AProviderThatHangsHoldsUpNeitherTheReplyNorTheOthersReports) {
    const auto hung = std::make_shared<Provider>();
    const auto hung2 = std::make_shared<Provider>();
    const auto well = std::make_shared<Provider>();
    hung->hang(true);
    hung2->hang(true);
    HealthReports reports(200ms);
    const auto began = Clock::now();
    const auto answers = reports.ask({{"a", hung}, {"b", well}, {"c", hung2}});
    const auto took = Clock::now() - began;
    EXPECT_GE(took, 200ms);
    EXPECT_LT(took, 5s);
    EXPECT_EQ(answers.size(), 1u);
    EXPECT_EQ(answers.count("b"), 1u);
    hung->hang(false);
    hung2->hang(false);
}

TEST(HealthReportsTest, AReplyDoesNotWaitWhenAllHaveAnswered) {
    const auto well = std::make_shared<Provider>();
    HealthReports reports(60s);
    const auto began = Clock::now();
    EXPECT_EQ(reports.ask({{"a", well}}).size(), 1u);
    EXPECT_EQ(reports.ask({{"a", well}}).at("a").message, "2") << "a new question each time";
    EXPECT_LT(Clock::now() - began, 30s);
}

// Each question to a provider that hangs would hold its session for its timeout.
TEST(HealthReportsTest, AProviderIsAskedOnceAtATime) {
    const auto hung = std::make_shared<Provider>();
    hung->hang(true);
    HealthReports reports(20ms);
    std::vector<std::thread> requests;
    for (int i = 0; i < 4; ++i) {
        requests.emplace_back([&] { EXPECT_TRUE(reports.ask({{"a", hung}}).empty()); });
    }
    for (auto &request : requests) {
        request.join();
    }
    EXPECT_TRUE(reports.ask({{"a", hung}}).empty());
    EXPECT_EQ(hung->asked, 1);
    hung->hang(false);
}

// A provider that always needs longer than the wait still has a report.
TEST(HealthReportsTest, ALateReportGoesToTheNextRequest) {
    const auto slow = std::make_shared<Provider>();
    HealthReports reports(200ms);
    leave_a_late_report(reports, slow);
    slow->hang(true);
    const auto answers = reports.ask({{"a", slow}});
    slow->hang(false);  // or a failure below would wait for it for ever
    ASSERT_EQ(answers.count("a"), 1u);
    EXPECT_EQ(answers.at("a").message, "1");
    EXPECT_EQ(slow->asked, 2) << "a late report does not replace asking";
}

// A provider that has begun to hang must not look well.
TEST(HealthReportsTest, AReportThatCameInTimeIsNotUsedAgain) {
    const auto provider = std::make_shared<Provider>();
    HealthReports reports(200ms);
    EXPECT_EQ(reports.ask({{"a", provider}}).size(), 1u);
    provider->hang(true);
    EXPECT_TRUE(reports.ask({{"a", provider}}).empty());
    provider->hang(false);
}

TEST(HealthReportsTest, ALateReportDoesNotStandInForAnError) {
    const auto provider = std::make_shared<Provider>();
    HealthReports reports(200ms);
    leave_a_late_report(reports, provider);
    provider->fails = true;
    EXPECT_TRUE(reports.ask({{"a", provider}}).empty());
    EXPECT_EQ(provider->asked, 2);
}

TEST(HealthReportsTest, AReplacementDoesNotGetTheOldProvidersReport) {
    const auto old_one = std::make_shared<Provider>();
    const auto new_one = std::make_shared<Provider>();
    HealthReports reports(200ms);
    leave_a_late_report(reports, old_one);
    new_one->hang(true);
    EXPECT_TRUE(reports.ask({{"a", new_one}}).empty());
    new_one->hang(false);
}

TEST(HealthReportsTest, StopWaitsForAQuestionInProgressAndAsksNoMore) {
    const auto hung = std::make_shared<Provider>();
    hung->hang(true);
    HealthReports reports(20ms);
    EXPECT_TRUE(reports.ask({{"a", hung}}).empty());
    std::atomic<bool> stopped{false};
    std::thread stopper([&] {
        reports.stop();
        stopped = true;
    });
    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(stopped) << "a session was left with a thread using it";
    hung->hang(false);
    stopper.join();
    EXPECT_TRUE(reports.ask({{"a", hung}}).empty());
    EXPECT_EQ(hung->asked, 1);
}

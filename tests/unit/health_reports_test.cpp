// Asking providers for their health without waiting for one that hangs (#454).

#include "health/health_reports.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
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
        std::this_thread::sleep_for(takes.load());
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return !hung_; });
        if (throws) {
            throw std::runtime_error("no health");
        }
        if (busy) {
            return anolis::provider::ExchangeError{anolis::values::Status::DeadlineExceeded, "", false};
        }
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
    std::atomic<bool> busy{false};
    std::atomic<bool> throws{false};
    std::atomic<std::chrono::milliseconds> takes{std::chrono::milliseconds(0)};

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

// One that is slow and well has a report from its second question on, for each
// of several readers, and it is that question's own.
TEST(HealthReportsTest, AProviderKnownToBeSlowIsWaitedForLonger) {
    const auto slow = std::make_shared<Provider>();
    slow->takes = 600ms;
    HealthReports reports(200ms);
    EXPECT_TRUE(reports.ask({{"a", slow}}).empty());
    ASSERT_TRUE(eventually([&] { return slow->answered == 1; }));
    std::this_thread::sleep_for(100ms);  // its thread has yet to hand it in
    for (int round = 2; round <= 3; ++round) {
        std::string first;
        std::thread other([&] {
            const auto answers = reports.ask({{"a", slow}});
            first = answers.count("a") == 1 ? answers.at("a").message : "none";
        });
        const auto answers = reports.ask({{"a", slow}});
        other.join();
        ASSERT_EQ(answers.count("a"), 1u) << "round " << round;
        EXPECT_GE(std::stoi(answers.at("a").message), round) << "an earlier question's report";
        EXPECT_NE(first, "none");
    }
}

// A provider that has begun to hang must not look well, however slow it was.
TEST(HealthReportsTest, AProviderThatBeginsToHangHasNoReport) {
    const auto provider = std::make_shared<Provider>();
    provider->takes = 400ms;
    HealthReports reports(1000ms);
    EXPECT_EQ(reports.ask({{"a", provider}}).size(), 1u);
    provider->hang(true);
    for (int i = 0; i < 2; ++i) {
        const auto began = Clock::now();
        EXPECT_TRUE(reports.ask({{"a", provider}}).empty()) << "request " << i;
        EXPECT_LT(Clock::now() - began, 10s);
    }
    provider->hang(false);
}

TEST(HealthReportsTest, AfterAQuestionWithoutAnAnswerTheWaitIsShortAgain) {
    const auto slow = std::make_shared<Provider>();
    slow->takes = 600ms;
    HealthReports reports(200ms);
    const auto ask = [&] { return reports.ask({{"a", slow}}).size(); };
    const auto let_it_end = [&](int question) {
        ASSERT_TRUE(eventually([&] { return slow->asked == question; }));
        std::this_thread::sleep_for(800ms);
    };
    EXPECT_EQ(ask(), 0u);
    let_it_end(1);
    // A session that stays busy says nothing about how long its answers take.
    slow->busy = true;
    EXPECT_EQ(ask(), 0u);
    slow->busy = false;
    EXPECT_EQ(ask(), 1u) << "it is still known to be slow";
    slow->fails = true;
    EXPECT_EQ(ask(), 0u);
    slow->fails = false;
    EXPECT_EQ(ask(), 0u) << "the wait is still the long one";
    let_it_end(5);
    EXPECT_EQ(ask(), 1u);
}

// One slow answer among fast ones is remembered.
TEST(HealthReportsTest, AProviderWhoseAnswersVaryKeepsItsReport) {
    const auto provider = std::make_shared<Provider>();
    HealthReports reports(200ms);
    const auto ask = [&](std::chrono::milliseconds takes) {
        provider->takes = takes;
        return reports.ask({{"a", provider}}).size();
    };
    EXPECT_EQ(ask(600ms), 0u);
    ASSERT_TRUE(eventually([&] { return provider->answered == 1; }));
    std::this_thread::sleep_for(100ms);
    for (int round = 0; round < 3; ++round) {
        EXPECT_EQ(ask(0ms), 1u) << round;
        EXPECT_EQ(ask(600ms), 1u) << round;
    }
}

// While a request waits for one provider, another may ask the next again.
TEST(HealthReportsTest, AnotherRequestsQuestionDoesNotTakeThisOnesAnswer) {
    const auto hung = std::make_shared<Provider>();
    const auto well = std::make_shared<Provider>();
    hung->hang(true);
    HealthReports reports(1000ms);
    std::thread other([&] {
        ASSERT_TRUE(eventually([&] { return well->answered == 1; }));
        std::this_thread::sleep_for(100ms);
        well->fails = true;
        EXPECT_TRUE(reports.ask({{"b", well}}).empty());
    });
    const auto answers = reports.ask({{"a", hung}, {"b", well}});
    other.join();
    hung->hang(false);  // or a failure below would wait for it for ever
    EXPECT_EQ(well->asked, 2);
    ASSERT_EQ(answers.count("b"), 1u);
    EXPECT_EQ(answers.at("b").message, "1");
}

TEST(HealthReportsTest, AProviderThatThrowsHasNoReportAndIsAskedAgain) {
    const auto provider = std::make_shared<Provider>();
    HealthReports reports(10s);
    provider->throws = true;
    EXPECT_TRUE(reports.ask({{"a", provider}}).empty());
    provider->throws = false;
    EXPECT_EQ(reports.ask({{"a", provider}}).size(), 1u);
}

TEST(HealthReportsTest, AReplacementDoesNotGetTheOldProvidersReport) {
    const auto old_one = std::make_shared<Provider>();
    const auto new_one = std::make_shared<Provider>();
    HealthReports reports(200ms);
    old_one->hang(true);
    EXPECT_TRUE(reports.ask({{"a", old_one}}).empty());
    // While the old one's question is still open, and once it has ended.
    EXPECT_TRUE(reports.ask({{"a", new_one}}).empty());
    EXPECT_EQ(new_one->asked, 0);
    old_one->hang(false);
    std::map<std::string, ProviderReport> answers;
    EXPECT_TRUE(eventually([&] {
        answers = reports.ask({{"a", new_one}});
        return !answers.empty();
    }));
    EXPECT_EQ(old_one->asked, 1);
    EXPECT_GE(new_one->asked, 1);
}

// Nor is it waited for as the old one was.
TEST(HealthReportsTest, AReplacementIsNotKnownToBeSlow) {
    const auto slow = std::make_shared<Provider>();
    const auto replacement = std::make_shared<Provider>();
    slow->takes = 1000ms;
    replacement->takes = 1000ms;
    HealthReports reports(200ms);
    EXPECT_TRUE(reports.ask({{"a", slow}}).empty());
    ASSERT_TRUE(eventually([&] { return slow->answered == 1; }));
    EXPECT_TRUE(eventually([&] { return reports.ask({{"a", slow}}).size() == 1; })) << "control: it is known";
    EXPECT_TRUE(reports.ask({{"a", replacement}}).empty());
    EXPECT_EQ(replacement->asked, 1);
}

// The runtime stops a provider by dropping its session.
TEST(HealthReportsTest, KeepsNoSessionOnceItsQuestionHasEnded) {
    auto provider = std::make_shared<Provider>();
    const std::weak_ptr<Provider> watched = provider;
    HealthReports reports(10s);
    EXPECT_EQ(reports.ask({{"a", provider}}).size(), 1u);
    provider.reset();
    reports.stop();
    EXPECT_TRUE(watched.expired());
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

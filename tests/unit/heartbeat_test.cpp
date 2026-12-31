// Heartbeats to a provider that watches for the loss of the runtime (#987).

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "provider/heartbeat_sender.hpp"
#include "provider/loop_progress.hpp"
#include "provider/provider_turn.hpp"

using namespace std::chrono_literals;
using anolis::provider::HeartbeatReply;
using anolis::provider::HeartbeatSender;
using anolis::provider::LoopProgress;
using anolis::provider::Priority;
using anolis::provider::ProviderTurn;
using anolis::provider::Result;
using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kProgress = 1000ms;
constexpr auto kTurnWait = 5000ms;

bool eventually(const std::function<bool()> &holds) {
    for (int i = 0; i < 5000; ++i) {
        if (holds()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

// A session that records what it is sent.
class RecordingSession : public anolis::provider::ProviderSession {
public:
    bool is_available() const override { return true; }
    Result<std::vector<anolis::provider::Sample>> read(const std::string &, const std::vector<std::string> &,
                                                       Priority) override {
        return std::vector<anolis::provider::Sample>{};
    }
    Result<anolis::provider::Done> call(const std::string &, const anolis::values::FunctionSpec &,
                                        const std::map<std::string, anolis::values::Value> &,
                                        const anolis::provider::DispatchCheck &, Priority) override {
        return anolis::provider::Done{};
    }
    Result<anolis::provider::ProviderReport> health(std::optional<std::chrono::milliseconds>) override {
        return anolis::provider::ProviderReport{};
    }
    bool supports_controller_loss() const override { return supports; }
    Result<HeartbeatReply> observe_controller(std::chrono::milliseconds timeout,
                                              const anolis::provider::DispatchCheck &may_dispatch) override {
        if (!may_dispatch()) {
            return anolis::provider::ExchangeError{anolis::values::Status::FailedPrecondition, "", false};
        }
        asked_timeout = timeout;
        ++observes;
        if (refuse) {
            return anolis::provider::ExchangeError{anolis::values::Status::InvalidArgument, "no"};
        }
        return written(!late);
    }
    Result<HeartbeatReply> heartbeat(const anolis::provider::DispatchCheck &may_dispatch) override {
        if (before_dispatch) {
            before_dispatch();
        }
        if (!may_dispatch()) {
            return anolis::provider::ExchangeError{anolis::values::Status::FailedPrecondition, "", false};
        }
        ++beats;
        if (refuse_beats) {
            return anolis::provider::ExchangeError{anolis::values::Status::InvalidArgument, "no"};
        }
        return written(!late);
    }

    bool supports = true;
    bool refuse = false;
    bool refuse_beats = false;
    bool late = false;  // no answer in time
    std::function<void()> before_dispatch;
    std::atomic<int> observes{0};
    std::atomic<int> beats{0};
    std::atomic<std::chrono::milliseconds> asked_timeout{0ms};

private:
    static HeartbeatReply written(bool answered) {
        HeartbeatReply reply;
        reply.answered = answered;
        reply.written_at = Clock::now();
        return reply;
    }
};

}  // namespace

TEST(LoopProgressTest, ALoopThatTurnsInTimeIsNotStalled) {
    LoopProgress progress;
    const auto t = Clock::now();
    progress.turned(t);
    EXPECT_FALSE(progress.stalled_for(t + 1000ms, kProgress, kTurnWait));
    const auto stalled = progress.stalled_for(t + 1001ms, kProgress, kTurnWait);
    ASSERT_TRUE(stalled);
    EXPECT_EQ(*stalled, 1001ms);
    progress.turned(t + 1100ms);
    EXPECT_FALSE(progress.stalled_for(t + 1200ms, kProgress, kTurnWait));
    EXPECT_EQ(progress.longest_interval(), 1100ms);
}

TEST(LoopProgressTest, AnExchangeCountsAsProgressForTheTimeItHas) {
    LoopProgress progress;
    const auto t = Clock::now();
    progress.turned(t);
    progress.waits_for_turn(100ms, t + 500ms);
    EXPECT_FALSE(progress.stalled_for(t + 5500ms, kProgress, kTurnWait));
    EXPECT_TRUE(progress.stalled_for(t + 5501ms, kProgress, kTurnWait));
    // Behind a provider whose exchanges may take longer, one of those.
    progress.waits_for_turn(8000ms, t + 500ms);
    EXPECT_FALSE(progress.stalled_for(t + 8500ms, kProgress, kTurnWait));
    EXPECT_TRUE(progress.stalled_for(t + 8501ms, kProgress, kTurnWait));
    // Its time counts from when it begins, not from the wait before it.
    progress.exchange_begins(10000ms, t + 5400ms);
    EXPECT_FALSE(progress.stalled_for(t + 15400ms, kProgress, kTurnWait));
    EXPECT_TRUE(progress.stalled_for(t + 15401ms, kProgress, kTurnWait));
    // After it the loop has the progress timeout again, without having turned.
    progress.exchange_ends(t + 15000ms);
    EXPECT_FALSE(progress.stalled_for(t + 16000ms, kProgress, kTurnWait));
    EXPECT_TRUE(progress.stalled_for(t + 16001ms, kProgress, kTurnWait));
}

TEST(HeartbeatTurnTest, AHeartbeatGoesAheadOfTheRestAndBehindAStop) {
    ProviderTurn turn;
    auto in_progress = turn.take();
    std::mutex order_mutex;
    std::vector<Priority> order;
    std::vector<std::thread> threads;
    const std::vector<Priority> arrivals = {Priority::Rest, Priority::Heartbeat, Priority::Stop};
    for (std::size_t i = 0; i < arrivals.size(); ++i) {
        threads.emplace_back([&, i] {
            const auto held = turn.take(arrivals[i]);
            std::lock_guard<std::mutex> lock(order_mutex);
            order.push_back(arrivals[i]);
        });
        ASSERT_TRUE(eventually([&] { return turn.waiting() == i + 1; }));
    }
    in_progress = ProviderTurn::Held();
    for (auto &thread : threads) {
        thread.join();
    }
    EXPECT_EQ(order, (std::vector<Priority>{Priority::Stop, Priority::Heartbeat, Priority::Rest}));
}

// The turn tells the tick loop's progress of that thread's waits and exchanges,
// and of no other's.
TEST(HeartbeatTurnTest, OnlyTheTickLoopsOwnExchangesCountAsItsProgress) {
    anolis::provider::ProviderTurns turns;
    const auto turn = turns.for_id("p");
    turn->set_exchange_limit(60s);
    const auto progress = turns.tick_progress();
    const auto stalled = [&](std::chrono::milliseconds turn_wait) {
        return progress->stalled_for(Clock::now() + 30s, kProgress, turn_wait).has_value();
    };
    progress->watch_this_thread();
    EXPECT_TRUE(stalled(60s)) << "neither waiting nor in an exchange";
    {
        const auto held = turn->take();
        EXPECT_FALSE(stalled(0ms)) << "in an exchange that may take 60 s";
    }
    EXPECT_TRUE(stalled(60s));

    // Another thread's exchange is not this loop's progress; waiting for it is,
    // for as long as a wait may last.
    std::atomic<bool> release{false};
    std::atomic<bool> holding{false};
    std::thread other([&] {
        const auto held = turn->take();
        holding = true;
        while (!release) {
            std::this_thread::sleep_for(1ms);
        }
    });
    ASSERT_TRUE(eventually([&] { return holding.load(); }));
    EXPECT_TRUE(stalled(60s));
    std::atomic<bool> waited{false};
    std::atomic<bool> too_long{false};
    std::thread judge([&] {
        const bool waiting = eventually([&] { return turn->waiting() == 1; });
        waited = waiting && !stalled(60s);
        too_long = progress->stalled_for(Clock::now() + 90s, kProgress, 1s).has_value();
        release = true;
    });
    { const auto held = turn->take(); }
    judge.join();
    other.join();
    EXPECT_TRUE(waited);
    EXPECT_TRUE(too_long);
}

TEST(HeartbeatSenderTest, ObservesThenBeatsEveryThirdOfTheTimeout) {
    const auto session = std::make_shared<RecordingSession>();
    HeartbeatSender sender("p", 300ms, [&] { return session; }, [] { return std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return session->beats >= 3; }));
    sender.stop();
    EXPECT_EQ(session->observes, 1);
    EXPECT_EQ(session->asked_timeout.load(), 300ms);
}

TEST(HeartbeatSenderTest, SendsNothingToAProviderWithoutSupport) {
    const auto session = std::make_shared<RecordingSession>();
    session->supports = false;
    HeartbeatSender sender("p", 300ms, [&] { return session; }, [] { return std::nullopt; });
    sender.start();
    std::this_thread::sleep_for(400ms);
    sender.stop();
    EXPECT_EQ(session->observes + session->beats, 0);
}

TEST(HeartbeatSenderTest, SendsNothingWhileTheRuntimeIsStalledAndGoesOnAfter) {
    const auto session = std::make_shared<RecordingSession>();
    std::atomic<bool> stalled{false};
    HeartbeatSender sender(
        "p", 300ms, [&] { return session; },
        [&] { return stalled ? std::optional<std::string>("stalled") : std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return session->beats >= 1; }));
    stalled = true;
    std::this_thread::sleep_for(20ms);  // one already past its check
    const int before = session->beats;
    std::this_thread::sleep_for(400ms);
    EXPECT_EQ(session->beats, before);
    stalled = false;
    EXPECT_TRUE(eventually([&] { return session->beats > before; }));
    sender.stop();
}

// A heartbeat can wait for the provider's turn: the runtime may stall meanwhile.
TEST(HeartbeatSenderTest, AHeartbeatIsNotSentWhenTheRuntimeStallsWhileItWaits) {
    const auto session = std::make_shared<RecordingSession>();
    std::atomic<bool> stalled{false};
    std::atomic<int> tries{0};
    session->before_dispatch = [&] {
        ++tries;
        stalled = true;
    };
    HeartbeatSender sender(
        "p", 300ms, [&] { return session; },
        [&] { return stalled ? std::optional<std::string>("stalled") : std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return tries == 1; }));
    std::this_thread::sleep_for(200ms);
    sender.stop();
    EXPECT_EQ(session->beats, 0);
}

TEST(HeartbeatSenderTest, AReplacementSessionIsAskedToObserveToo) {
    const auto first = std::make_shared<RecordingSession>();
    const auto second = std::make_shared<RecordingSession>();
    std::atomic<bool> replaced{false};
    HeartbeatSender sender("p", 300ms, [&] { return replaced ? second : first; }, [] { return std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return first->beats >= 1; }));
    replaced = true;
    ASSERT_TRUE(eventually([&] { return second->beats >= 1; }));
    sender.stop();
    EXPECT_EQ(second->observes, 1);
}

// The provider has the request, and its silence timer may run already: waiting
// for the answer would have it report a loss.
TEST(HeartbeatSenderTest, HeartbeatsFollowARequestToObserveThatHasNoAnswerYet) {
    const auto slow = std::make_shared<RecordingSession>();
    slow->late = true;
    HeartbeatSender sender("p", 300ms, [&] { return slow; }, [] { return std::nullopt; });
    sender.start();
    EXPECT_TRUE(eventually([&] { return slow->beats >= 2; }));
    sender.stop();
    EXPECT_EQ(slow->observes, 1);
}

// Or it would be asked again at every look, ahead of the polls.
TEST(HeartbeatSenderTest, AProviderThatAnswersWithAnErrorIsNotAskedAgain) {
    for (const bool to_observe : {true, false}) {
        const auto refusing = std::make_shared<RecordingSession>();
        refusing->refuse = to_observe;
        refusing->refuse_beats = !to_observe;
        HeartbeatSender sender("p", 300ms, [&] { return refusing; }, [] { return std::nullopt; });
        sender.start();
        ASSERT_TRUE(eventually([&] { return (to_observe ? refusing->observes : refusing->beats) >= 1; }));
        std::this_thread::sleep_for(400ms);
        sender.stop();
        EXPECT_EQ(refusing->observes, 1);
        EXPECT_EQ(refusing->beats, to_observe ? 0 : 1);
    }
}

// A replacement does not wait for the heartbeat that was due to the old session.
TEST(HeartbeatSenderTest, AReplacementIsAskedAtOnce) {
    const auto first = std::make_shared<RecordingSession>();
    const auto second = std::make_shared<RecordingSession>();
    std::atomic<bool> replaced{false};
    HeartbeatSender sender("p", 60s, [&] { return replaced ? second : first; }, [] { return std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return first->observes >= 1; }));
    replaced = true;
    EXPECT_TRUE(eventually([&] { return second->observes >= 1; })) << "the next heartbeat is due in 20 s";
    sender.stop();
}

// One that waits for the provider's turn when the runtime stops is not sent.
TEST(HeartbeatSenderTest, AHeartbeatThatWaitsWhenTheSenderStopsIsNotSent) {
    const auto session = std::make_shared<RecordingSession>();
    std::atomic<bool> waiting{false};
    std::atomic<bool> stop_asked{false};
    session->before_dispatch = [&] {
        waiting = true;
        eventually([&] { return stop_asked.load(); });
    };
    HeartbeatSender sender("p", 300ms, [&] { return session; }, [] { return std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return waiting.load(); }));
    sender.request_stop();
    stop_asked = true;
    sender.stop();
    EXPECT_EQ(session->beats, 0);
}

TEST(HeartbeatSenderTest, StoppingDoesNotWaitForTheNextHeartbeat) {
    const auto session = std::make_shared<RecordingSession>();
    HeartbeatSender sender("p", 60s, [&] { return session; }, [] { return std::nullopt; });
    sender.start();
    ASSERT_TRUE(eventually([&] { return session->observes >= 1; }));
    const auto stop = Clock::now();
    sender.stop();
    EXPECT_LT(Clock::now() - stop, 5s);
    EXPECT_EQ(session->beats, 0);
}

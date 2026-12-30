/**
 * @file replacement_test.cpp
 * @brief Calls that wait across a provider's withdraw and publish (#1131).
 *
 * The real handle and the helper provider. A session that wraps the old handle
 * holds a call after the router has taken its inventory, until the test has
 * withdrawn the provider, and in some cases stopped it, started a new one and
 * published that. The helper's request log, tagged per launch, says which
 * process received what.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "control/call_router.hpp"
#include "control/safe_state.hpp"
#include "provider/provider_handle.hpp"
#include "provider/provider_turn.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/state_cache.hpp"

namespace {

namespace fs = std::filesystem;
using anolis::provider::Provider;
using anolis::provider::ProviderHandle;

// Delegates to the old handle, but holds a call before passing it on until
// the test releases it. With `ask_first`, the call has passed the dispatch check
// by then.
class HoldingSession : public Provider {
public:
    explicit HoldingSession(std::shared_ptr<Provider> inner) : inner_(std::move(inner)) {}

    void hold_next_call(bool ask_first = false) {
        ask_first_ = ask_first;
        holding_ = true;
    }
    void wait_until_held() { entered_.get_future().wait(); }
    void release() { released_.set_value(); }

    bool is_available() const override { return inner_->is_available(); }
    anolis::provider::Result<std::vector<anolis::provider::Sample>> read(
        const std::string &device_id, const std::vector<std::string> &signal_ids,
        anolis::provider::Priority /*priority*/) override {
        return inner_->read(device_id, signal_ids);
    }
    anolis::provider::Result<anolis::provider::Done> call(const std::string &device_id,
                                                          const anolis::values::FunctionSpec &function,
                                                          const std::map<std::string, anolis::values::Value> &args,
                                                          const anolis::provider::DispatchCheck &may_dispatch,
                                                          anolis::provider::Priority /*priority*/) override {
        if (holding_) {
            holding_ = false;
            if (ask_first_) {
                EXPECT_TRUE(may_dispatch());
            }
            entered_.set_value();
            released_future_.wait();
        }
        return inner_->call(device_id, function, args, may_dispatch);
    }
    anolis::provider::Result<anolis::provider::ProviderReport> health(
        std::optional<std::chrono::milliseconds> max_wait) override {
        return inner_->health(max_wait);
    }
    anolis::provider::Result<anolis::provider::Handshake> start(
        std::optional<std::chrono::milliseconds> budget) override {
        return inner_->start(budget);
    }
    bool stop() override { return inner_->stop(); }
    anolis::provider::Result<std::vector<std::string>> list_devices() override { return inner_->list_devices(); }
    anolis::provider::Result<anolis::provider::DescribedDevice> describe_device(const std::string &device_id) override {
        return inner_->describe_device(device_id);
    }

private:
    std::shared_ptr<Provider> inner_;
    std::atomic<bool> holding_{false};
    std::atomic<bool> ask_first_{false};
    std::promise<void> entered_;
    std::promise<void> released_;
    std::shared_future<void> released_future_{released_.get_future().share()};
};

class ReplacementTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        dir_ = fs::temp_directory_path() / ("anolis_replacement_test-" + std::to_string(nonce));
        fs::create_directories(dir_);
        log_ = dir_ / "requests";
        old_ = launch("old");
        std::vector<anolis::registry::RegisteredDevice> devices;
        ASSERT_TRUE(registry_.inspect_provider_devices("p0", *old_, devices)) << registry_.last_error();
        holding_ = std::make_shared<HoldingSession>(old_);
        registry_.publish_provider("p0", holding_, std::move(devices));
    }

    void TearDown() override {
        if (fresh_) {
            fresh_->stop();
        }
        old_->stop();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    std::shared_ptr<ProviderHandle> launch(const std::string &tag, const std::vector<std::string> &extra = {}) {
        std::vector<std::string> args{"--stop-chain",
                                      dir_.string(),
                                      "--log-requests",
                                      log_.string(),
                                      "--log-tag",
                                      tag,
                                      "--no-set-pwm-if",
                                      (dir_ / "no-set-pwm").string(),
                                      "--renumber-set-pwm-if",
                                      (dir_ / "renumber").string()};
        args.insert(args.end(), every_launch_.begin(), every_launch_.end());
        args.insert(args.end(), extra.begin(), extra.end());
        auto handle = std::make_shared<ProviderHandle>("p0", PROVIDER_EMPTY_INVENTORY_HELPER_PATH, args, 5000, 1000,
                                                       1000, 1000, turns_.for_id("p0"));
        const auto started = handle->start(std::nullopt);
        EXPECT_TRUE(started.ok()) << (started.ok() ? "" : started.error().message);
        return handle;
    }

    // As the runtime's restart does, each under the provider's turn.
    void withdraw() {
        const auto held = turns_.for_id("p0")->take();
        registry_.withdraw_provider("p0");
    }
    void replace(const std::vector<std::string> &extra = {}) {
        old_->stop();
        fresh_ = launch("new", extra);
        std::vector<anolis::registry::RegisteredDevice> devices;
        ASSERT_TRUE(registry_.inspect_provider_devices("p0", *fresh_, devices)) << registry_.last_error();
        const auto held = turns_.for_id("p0")->take();
        registry_.publish_provider("p0", fresh_, std::move(devices));
    }

    std::vector<std::string> calls_logged() const {
        std::vector<std::string> calls;
        std::ifstream in(log_);
        for (std::string line; std::getline(in, line);) {
            if (line.find(" call ") != std::string::npos) {
                calls.push_back(line);
            }
        }
        return calls;
    }

    static anolis::control::CallRequest set_pwm() {
        anolis::control::CallRequest request;
        request.device_handle = "p0/motor0";
        request.function_name = "set_pwm";
        request.args["pwm"] = anolis::values::Value{int64_t{1}};
        return request;
    }

    std::vector<std::string> every_launch_;  // set before SetUp
    fs::path dir_;
    fs::path log_;
    anolis::provider::ProviderTurns turns_;
    anolis::registry::DeviceRegistry registry_;
    anolis::registry::ProviderRegistry providers_{registry_};
    anolis::state::StateCache cache_{registry_, 100};
    anolis::control::CallRouter router_{registry_, cache_};
    std::shared_ptr<ProviderHandle> old_;
    std::shared_ptr<ProviderHandle> fresh_;
    std::shared_ptr<HoldingSession> holding_;
};

// A call whose provider is withdrawn while it waits, and served on the old
// session before the stop: refused as unavailable, and nothing is sent.
TEST_F(ReplacementTest, ACallServedAfterTheWithdrawIsRefusedAndNothingIsSent) {
    holding_->hold_next_call();
    auto call = std::async(std::launch::async, [&] { return router_.execute_call(set_pwm(), providers_); });
    holding_->wait_until_held();
    withdraw();
    holding_->release();
    const auto result = call.get();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.status_code, anolis::values::Status::Unavailable);
    EXPECT_NE(result.error_message.find("withdrawn for a restart while this call waited; nothing was sent"),
              std::string::npos)
        << result.error_message;
    EXPECT_FALSE(result.may_have_been_written);
    EXPECT_TRUE(calls_logged().empty()) << "the old process received the call";
}

// A call that reaches the old session after the stop fails as it does today,
// a failed send that wrote nothing, and reaches neither process.
TEST_F(ReplacementTest, AnOrdinaryCallServedAfterTheReplacementFailsAndReachesNeither) {
    holding_->hold_next_call();
    auto call = std::async(std::launch::async, [&] { return router_.execute_call(set_pwm(), providers_); });
    holding_->wait_until_held();
    withdraw();
    replace();
    holding_->release();
    const auto result = call.get();

    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error_message.find("Provider session not healthy"), std::string::npos) << result.error_message;
    EXPECT_FALSE(result.may_have_been_written);
    EXPECT_TRUE(router_.may_send_again(set_pwm(), result, providers_));
    EXPECT_TRUE(calls_logged().empty()) << "an ordinary call is not sent again";
}

// A stop's call that waited through the replacement is sent once more, to the
// new process, and the old one receives nothing.
TEST_F(ReplacementTest, AStopsCallThatWaitedDrivesTheNewProvider) {
    anolis::runtime::SafetyConfig safety;
    anolis::runtime::ModeTransitionCallConfig setpoint;
    setpoint.device_handle = "p0/motor0";
    setpoint.function_name = "set_pwm";
    setpoint.args["pwm"] = int64_t{0};
    safety.safe_state.setpoints.push_back(setpoint);
    anolis::control::SafeStateController stop(registry_, router_, providers_, safety);

    holding_->hold_next_call();
    auto stopped = std::async(std::launch::async, [&] { return stop.trigger("test"); });
    holding_->wait_until_held();
    withdraw();
    replace();
    holding_->release();
    const auto result = stopped.get();

    ASSERT_EQ(result.actions.size(), 1U);
    EXPECT_TRUE(result.actions[0].success) << result.actions[0].error;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"new call motor0/1"});
}

// A zero is built again from the new device's function, and drives the new
// process: the new launch numbers set_pwm 7, so the old zero's id would not
// resolve.
TEST_F(ReplacementTest, AZeroThatWaitedIsBuiltAgainForTheNewProvider) {
    anolis::runtime::SafetyConfig safety;
    safety.safe_state.zero_is_safe = true;
    anolis::control::SafeStateController stop(registry_, router_, providers_, safety);

    holding_->hold_next_call();
    auto stopped = std::async(std::launch::async, [&] { return stop.trigger("test"); });
    holding_->wait_until_held();
    withdraw();
    std::ofstream(dir_ / "renumber") << "x";
    replace();
    holding_->release();
    const auto result = stopped.get();

    ASSERT_EQ(result.actions.size(), 1U);
    EXPECT_TRUE(result.actions[0].success) << result.actions[0].error;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"new call motor0/7"});
}

// A zero whose function the new inventory lacks is a config failure with no
// call made, and nothing reaches either process.
TEST_F(ReplacementTest, AZeroTheNewInventoryLacksIsAConfigFailure) {
    anolis::runtime::SafetyConfig safety;
    safety.safe_state.zero_is_safe = true;
    anolis::control::SafeStateController stop(registry_, router_, providers_, safety);

    holding_->hold_next_call();
    auto stopped = std::async(std::launch::async, [&] { return stop.trigger("test"); });
    holding_->wait_until_held();
    withdraw();
    std::ofstream(dir_ / "no-set-pwm") << "x";
    replace();
    holding_->release();
    const auto result = stopped.get();

    ASSERT_EQ(result.actions.size(), 1U);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_FALSE(result.actions[0].sent);
    EXPECT_EQ(result.actions[0].cause, anolis::control::FailureCause::Config);
    EXPECT_NE(result.actions[0].error.find("Function not found in the inventory published since"), std::string::npos)
        << result.actions[0].error;
    EXPECT_TRUE(calls_logged().empty());
}

// A hook on an entry to FAULT makes outputs safe too: the runtime's hook
// runners send it through execute_making_safe, which sends it once more.
TEST_F(ReplacementTest, AFaultEntryHookThatWaitedDrivesTheNewProvider) {
    auto hook = set_pwm();
    hook.fault_entry_hook = true;
    holding_->hold_next_call();
    auto call = std::async(std::launch::async, [&] { return router_.execute_making_safe(hook, providers_); });
    holding_->wait_until_held();
    withdraw();
    replace();
    holding_->release();
    const auto result = call.get();

    EXPECT_TRUE(result.success) << result.error_message;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"new call motor0/1"});
}

class ReplacementWithIntervalTest : public ReplacementTest {
protected:
    ReplacementWithIntervalTest() { every_launch_ = {"--min-interval-ms", "600000"}; }
};

// #1201: the first try passed the dispatch check, which starts the function's
// minimum interval, and then failed with nothing written. The second passes it.
TEST_F(ReplacementWithIntervalTest, AFaultEntryHookIsSentAgainWithinTheMinimumInterval) {
    auto hook = set_pwm();
    hook.fault_entry_hook = true;
    hook.passes_min_interval = true;
    holding_->hold_next_call(true);
    auto call = std::async(std::launch::async, [&] { return router_.execute_making_safe(hook, providers_); });
    holding_->wait_until_held();
    withdraw();
    replace();
    holding_->release();
    const auto result = call.get();

    EXPECT_TRUE(result.success) << result.error_message;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"new call motor0/1"});
}

// An ordinary call through execute_making_safe is not sent again.
TEST_F(ReplacementTest, AnOrdinaryCallIsNotSentAgainEvenThroughExecuteMakingSafe) {
    holding_->hold_next_call();
    auto call = std::async(std::launch::async, [&] { return router_.execute_making_safe(set_pwm(), providers_); });
    holding_->wait_until_held();
    withdraw();
    replace();
    holding_->release();
    const auto result = call.get();

    EXPECT_FALSE(result.success);
    EXPECT_TRUE(calls_logged().empty());
}

// A stop's call whose function the new inventory lacks is a config failure,
// and nothing reaches either process.
TEST_F(ReplacementTest, AStopsCallTheNewInventoryLacksIsAConfigFailure) {
    anolis::runtime::SafetyConfig safety;
    anolis::runtime::ModeTransitionCallConfig setpoint;
    setpoint.device_handle = "p0/motor0";
    setpoint.function_name = "set_pwm";
    setpoint.args["pwm"] = int64_t{0};
    safety.safe_state.setpoints.push_back(setpoint);
    anolis::control::SafeStateController stop(registry_, router_, providers_, safety);

    holding_->hold_next_call();
    auto stopped = std::async(std::launch::async, [&] { return stop.trigger("test"); });
    holding_->wait_until_held();
    withdraw();
    std::ofstream(dir_ / "no-set-pwm") << "x";
    replace();
    holding_->release();
    const auto result = stopped.get();

    ASSERT_EQ(result.actions.size(), 1U);
    EXPECT_FALSE(result.actions[0].success);
    EXPECT_EQ(result.actions[0].cause, anolis::control::FailureCause::Config) << result.actions[0].error;
    EXPECT_TRUE(calls_logged().empty());
}

// A call already waiting for the turn when the withdraw comes is served first,
// on the old session, as now.
TEST_F(ReplacementTest, ACallQueuedBeforeTheWithdrawIsServedOnTheOldSession) {
    auto turn = turns_.for_id("p0");
    auto held = turn->take();
    auto call = std::async(std::launch::async, [&] { return router_.execute_call(set_pwm(), providers_); });
    while (turn->waiting() < 1) {
        std::this_thread::yield();
    }
    auto withdrawn = std::async(std::launch::async, [&] { withdraw(); });
    while (turn->waiting() < 2) {
        std::this_thread::yield();
    }
    held = {};
    const auto result = call.get();
    withdrawn.get();

    EXPECT_TRUE(result.success) << result.error_message;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"old call motor0/1"});
}

// The marker the resend rests on: a call the provider answered, even with a
// refusal, may have been acted on, so it is never taken for one that was not
// written; and only a call nothing of which was written is sent again.
TEST_F(ReplacementTest, OnlyACallNothingOfWhichWasWrittenIsSentAgain) {
    withdraw();
    replace({"--fail-calls"});
    const auto answered = router_.execute_call(set_pwm(), providers_);
    EXPECT_FALSE(answered.success);
    EXPECT_TRUE(answered.may_have_been_written) << "the provider answered: " << answered.error_message;
    EXPECT_EQ(calls_logged(), std::vector<std::string>{"new call motor0/1"});

    anolis::control::CallResult unwritten;
    unwritten.success = false;
    unwritten.checked_generation = 1;  // before the withdraw and the publish
    EXPECT_TRUE(router_.may_send_again(set_pwm(), unwritten, providers_));
    auto written = unwritten;
    written.may_have_been_written = true;
    EXPECT_FALSE(router_.may_send_again(set_pwm(), written, providers_))
        << "a call that may have reached the provider is not sent again";
}

// A call that arrives once the provider is withdrawn is refused before it
// waits, so it does not queue behind the restart's exchanges.
TEST_F(ReplacementTest, ACallAfterTheWithdrawIsRefusedBeforeItWaits) {
    withdraw();
    auto held = turns_.for_id("p0")->take();  // a restart's exchange, say
    auto call = std::async(std::launch::async, [&] { return router_.execute_call(set_pwm(), providers_); });
    const bool answered_at_once = call.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    held = {};  // so a call that did wait can go on, and the test end
    const auto result = call.get();
    ASSERT_TRUE(answered_at_once) << "it waited for the turn";
    EXPECT_EQ(result.status_code, anolis::values::Status::Unavailable);
    EXPECT_EQ(result.error_message, "Provider not available: p0");
}

}  // namespace

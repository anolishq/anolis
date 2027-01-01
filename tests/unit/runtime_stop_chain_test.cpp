// anolishq/anolis#483: observing the emergency stop through safety.stop_chain.
// A real Runtime against the empty-inventory helper in --stop-chain mode:
// gpio0/chain_open follows a file the test writes, and every device call the
// helper receives is appended to another, so a hold can be shown to send none.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "anolis_build_config.hpp"
#include "control/latch_store.hpp"
#include "control/mode_manager.hpp"
#include "events/event_types.hpp"
#include "runs/run_journal.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"
#include "state/device_loss_book.hpp"

namespace {

using anolis::control::StopChainState;

const char *kHelperPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

struct Rig {
    std::filesystem::path root;
    std::filesystem::path chain() const { return root / "chain"; }
    std::filesystem::path calls() const { return root / "calls"; }
};

Rig fresh_rig(const std::string &name) {
    Rig rig{std::filesystem::path(::testing::TempDir()) / name};
    std::filesystem::remove_all(rig.root);
    std::filesystem::create_directories(rig.root / "config");
    return rig;
}

// Retries a filesystem step for up to a second. The helper opens `chain` for
// a moment on every poll, and Windows refuses to replace or remove a file
// another process has open; POSIX does not, so there the first try succeeds.
void retry_briefly(const std::function<void(std::error_code &)> &step) {
    std::error_code ec;
    for (int attempt = 0; attempt < 100; ++attempt) {
        ec.clear();
        step(ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::filesystem::filesystem_error("set_chain", ec);
}

// Replaced by rename, so the helper never reads a half-written file. An empty
// value removes the file.
void set_file(const Rig &rig, const std::string &name, const std::string &value) {
    const auto path = rig.root / name;
    if (value.empty()) {
        retry_briefly([&](std::error_code &ec) { std::filesystem::remove(path, ec); });
        return;
    }
    const auto tmp = rig.root / (name + ".tmp");
    std::ofstream(tmp) << value;
    retry_briefly([&](std::error_code &ec) { std::filesystem::rename(tmp, path, ec); });
}

void set_chain(const Rig &rig, const std::string &value) { set_file(rig, "chain", value); }

std::string calls_made(const Rig &rig) {
    std::ifstream in(rig.calls());
    std::stringstream out;
    out << in.rdbuf();
    return out.str();
}

anolis::runtime::RuntimeConfig config_for(const Rig &rig, const std::string &scope = "[bread0/motor0]",
                                          const std::string &extra_args = "", const std::string &on_startup = "leave",
                                          bool automation = false) {
    const auto path = rig.root / "config" / "runtime.yaml";
    std::string automation_block;
    if (automation) {
        std::ofstream(rig.root / "tree.xml")
            << "<root BTCPP_format=\"4\">\n  <BehaviorTree ID=\"MainTree\">\n    <AlwaysSuccess/>\n"
               "  </BehaviorTree>\n</root>\n";
        automation_block =
            "automation:\n  enabled: true\n  behavior_tree: \"" + (rig.root / "tree.xml").generic_string() + "\"\n";
    }
    std::ofstream(path) << "runtime:\n  data_dir: \"" << (rig.root / "data").generic_string()
                        << "\"\nhttp:\n  enabled: false\nproviders:\n  - id: bread0\n    command: \"" << kHelperPath
                        << "\"\n    args: [\"--stop-chain\", \"" << rig.root.generic_string() << "\"" << extra_args
                        << "]\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
                           "polling:\n  interval_ms: 100\ntelemetry:\n  enabled: false\n"
                           "safety:\n  on_startup: "
                        << on_startup
                        << "\n  safe_state:\n    zero_is_safe: true\n"  // a ladder would call motor0
                           "  stop_chain:\n    status:\n      signal: bread0/gpio0/chain_open\n"
                           "    devices: "
                        << scope << "\n"
                        << automation_block;
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

bool initialize_capturing_log(anolis::runtime::Runtime &runtime, std::string &error, std::string &log) {
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    const bool ok = runtime.initialize(error);
    std::cerr.rdbuf(old);
    log = captured.str();
    return ok;
}

bool eventually(const std::function<bool()> &condition, std::chrono::milliseconds within = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + within;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return condition();
}

// Runs the runtime's main loop for the test body, then stops it.
class MainLoop {
public:
    explicit MainLoop(anolis::runtime::Runtime &runtime) : runtime_(runtime) {
        anolis::runtime::SignalHandler::install();
        thread_ = std::thread([this] { runtime_.run(); });
    }
    ~MainLoop() {
        std::raise(SIGTERM);
        thread_.join();
        runtime_.shutdown();
        anolis::runtime::SignalHandler::install();
    }

private:
    anolis::runtime::Runtime &runtime_;
    std::thread thread_;
};

}  // namespace

TEST(RuntimeStopChainTest, StartsHeldWhenTheStopIsInForceAndSendsNoCalls) {
    const auto rig = fresh_rig("anolis-483-start-in-force");
    set_chain(rig, "1");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::InForce)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
    const auto refusal = runtime.get_safe_state().clear();
    ASSERT_TRUE(refusal.has_value());
    EXPECT_NE(refusal->find("the emergency stop is in force"), std::string::npos) << *refusal;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
    EXPECT_EQ(calls_made(rig), "");
}

TEST(RuntimeStopChainTest, StartsHeldWhenTheStatusCannotBeRead) {
    const auto rig = fresh_rig("anolis-483-start-unknown");
    set_chain(rig, "");  // the helper reports FAULT quality
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
    const auto refusal = runtime.get_safe_state().clear();
    ASSERT_TRUE(refusal.has_value());
    EXPECT_NE(refusal->find("status is unavailable"), std::string::npos) << *refusal;
}

// #526: a fresh false reading is clear only if its provider asserted
// QUALITY_OK. Unset (UNSPECIFIED) and unrecognised quality read unknown.
TEST(RuntimeStopChainTest, StartsHeldWhenTheStatusQualityIsNotOk) {
    const std::vector<std::pair<std::string, std::string>> cases = {{"0u", "QUALITY_UNSPECIFIED"}, {"0x", "99"}};
    for (const auto &[word, quality] : cases) {
        SCOPED_TRACE(word);
        const auto rig = fresh_rig("anolis-526-start-" + word);
        set_chain(rig, word);
        anolis::runtime::Runtime runtime(config_for(rig));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

        const auto snapshot = runtime.get_stop_chain().snapshot();
        EXPECT_EQ(snapshot.state, StopChainState::Unknown) << snapshot.reason;
        EXPECT_NE(snapshot.reason.find("has quality " + quality + ", not QUALITY_OK"), std::string::npos)
            << snapshot.reason;
        EXPECT_TRUE(runtime.get_safe_state().is_engaged());
        const auto refusal = runtime.get_safe_state().clear();
        ASSERT_TRUE(refusal.has_value());
        EXPECT_NE(refusal->find("status is unavailable"), std::string::npos) << *refusal;
    }
}

TEST(RuntimeStopChainTest, StartsUnheldWhenTheStopIsClear) {
    const auto rig = fresh_rig("anolis-483-start-clear");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Clear)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_FALSE(runtime.get_safe_state().is_engaged());
    EXPECT_FALSE(runtime.get_safe_state().clear().has_value());
}

TEST(RuntimeStopChainTest, AStopHoldsAndReleasingItPermitsButDoesNotPerformTheClear) {
    const auto rig = fresh_rig("anolis-483-transitions");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    auto events = runtime.get_event_emitter().subscribe();
    ASSERT_FALSE(runtime.get_safe_state().is_engaged());

    {
        MainLoop loop(runtime);
        set_chain(rig, "1");
        ASSERT_TRUE(eventually([&] { return runtime.get_safe_state().is_engaged(); }));
        EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::InForce)
            << runtime.get_stop_chain().snapshot().reason;
        EXPECT_TRUE(runtime.get_safe_state().clear().has_value());

        set_chain(rig, "0");
        ASSERT_TRUE(eventually([&] { return runtime.get_stop_chain().snapshot().state == StopChainState::Clear; }));
        EXPECT_TRUE(runtime.get_safe_state().is_engaged()) << "releasing the stop must not clear the latch";
        EXPECT_FALSE(runtime.get_safe_state().clear().has_value());
        EXPECT_FALSE(runtime.get_safe_state().is_engaged());
    }
    EXPECT_EQ(calls_made(rig), "");

    std::vector<std::string> moves;
    while (auto event = events->try_pop()) {
        if (const auto *change = std::get_if<anolis::events::StopChainEvent>(&*event)) {
            moves.push_back(change->previous_state + "->" + change->new_state);
        }
    }
    EXPECT_EQ(moves, (std::vector<std::string>{"clear->in_force", "in_force->clear"}));
}

TEST(RuntimeStopChainTest, AStatusThatGoesStaleHolds) {
    const auto rig = fresh_rig("anolis-483-stale");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    MainLoop loop(runtime);
    set_chain(rig, "stale");
    ASSERT_TRUE(eventually([&] { return runtime.get_safe_state().is_engaged(); }));
    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
}

TEST(RuntimeStopChainTest, AStatusThatCannotBeReadHolds) {
    const auto rig = fresh_rig("anolis-483-unreadable");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    MainLoop loop(runtime);
    set_chain(rig, "");  // removed for good: the helper reports FAULT quality
    ASSERT_TRUE(eventually([&] { return runtime.get_safe_state().is_engaged(); }));
    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
}

TEST(RuntimeStopChainTest, WarnsWhenTheStatusSourceIsInItsOwnScopeOrCanBeDriven) {
    const auto rig = fresh_rig("anolis-483-warnings");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/gpio0, bread0/motor0]", ", \"--stop-chain-actuating\""));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_NE(log.find("is a device in its own scope"), std::string::npos) << log;
    EXPECT_NE(log.find("also has actuating functions (set_pwm)"), std::string::npos) << log;
}

TEST(RuntimeStopChainTest, WarnsAndHoldsWhenTheStatusSignalIsNeverPolled) {
    // Only signals with a poll hint are polled: one without stays unread.
    const auto rig = fresh_rig("anolis-483-no-hint");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", ", \"--stop-chain-no-hint\""));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_NE(log.find("has no poll hint, so it is never polled"), std::string::npos) << log;
    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
}

TEST(RuntimeStopChainTest, NoWarningForASeparateReadOnlyStatusSource) {
    const auto rig = fresh_rig("anolis-483-no-warnings");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_for(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_EQ(log.find("stop_chain:"), std::string::npos) << log;
}

// safety.on_startup at boot (#483). gpio0 also has an actuating set_pwm and is
// outside the scope; motor0 is in it. The zero rung drives both.

TEST(RuntimeStopChainTest, AStartupSafeStateSkipsOnlyTheDevicesBehindAStopInForce) {
    const auto rig = fresh_rig("anolis-483-startup-in-force");
    set_chain(rig, "1");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", ", \"--stop-chain-actuating\"", "safe_state"));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    const auto startup = runtime.get_safe_state().startup_report();
    ASSERT_EQ(startup.skipped_actions.size(), 1u);
    EXPECT_EQ(startup.skipped_actions[0].device_handle, "bread0/motor0");
    EXPECT_EQ(startup.skipped_actions[0].reason, "stop chain in force");
    EXPECT_EQ(calls_made(rig), "gpio0/1\n") << "the powered device outside the scope is still driven";
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
}

TEST(RuntimeStopChainTest, AStartupSafeStateRunsInFullWhenTheStatusIsUnknown) {
    // The status source may be down while the devices are powered.
    const auto rig = fresh_rig("anolis-483-startup-unknown");
    set_chain(rig, "");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", ", \"--stop-chain-actuating\"", "safe_state"));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_safe_state().startup_report().skipped_actions.empty());
    const auto calls = calls_made(rig);
    EXPECT_NE(calls.find("gpio0/1"), std::string::npos) << calls;
    EXPECT_NE(calls.find("motor0/1"), std::string::npos) << calls;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
}

TEST(DeviceLossLatchStopChainTest, ALossUnderAStopInForceIsReportedAsTheStop) {
    using anolis::state::DeviceLossBook;
    const std::string reason = "the emergency stop in force (bread0/gpio0/chain_open)";
    const auto expected = anolis::state::latch_engaged_line("bread0/motor0", DeviceLossBook::Release::OnAuto, reason);
    const auto fault = anolis::state::latch_engaged_line("bread0/rlht0", DeviceLossBook::Release::OnAuto, std::nullopt);

    EXPECT_NE(expected.find("bread0/motor0 went unreachable under the emergency stop in force "
                            "(bread0/gpio0/chain_open) (expected, not a device fault)"),
              std::string::npos)
        << expected;
    EXPECT_NE(fault.find("bread0/rlht0 went unreachable; autonomous actuation to it is blocked"), std::string::npos)
        << fault;

    // Both latch either way: the stop is a hold, not a pass.
    DeviceLossBook book;
    book.initialize({"bread0/motor0", "bread0/rlht0"});
    EXPECT_TRUE(book.read_failed("bread0/motor0", anolis::values::Status::Unavailable, false).engaged);
    EXPECT_TRUE(book.read_failed("bread0/rlht0", anolis::values::Status::Unavailable, false).engaged);
}

// Per-device expectations (#484). gpio0 is the status; motor0, in scope,
// publishes `estop` from <rig>/estop and goes silent while <rig>/motor0_off
// exists. A device is judged once the stop has been in force for the stale
// bound, max(1000 ms, 3 x 100 ms), so a quiet check waits past it.

namespace {

using anolis::control::StopChainMismatch;
using anolis::runtime::StopChainExpect;

constexpr auto kPastTheGrace = std::chrono::milliseconds(2000);

const char *kPowerLoss = "[{handle: bread0/motor0, expect: power_loss}]";
const char *kReportsEstop = "[{handle: bread0/motor0, expect: reports_estop}]";
const char *kEstopArgs = ", \"--stop-chain-estop\"";

std::vector<std::string> mismatch_moves(anolis::events::Subscription &events) {
    std::vector<std::string> moves;
    while (auto event = events.try_pop()) {
        if (const auto *mismatch = std::get_if<anolis::events::StopChainMismatchEvent>(&*event)) {
            moves.push_back(std::string(mismatch->raised ? "raised " : "resolved ") + mismatch->device + " " +
                            mismatch->expect);
        }
    }
    return moves;
}

// The main loop changes a mismatch and then emits its event, so a test that
// has just seen the change waits for the event too (#605).
std::vector<std::string> wait_for_moves(anolis::events::Subscription &events, size_t count) {
    std::vector<std::string> moves;
    eventually([&] {
        const auto more = mismatch_moves(events);
        moves.insert(moves.end(), more.begin(), more.end());
        return moves.size() >= count;
    });
    return moves;
}

// Starts clear, presses the stop, and waits until the runtime reads it in force.
void press_the_stop(const Rig &rig, anolis::runtime::Runtime &runtime) {
    set_chain(rig, "1");
    ASSERT_TRUE(eventually([&] { return runtime.get_stop_chain().snapshot().state == StopChainState::InForce; }));
}

// #557: a second provider, p2, whose restart is held in WaitReady for 6 s.
anolis::runtime::RuntimeConfig config_with_slow_restarting_provider(const Rig &rig) {
    const auto path = rig.root / "config" / "runtime.yaml";
    const std::string helper = std::string("\"") + kHelperPath + "\"";
    std::ofstream(path) << "runtime:\n  data_dir: \"" << (rig.root / "data").generic_string()
                        << "\"\nhttp:\n  enabled: false\nproviders:\n  - id: bread0\n    command: " << helper
                        << "\n    args: [\"--stop-chain\", \"" << rig.root.generic_string() << "\"]"
                        << "\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
                        << "  - id: p2\n    command: " << helper << "\n    args: [\"--exit-when\", \""
                        << (rig.root / "p2-exit").generic_string() << "\", \"--slow-ready-when\", \""
                        << (rig.root / "p2-slow").generic_string() << "\"]"
                        << "\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 10000\n"
                           "    restart_policy:\n      enabled: true\n      max_attempts: 3\n"
                           "      backoff_ms: [50, 50, 50]\n      timeout_ms: 20000\n      success_reset_ms: 100\n"
                           "polling:\n  interval_ms: 100\ntelemetry:\n  enabled: false\n"
                           "safety:\n  on_startup: leave\n  safe_state:\n    zero_is_safe: true\n"
                           "  stop_chain:\n    status:\n      signal: bread0/gpio0/chain_open\n"
                           "    devices: [bread0/motor0]\n";
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

}  // namespace

// #679: a software stop does not wait for a device the device-loss latch holds
// for a transport loss. It is recorded as not driven, so the stop is not achieved.
// It is called once the stop has returned (#1221), as only its reads may fail, and
// its return re-asserts its safe state.
TEST(RuntimeStopChainExpectTest, AStopCallsADeviceLostOnTransportAfterItReturnsAndSoDoesItsReturn) {
    const auto rig = fresh_rig("anolis-679-transport-loss");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", kEstopArgs));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    MainLoop loop(runtime);
    const auto answered = [&] {
        const auto s = runtime.get_state_cache().get_device_state("bread0/motor0");
        return s != nullptr && s->signals.count("estop") == 1;
    };
    ASSERT_TRUE(eventually(answered)) << "motor0 never answered a poll";

    set_file(rig, "motor0_off", "1");  // UNAVAILABLE: a transport loss
    ASSERT_TRUE(eventually([&] { return runtime.get_device_loss_book().is_transport_lost("bread0/motor0"); }));
    const auto result = runtime.get_safe_state().trigger("operator");

    EXPECT_EQ(result.called_later, (std::vector<std::string>{"bread0/motor0"}));
    const auto motor0 = std::find_if(result.actions.begin(), result.actions.end(),
                                     [](const auto &action) { return action.device_handle == "bread0/motor0"; });
    ASSERT_NE(motor0, result.actions.end());
    EXPECT_FALSE(motor0->sent);
    EXPECT_NE(motor0->error.find("is unreachable"), std::string::npos) << motor0->error;
    EXPECT_FALSE(result.safe_state_achieved);
    ASSERT_TRUE(eventually([&] {
        const auto calls = runtime.get_safe_state().capability().background_calls;
        return calls && calls->state == anolis::control::BackgroundCalls::State::Done;
    }));
    const auto before = calls_made(rig);
    EXPECT_NE(before.find("motor0/"), std::string::npos) << "the stop did not call it";

    set_file(rig, "motor0_off", "");
    EXPECT_TRUE(eventually([&] { return calls_made(rig).find("motor0/", before.size()) != std::string::npos; }))
        << "motor0's return did not re-assert its safe state";
}

// A read the device answered with an error (CODE_INTERNAL, a reply that does
// not decode) does not engage the latch, and nothing would re-drive the device
// afterwards, so a stop still calls it.
TEST(RuntimeStopChainExpectTest, AStopStillCallsADeviceThatAnsweredWithAnError) {
    const auto rig = fresh_rig("anolis-679-internal");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", kEstopArgs));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    MainLoop loop(runtime);
    const auto state = [&] { return runtime.get_state_cache().get_device_state("bread0/motor0"); };
    ASSERT_TRUE(eventually([&] {
        const auto s = state();
        return s != nullptr && s->signals.count("estop") == 1;
    })) << "motor0 never answered a poll";

    set_file(rig, "motor0_off", "internal");
    ASSERT_TRUE(eventually([&] {
        const auto s = state();
        return s != nullptr && !s->provider_available;
    })) << "motor0's read did not fail";
    ASSERT_FALSE(runtime.get_device_loss_book().is_latched("bread0/motor0"));
    runtime.get_safe_state().trigger("operator");

    EXPECT_NE(calls_made(rig).find("motor0/"), std::string::npos) << "the stop did not call motor0";
}

// The startup run calls every device, a dark one included: nothing else may
// drive its outputs to a safe state after a restart.
TEST(RuntimeStopChainExpectTest, TheStartupRunCallsADeviceWhoseFirstReadFailed) {
    const auto rig = fresh_rig("anolis-679-startup");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    set_file(rig, "motor0_off", "1");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", kEstopArgs, "safe_state"));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    EXPECT_NE(calls_made(rig).find("motor0/"), std::string::npos) << "startup did not call motor0\n" << log;
    runtime.shutdown();
}

TEST(RuntimeStopChainExpectTest, APowerLossDeviceThatStillAnswersRaisesStopNotReaching) {
    const auto rig = fresh_rig("anolis-484-power-loss-answers");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    auto events = runtime.get_event_emitter().subscribe();

    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    {
        MainLoop loop(runtime);
        press_the_stop(rig, runtime);
        // Not judged before the grace: four polls' worth, well inside it.
        for (int sample = 0; sample < 20; ++sample) {
            EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty()) << "judged before the grace";
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        ASSERT_TRUE(eventually([&] { return !runtime.get_stop_chain().mismatches().empty(); }));
        const auto standing = runtime.get_stop_chain().mismatches();
        ASSERT_EQ(standing.size(), 1u);
        EXPECT_EQ(standing[0].device, "bread0/motor0");
        EXPECT_EQ(standing[0].expect, StopChainExpect::PowerLoss);
        EXPECT_NE(standing[0].reason.find("still answers"), std::string::npos) << standing[0].reason;

        set_chain(rig, "0");
        ASSERT_TRUE(eventually([&] { return runtime.get_stop_chain().mismatches().empty(); }));
    }
    std::cerr.rdbuf(old);

    EXPECT_NE(captured.str().find("Stop not reaching bread0/motor0"), std::string::npos) << captured.str();
    EXPECT_EQ(mismatch_moves(*events),
              (std::vector<std::string>{"raised bread0/motor0 power_loss", "resolved bread0/motor0 power_loss"}));
    EXPECT_EQ(calls_made(rig), "");
}

TEST(RuntimeStopChainExpectTest, APowerLossDeviceThatGoesSilentRaisesNothing) {
    // Silent: its reads fail, or its provider still reports it with stale quality.
    for (const std::string off : {"1", "stale"}) {
        SCOPED_TRACE("motor0_off " + off);
        const auto rig = fresh_rig("anolis-484-power-loss-silent-" + off);
        set_chain(rig, "0");
        set_file(rig, "estop", "0");
        anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
        auto events = runtime.get_event_emitter().subscribe();

        MainLoop loop(runtime);
        set_file(rig, "motor0_off", off);
        press_the_stop(rig, runtime);
        std::this_thread::sleep_for(kPastTheGrace);
        EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
        EXPECT_TRUE(mismatch_moves(*events).empty());
    }
}

// #605: on Windows a check of motor0_off can fail while the test renames it
// into place, and the helper died of the exception. A link to itself fails
// the same check on POSIX (ELOOP): motor0 must read as silent, and the helper
// must keep answering, so the stop is still read in force.
TEST(RuntimeStopChainExpectTest, AMotorOffMarkerTheHelperCannotCheckStillReadsSilent) {
#ifdef _WIN32
    GTEST_SKIP() << "creating a symlink needs extra privileges on Windows";
#else
    const auto rig = fresh_rig("anolis-605-motor0-off-unreadable");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    auto events = runtime.get_event_emitter().subscribe();

    MainLoop loop(runtime);
    std::filesystem::create_symlink("motor0_off", rig.root / "motor0_off");
    press_the_stop(rig, runtime);
    std::this_thread::sleep_for(kPastTheGrace);
    // Still read fresh: a helper that had died would leave the status stale.
    EXPECT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::InForce)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
    EXPECT_TRUE(mismatch_moves(*events).empty());
#endif
}

TEST(RuntimeStopChainExpectTest, AReportsEstopDeviceWhoseEstopReadsFalseRaisesStopNotReaching) {
    const auto rig = fresh_rig("anolis-484-reports-estop-false");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, kReportsEstop, kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    auto events = runtime.get_event_emitter().subscribe();

    MainLoop loop(runtime);
    press_the_stop(rig, runtime);
    ASSERT_TRUE(eventually([&] { return !runtime.get_stop_chain().mismatches().empty(); }));
    const auto standing = runtime.get_stop_chain().mismatches();
    ASSERT_EQ(standing.size(), 1u);
    EXPECT_EQ(standing[0].device, "bread0/motor0");
    EXPECT_EQ(standing[0].expect, StopChainExpect::ReportsEstop);
    EXPECT_NE(standing[0].reason.find("estop reads false"), std::string::npos) << standing[0].reason;

    // The device starts reporting the stop: the mismatch resolves while in force.
    set_file(rig, "estop", "1");
    ASSERT_TRUE(eventually([&] { return runtime.get_stop_chain().mismatches().empty(); }));
    EXPECT_EQ(wait_for_moves(*events, 2),
              (std::vector<std::string>{"raised bread0/motor0 reports_estop", "resolved bread0/motor0 reports_estop"}));
}

TEST(RuntimeStopChainExpectTest, AReportsEstopDeviceWhoseEstopReadsTrueRaisesNothing) {
    const auto rig = fresh_rig("anolis-484-reports-estop-true");
    set_chain(rig, "0");
    set_file(rig, "estop", "1");
    anolis::runtime::Runtime runtime(config_for(rig, kReportsEstop, kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    MainLoop loop(runtime);
    press_the_stop(rig, runtime);
    std::this_thread::sleep_for(kPastTheGrace);
    EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
}

TEST(RuntimeStopChainExpectTest, AReportsEstopDeviceWithNoFreshEstopRaisesNothing) {
    // Only a fresh estop=false contradicts it: a FAULT reading, or none at all
    // from a device that lost power, is not the stop failing to reach it.
    for (const bool silent : {false, true}) {
        SCOPED_TRACE(silent ? "motor0 silent" : "estop FAULT quality");
        const auto rig = fresh_rig(silent ? "anolis-484-reports-estop-silent" : "anolis-484-reports-estop-fault");
        set_chain(rig, "0");
        set_file(rig, "estop", "0");
        anolis::runtime::Runtime runtime(config_for(rig, kReportsEstop, kEstopArgs));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

        MainLoop loop(runtime);
        if (silent) {
            set_file(rig, "motor0_off", "1");
        } else {
            set_file(rig, "estop", "fault");
        }
        press_the_stop(rig, runtime);
        std::this_thread::sleep_for(kPastTheGrace);
        EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
    }
}

// #526: any fresh reading shows a power_loss device still answers, unless its
// quality is STALE, FAULT or UNKNOWN. QUALITY_OK is not required, so the unset and
// unrecognised qualities here still raise "Stop not reaching".
// A reports_estop device is judged by its estop value, and only an OK one is
// trusted, so it raises nothing.
TEST(RuntimeStopChainExpectTest, ReadingsWithoutOkQualityRaiseOnlyForPowerLoss) {
    for (const std::string expect : {kPowerLoss, kReportsEstop}) {
        for (const std::string word : {"0u", "0x"}) {
            SCOPED_TRACE(expect + " estop " + word);
            const auto rig = fresh_rig("anolis-526-expect-" + std::string(expect == kPowerLoss ? "pl-" : "re-") + word);
            set_chain(rig, "0");
            set_file(rig, "estop", word);  // fresh, false, and not QUALITY_OK
            anolis::runtime::Runtime runtime(config_for(rig, expect, kEstopArgs));
            std::string error;
            std::string log;
            ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
            auto events = runtime.get_event_emitter().subscribe();

            MainLoop loop(runtime);
            press_the_stop(rig, runtime);
            if (expect == kPowerLoss) {
                EXPECT_TRUE(eventually([&] { return !runtime.get_stop_chain().mismatches().empty(); }));
                const auto standing = runtime.get_stop_chain().mismatches();
                EXPECT_EQ(standing.size(), 1u);
                for (const auto &mismatch : standing) {
                    EXPECT_EQ(mismatch.device, "bread0/motor0");
                    EXPECT_NE(mismatch.reason.find("still answers"), std::string::npos) << mismatch.reason;
                }
            } else {
                std::this_thread::sleep_for(kPastTheGrace);
                EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
                EXPECT_TRUE(mismatch_moves(*events).empty());
            }
        }
    }
}

// #910: a stop writes its latch to disk, and a disk can take seconds to sync.
// The mismatch must not wait for it. A pipe in place of the latch's temporary
// file holds the write until the test opens the other end.
TEST(RuntimeStopChainExpectTest, AMismatchIsRaisedWhileTheLatchIsStillBeingWritten) {
#ifdef _WIN32
    GTEST_SKIP() << "holds the latch write with a named pipe in the file system";
#else
    const auto rig = fresh_rig("anolis-910-slow-latch-write");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    const auto latch_file =
        anolis::control::LatchStore::path_for(rig.root / "data", (rig.root / "config").string()).string();
    const auto pipe = latch_file + ".tmp";
    std::filesystem::create_directories(rig.root / "data" / "estop");
    ASSERT_EQ(::mkfifo(pipe.c_str(), 0600), 0);

    std::string written;
    int fd = -1;
    {
        MainLoop loop(runtime);
        press_the_stop(rig, runtime);
        EXPECT_TRUE(eventually([&] { return !runtime.get_stop_chain().mismatches().empty(); }))
            << "the mismatch waited for the latch write";
        EXPECT_TRUE(runtime.get_safe_state().is_engaged());

        // Let the write go, and check that it was the latch's.
        fd = ::open(pipe.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        EXPECT_GE(fd, 0);
        EXPECT_TRUE(eventually([&] {
            char buffer[512];
            const auto count = ::read(fd, buffer, sizeof(buffer));
            if (count > 0) {
                written.append(buffer, static_cast<size_t>(count));
            }
            return written.find("\"latched\":true") != std::string::npos;
        })) << "the latch write was not held";
    }
    ::close(fd);
#endif
}

#if ANOLIS_ENABLE_AUTOMATION && !defined(_WIN32)
namespace {

// Holds the writes to an open run's event file: a pipe takes its place until
// release(), and the journal waits to open it.
class HeldRunEvents {
public:
    HeldRunEvents(const Rig &rig, anolis::runs::RunJournal &journal) : journal_(journal) {
        const auto opened = journal.open({}, std::nullopt);
        EXPECT_TRUE(opened.ok) << opened.error;
        run_id_ = opened.run.run_id;
        events_ = (rig.root / "data" / "runs" / (run_id_ + ".events.jsonl")).string();
        std::filesystem::rename(events_, events_ + ".kept");
        EXPECT_EQ(::mkfifo(events_.c_str(), 0600), 0);
    }

    // Puts the file back, then lets the held write go. The pipe opens for
    // writing without waiting only while something waits to read it.
    void release() {
        const auto pipe = events_ + ".pipe";
        std::filesystem::rename(events_, pipe);
        std::filesystem::rename(events_ + ".kept", events_);
        int fd = -1;
        EXPECT_TRUE(eventually([&] {
            fd = ::open(pipe.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            return fd >= 0;
        })) << "no journal write was held";
        if (fd >= 0) {
            ::close(fd);
        }
    }

    // The modes entered, in the order they were journaled.
    std::vector<std::string> modes() const {
        std::vector<std::string> modes;
        for (const auto &event : journal_.list_events(run_id_, 100, 0)) {
            if (event.category == anolis::runs::RunEventCategory::ModeChange) {
                modes.push_back(event.payload.value("new_mode", ""));
            }
        }
        return modes;
    }

private:
    anolis::runs::RunJournal &journal_;
    std::string run_id_;
    std::string events_;
};

}  // namespace

// #910: with a run open, a stop's FAULT entry is also an event of that run,
// written to disk too. The mismatch waits for neither an observed stop's nor a
// software stop's, which enters FAULT with the lock a hold takes.
TEST(RuntimeStopChainExpectTest, AMismatchIsRaisedWhileTheModeChangeIsStillBeingJournaled) {
    for (const bool software_stop_first : {false, true}) {
        SCOPED_TRACE(software_stop_first ? "after a software stop" : "observed stop only");
        const auto rig = fresh_rig("anolis-910-slow-journal");
        set_chain(rig, "0");
        set_file(rig, "estop", "0");
        anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs, "leave", true));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
        ASSERT_NE(runtime.get_run_journal(), nullptr);

        MainLoop loop(runtime);
        HeldRunEvents events(rig, *runtime.get_run_journal());
        std::future<void> stopped;
        if (software_stop_first) {
            stopped = std::async(std::launch::async, [&] { runtime.get_safe_state().trigger("operator"); });
            EXPECT_TRUE(eventually(
                [&] { return runtime.get_mode_manager()->current_mode() == anolis::automation::RuntimeMode::FAULT; }));
        }
        press_the_stop(rig, runtime);
        EXPECT_TRUE(eventually([&] { return !runtime.get_stop_chain().mismatches().empty(); }))
            << "the mismatch waited for the run journal";
        EXPECT_EQ(runtime.get_mode_manager()->current_mode(), anolis::automation::RuntimeMode::FAULT);

        events.release();
        EXPECT_TRUE(eventually([&] { return events.modes() == std::vector<std::string>{"FAULT"}; }))
            << "the mode change was not journaled";
    }
}

// A mode change from any other thread is on disk before set_mode returns, and
// stays ahead of a FAULT that came while it waited.
TEST(RuntimeStopChainExpectTest, AModeChangeWaitsForTheJournalAndStaysAheadOfALaterFault) {
    const auto rig = fresh_rig("anolis-910-journal-order");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");
    anolis::runtime::Runtime runtime(config_for(rig, kPowerLoss, kEstopArgs, "leave", true));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    ASSERT_NE(runtime.get_run_journal(), nullptr);
    auto &mode = *runtime.get_mode_manager();
    const auto next = mode.current_mode() == anolis::automation::RuntimeMode::IDLE
                          ? anolis::automation::RuntimeMode::MANUAL
                          : anolis::automation::RuntimeMode::IDLE;

    MainLoop loop(runtime);
    HeldRunEvents events(rig, *runtime.get_run_journal());
    auto changed = std::async(std::launch::async, [&] {
        std::string refusal;
        return mode.set_mode(next, refusal);
    });
    EXPECT_TRUE(eventually([&] { return mode.current_mode() == next; }));
    press_the_stop(rig, runtime);
    EXPECT_TRUE(eventually([&] { return mode.current_mode() == anolis::automation::RuntimeMode::FAULT; }));
    EXPECT_EQ(changed.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout)
        << "set_mode returned before its change was on disk";

    events.release();
    EXPECT_TRUE(changed.get());
    const std::vector<std::string> expected = {anolis::automation::mode_to_string(next), "FAULT"};
    EXPECT_TRUE(eventually([&] { return events.modes() == expected; })) << ::testing::PrintToString(events.modes());
}
#endif

// #910: shutting down writes a hold's latch before it ends, however soon after.
TEST(RuntimeStopChainTest, AStopObservedWhileRunningComesBackLatched) {
    const auto rig = fresh_rig("anolis-910-restart");
    set_chain(rig, "0");
    std::string error;
    std::string log;
    {
        anolis::runtime::Runtime runtime(config_for(rig));
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
        ASSERT_FALSE(runtime.get_safe_state().is_engaged());
        MainLoop loop(runtime);
        set_chain(rig, "1");
        ASSERT_TRUE(eventually([&] { return runtime.get_safe_state().is_engaged(); }));
    }

    set_chain(rig, "0");  // released, so only the file can hold the next start
    anolis::runtime::Runtime restarted(config_for(rig));
    ASSERT_TRUE(initialize_capturing_log(restarted, error, log)) << error;
    EXPECT_EQ(restarted.get_stop_chain().snapshot().state, StopChainState::Clear);
    const auto cap = restarted.get_safe_state().capability();
    EXPECT_TRUE(cap.latched);
    ASSERT_TRUE(cap.restored_reason.has_value());
    EXPECT_NE(cap.restored_reason->find("emergency stop in_force"), std::string::npos) << *cap.restored_reason;
}

TEST(RuntimeStopChainExpectTest, ADeviceWithNoExpectationNeverRaises) {
    const auto rig = fresh_rig("anolis-484-no-expect");
    set_chain(rig, "0");
    set_file(rig, "estop", "0");  // it answers, and does not report the stop
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", kEstopArgs));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    auto events = runtime.get_event_emitter().subscribe();

    MainLoop loop(runtime);
    press_the_stop(rig, runtime);
    std::this_thread::sleep_for(kPastTheGrace);
    EXPECT_TRUE(runtime.get_stop_chain().mismatches().empty());
    EXPECT_TRUE(mismatch_moves(*events).empty());
    EXPECT_TRUE(runtime.get_safe_state().is_engaged()) << "held all the same";
}

TEST(RuntimeStopChainExpectTest, WarnsWhenAnExpectationHasNothingToJudgeItBy) {
    // Without --stop-chain-estop, motor0 publishes no signals at all.
    const std::vector<std::tuple<std::string, std::string, std::string>> cases = {
        {kReportsEstop, "", "bread0/motor0 expects reports_estop but has no polled bool estop signal"},
        {kPowerLoss, "", "bread0/motor0 expects power_loss but has no polled signal"},
        {kReportsEstop, kEstopArgs, ""},
        {kPowerLoss, kEstopArgs, ""},
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto &[scope, args, warning] = cases[i];
        SCOPED_TRACE(scope + args);
        const auto rig = fresh_rig("anolis-484-warn-" + std::to_string(i));
        set_chain(rig, "0");
        set_file(rig, "estop", "1");
        anolis::runtime::Runtime runtime(config_for(rig, scope, args));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
        if (warning.empty()) {
            EXPECT_EQ(log.find("a mismatch is never raised"), std::string::npos) << log;
        } else {
            EXPECT_NE(log.find(warning), std::string::npos) << log;
        }
    }
}

TEST(RuntimeStopChainTest, TheStopIsHeldWhileAnotherProviderRestarts) {
    const auto rig = fresh_rig("anolis-557-slow-restart");
    set_chain(rig, "0");
    anolis::runtime::Runtime runtime(config_with_slow_restarting_provider(rig));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;
    const auto first_p2 = runtime.get_provider_registry().get_provider("p2");
    ASSERT_NE(first_p2, nullptr);

    MainLoop loop(runtime);
    ASSERT_FALSE(runtime.get_safe_state().is_engaged());

    // p2 exits; its replacement waits 6 s in WaitReady.
    set_file(rig, "p2-slow", "1");
    set_file(rig, "p2-exit", "1");
    // Windows answers "access denied" while the file is being deleted: not gone yet.
    ASSERT_TRUE(eventually([&] {
        std::error_code ec;
        return !std::filesystem::exists(rig.root / "p2-exit", ec) && !ec;
    }));
    ASSERT_TRUE(eventually([&] { return !first_p2->is_available(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the restart is in flight

    set_chain(rig, "1");
    EXPECT_TRUE(eventually([&] { return runtime.get_safe_state().is_engaged(); }, std::chrono::milliseconds(1500)))
        << "the stop was not held while p2 restarted";
    EXPECT_TRUE(runtime.get_safe_state().clear().has_value()) << "a clear was accepted during the restart";
    EXPECT_EQ(runtime.get_provider_registry().get_provider("p2"), first_p2) << "the restart finished too early";

    // Supervision still completes the restart.
    set_file(rig, "p2-slow", "");
    EXPECT_TRUE(eventually(
        [&] {
            const auto current = runtime.get_provider_registry().get_provider("p2");
            return current != nullptr && current != first_p2 && current->is_available();
        },
        std::chrono::seconds(15)));
}

#if ANOLIS_ENABLE_AUTOMATION
// #547: a status that holds at startup is read before the ModeManager exists,
// so the hold latches without FAULT. Once it exists, the runtime enters FAULT.
TEST(RuntimeStopChainTest, StartsInFaultWhenTheStatusIsUnknownOnAnAutomationMachine) {
    const auto rig = fresh_rig("anolis-547-start-unknown-fault");
    set_chain(rig, "");  // the helper reports FAULT quality
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", "", "leave", true));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    ASSERT_EQ(runtime.get_stop_chain().snapshot().state, StopChainState::Unknown)
        << runtime.get_stop_chain().snapshot().reason;
    EXPECT_TRUE(runtime.get_safe_state().is_engaged());
    ASSERT_NE(runtime.get_mode_manager(), nullptr);
    EXPECT_EQ(runtime.get_mode_manager()->current_mode(), anolis::automation::RuntimeMode::FAULT) << log;
}

TEST(RuntimeStopChainTest, StartsInFaultWhenTheStatusIsUnknownAndTheLatchWasRestored) {
    const auto rig = fresh_rig("anolis-547-start-restored-fault");
    set_chain(rig, "0");
    std::optional<int64_t> latched_at;
    {
        anolis::runtime::Runtime first(config_for(rig, "[bread0/motor0]", "", "leave", true));
        std::string error;
        std::string log;
        ASSERT_TRUE(initialize_capturing_log(first, error, log)) << error;
        first.get_safe_state().trigger("operator");
        latched_at = first.get_safe_state().capability().latched_at_epoch_ms;
        ASSERT_TRUE(latched_at.has_value());
        first.shutdown();
    }

    set_chain(rig, "");
    anolis::runtime::Runtime runtime(config_for(rig, "[bread0/motor0]", "", "leave", true));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_capturing_log(runtime, error, log)) << error;

    ASSERT_TRUE(runtime.get_safe_state().capability().restored_reason.has_value()) << log;
    ASSERT_NE(runtime.get_mode_manager(), nullptr);
    EXPECT_EQ(runtime.get_mode_manager()->current_mode(), anolis::automation::RuntimeMode::FAULT) << log;
    EXPECT_EQ(runtime.get_safe_state().capability().latched_at_epoch_ms, latched_at);
}
#endif

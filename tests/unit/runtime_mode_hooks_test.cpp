// anolishq/anolis#542: mode-transition hooks through a real Runtime. The
// empty-inventory helper in --stop-chain mode lists gpio0, which has no
// functions, so a hook call to it fails in the call router, and motor0, whose
// set_pwm it answers OK and appends to <dir>/calls.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "control/mode_manager.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"

namespace {

using anolis::automation::RuntimeMode;

const char *kHelperPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

constexpr const char *kFailingCall =
    "          - { device_handle: bread0/gpio0, function_name: set_pwm, args: { pwm: 0 } }\n";
constexpr const char *kMotorCall =
    "          - { device_handle: bread0/motor0, function_name: set_pwm, args: { pwm: 0 } }\n";

struct Rig {
    std::filesystem::path root;
    std::filesystem::path calls() const { return root / "calls"; }
};

// `body` is the tree's single root node.
Rig fresh_rig(const std::string &name, const std::string &body = "<AlwaysSuccess/>") {
    Rig rig{std::filesystem::path(::testing::TempDir()) / name};
    std::filesystem::remove_all(rig.root);
    std::filesystem::create_directories(rig.root / "config");
    std::ofstream(rig.root / "tree.xml") << "<root BTCPP_format=\"4\">\n  <BehaviorTree ID=\"MainTree\">\n    " << body
                                         << "\n  </BehaviorTree>\n</root>\n";
    return rig;
}

std::string calls_made(const Rig &rig) {
    std::ifstream in(rig.calls());
    std::stringstream out;
    out << in.rdbuf();
    return out.str();
}

// `hooks` is the body of automation.mode_transition_hooks.before_transition;
// `automation_extra` adds keys to the automation block.
anolis::runtime::RuntimeConfig config_for(const Rig &rig, const std::string &hooks,
                                          const std::string &automation_extra = "") {
    const auto path = rig.root / "config" / "runtime.yaml";
    std::ofstream(path) << "runtime:\n  data_dir: \"" << (rig.root / "data").generic_string()
                        << "\"\nhttp:\n  enabled: false\nproviders:\n  - id: bread0\n    command: \"" << kHelperPath
                        << "\"\n    args: [\"--stop-chain\", \"" << rig.root.generic_string()
                        << "\"]\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
                           "polling:\n  interval_ms: 100\ntelemetry:\n  enabled: false\n"
                           "safety:\n  on_startup: leave\n"
                           "automation:\n  enabled: true\n  behavior_tree: \""
                        << (rig.root / "tree.xml").generic_string() << "\"\n"
                        << automation_extra << "  mode_transition_hooks:\n    before_transition:\n"
                        << hooks;
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

// A failing call in a fail_on_error hook must not stop the rest of the FAULT
// safe state: FAULT commits regardless, so a veto would only skip the calls
// after it, in that hook and in every later one.
void expect_fault_hooks_all_run(const std::string &test_name, const std::string &fail_on_error_line) {
    const auto rig = fresh_rig(test_name);
    anolis::runtime::Runtime runtime(config_for(rig, std::string("      - to: FAULT\n") + fail_on_error_line +
                                                         "        calls:\n" + kFailingCall + kMotorCall +
                                                         "      - to: FAULT\n        fail_on_error: false\n"
                                                         "        calls:\n" +
                                                         kMotorCall));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    auto *mode = runtime.get_mode_manager();
    ASSERT_NE(mode, nullptr);
    ASSERT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
    ASSERT_EQ(calls_made(rig), "");

    EXPECT_TRUE(mode->set_mode(RuntimeMode::FAULT, error)) << error;
    EXPECT_EQ(mode->current_mode(), RuntimeMode::FAULT);
    EXPECT_EQ(calls_made(rig), "motor0/1\nmotor0/1\n");
    runtime.shutdown();
}

}  // namespace

TEST(RuntimeModeHooksTest, FaultHookFailureWithDefaultFailOnErrorStillIssuesTheRemainingCalls) {
    expect_fault_hooks_all_run("anolis-542-default", "");
}

TEST(RuntimeModeHooksTest, FaultHookFailureWithFailOnErrorTrueStillIssuesTheRemainingCalls) {
    expect_fault_hooks_all_run("anolis-542-explicit", "        fail_on_error: true\n");
}

// #1193: a stop that drives nothing itself lists the FAULT hooks that failed. A
// change to FAULT at the same time has a list of its own, and neither gets the
// other's calls. Whichever commits second may have run no hook at all.
TEST(RuntimeModeHooksTest, AStopAndAModeChangeAtOnceEachListTheirOwnFailedHooks) {
    const auto rig = fresh_rig("anolis-1193-at-once");
    anolis::runtime::Runtime runtime(
        config_for(rig, std::string("      - to: FAULT\n        calls:\n") + kFailingCall + kMotorCall + kFailingCall));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    auto *mode = runtime.get_mode_manager();
    ASSERT_NE(mode, nullptr);
    auto &safe_state = runtime.get_safe_state();

    ASSERT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
    const auto alone = safe_state.trigger("test");
    ASSERT_EQ(alone.failed_hook_calls.size(), 2U);
    EXPECT_EQ(alone.failed_hook_calls[0].device_handle, "bread0/gpio0");
    EXPECT_FALSE(alone.failed_hook_calls[0].may_have_run);
    EXPECT_FALSE(alone.safe_state_achieved);
    EXPECT_TRUE(alone.actions.empty());

    for (int round = 0; round < 20; ++round) {
        ASSERT_FALSE(safe_state.clear().has_value());
        ASSERT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
        std::vector<anolis::automation::FailedHookCall> of_change;
        std::thread change([&] {
            std::string refusal;
            EXPECT_TRUE(mode->set_mode(RuntimeMode::FAULT, refusal, &of_change)) << refusal;
        });
        const auto stop = safe_state.trigger("test");
        change.join();
        const auto failed = [](const auto &calls) {
            return std::count_if(calls.begin(), calls.end(),
                                 [](const auto &call) { return call.device_handle == "bread0/gpio0"; });
        };
        const auto by_stop = failed(stop.failed_hook_calls);
        const auto by_change = failed(of_change);
        EXPECT_TRUE(by_stop == 0 || by_stop == 2) << by_stop;
        EXPECT_TRUE(by_change == 0 || by_change == 2) << by_change;
        EXPECT_GE(by_stop + by_change, 2);
        EXPECT_EQ(stop.failed_hook_calls.size(), static_cast<size_t>(by_stop)) << "a stop's own calls are not held";
    }
    runtime.shutdown();
}

#ifndef _WIN32
// #986: bread0, stopped with SIGSTOP so that it answers nothing, and other0,
// which is healthy. bread0's calls are declared first.
class SilentProviderTest : public ::testing::Test {
protected:
    using Clock = std::chrono::steady_clock;
    enum class Path { Before, After, AllAfter, Stop };

    void start(const std::string &name, Path path, bool poll = false) {
        namespace fs = std::filesystem;
        rig_ = fresh_rig(name);
        fs::create_directories(rig_.root / "other");
        fs::create_directories(rig_.root / "pids");
        auto config =
            config_for(rig_, std::string("      - to: FAULT\n        calls:\n") + kMotorCall + kMotorCall + kMotorCall);
        ASSERT_FALSE(HasFailure()) << "the config did not load";
        auto &bread = config.providers.at(0);
        bread.timeout_ms = timeout_ms_;
        bread.executor_failures = executor_failures_;
        bread.args.insert(bread.args.end(), {"--pid-dir", (rig_.root / "pids").string()});
        auto other = bread;
        other.id = "other0";
        other.args = {"--stop-chain", (rig_.root / "other").string()};
        config.providers.push_back(other);
        config.polling.interval_ms = 100;
        auto &hooks = config.automation.mode_transition_hooks;
        auto others = hooks.before_transition;
        others.at(0).calls.resize(1);
        others.at(0).calls.at(0).device_handle = "other0/motor0";
        if (path == Path::Before) {
            hooks.before_transition.push_back(others.at(0));
        } else if (path == Path::After) {
            hooks.after_transition = others;
        } else if (path == Path::AllAfter) {
            hooks.after_transition = hooks.before_transition;
            hooks.after_transition.push_back(others.at(0));
            hooks.before_transition.clear();
        } else {
            config.safety.safe_state.hooks = hooks.before_transition.at(0).calls;
            config.safety.safe_state.hooks.push_back(others.at(0).calls.at(0));
            hooks.before_transition.clear();
        }
        if (silent_from_startup_) {
            std::ofstream(rig_.root / "silent") << "1";
            config.safety.on_startup = anolis::runtime::StartupOutputs::SafeState;
        }
        runtime_ = std::make_unique<anolis::runtime::Runtime>(config);
        std::string error;
        ASSERT_TRUE(runtime_->initialize(error)) << error;
        ASSERT_TRUE(runtime_->get_mode_manager()->set_mode(RuntimeMode::MANUAL, error)) << error;
        pid_ = std::stoi(fs::directory_iterator(rig_.root / "pids")->path().filename().string());
        if (silent_from_startup_) {
            return;
        }
        ASSERT_EQ(kill(pid_, SIGSTOP), 0);
        if (poll) {  // run() would start it
            runtime_->get_state_cache().start_polling(runtime_->get_provider_registry());
        }
    }

    // How long after `act` began other0 had its call, in ms; -1 when it had none.
    template <typename Act>
    long other_called_after(Act act) {
        std::atomic<long> after{-1};
        std::atomic<bool> done{false};
        const auto began = Clock::now();
        std::thread watch([&] {
            while (after.load() < 0 && !done.load()) {
                if (std::filesystem::exists(rig_.root / "other" / "calls")) {
                    after = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        act();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        done = true;
        watch.join();
        return after.load();
    }

    void TearDown() override {
        if (pid_ > 0) {
            kill(pid_, SIGCONT);
        }
        if (runtime_) {
            runtime_->get_state_cache().stop_polling();
            runtime_->shutdown();
        }
    }

    bool to_fault() {
        std::string error;
        return runtime_->get_mode_manager()->set_mode(RuntimeMode::FAULT, error);
    }

    Rig rig_;
    std::unique_ptr<anolis::runtime::Runtime> runtime_;
    pid_t pid_ = 0;
    int timeout_ms_ = 1000;
    int executor_failures_ = 3;
    bool silent_from_startup_ = false;
};

TEST_F(SilentProviderTest, FaultHooksOfTheOthersWaitOneTimeout) {
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-before", Path::Before));
    const long after = other_called_after([&] { EXPECT_TRUE(to_fault()); });
    EXPECT_GE(after, 900) << "control: bread0's first call is made first, and times out";
    EXPECT_LT(after, 1900);
}

TEST_F(SilentProviderTest, AfterTransitionHooksOfTheOthersWaitOneTimeout) {
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-after", Path::After));
    const long after = other_called_after([&] { EXPECT_TRUE(to_fault()); });
    EXPECT_GE(after, 900) << "control: bread0's first call is made first, and times out";
    EXPECT_LT(after, 1900);
}

TEST_F(SilentProviderTest, AfterTransitionHooksWaitOneTimeoutForOneAmongThem) {
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-all-after", Path::AllAfter));
    const long after = other_called_after([&] { EXPECT_TRUE(to_fault()); });
    EXPECT_GE(after, 900) << "control: bread0's first call is made first, and times out";
    EXPECT_LT(after, 1900);
}

// With a poll already waiting for bread0, the stop does not wait for that and
// then for a call of its own.
TEST_F(SilentProviderTest, AStopWaitsOneTimeoutWithAReadInProgress) {
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-stop", Path::Stop, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    ASSERT_TRUE(runtime_->get_provider_registry().get_provider("bread0")->is_available());
    const long after = other_called_after([&] { runtime_->get_safe_state().trigger("test"); });
    EXPECT_GE(after, 0) << "other0 had no call";
    EXPECT_LT(after, 1500);
}

// Startup reads every device before it runs the safe state: a provider that
// answered discovery and nothing since holds the others up for one timeout. The
// time includes starting both providers.
TEST_F(SilentProviderTest, TheStartupSafeStateWaitsOneTimeout) {
    silent_from_startup_ = true;
    timeout_ms_ = 2000;
    const auto began = Clock::now();
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-startup", Path::Stop));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
    EXPECT_TRUE(std::filesystem::exists(rig_.root / "other" / "calls")) << "other0 had no call";
    EXPECT_GE(took, 1900) << "control: startup waited for bread0";
    EXPECT_LT(took, 5500) << "three timeouts are 6000";
}

// controller_loss.executor_failures reaches the session.
TEST_F(SilentProviderTest, WithOneAllowedTheFirstMissedReadEndsTheSession) {
    executor_failures_ = 1;
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-one", Path::Before, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(1900));
    EXPECT_FALSE(runtime_->get_provider_registry().get_provider("bread0")->is_available());
}

TEST_F(SilentProviderTest, WithThreeAllowedTheFirstMissedReadDoesNot) {
    ASSERT_NO_FATAL_FAILURE(start("anolis-986-three", Path::Before, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(1900));
    EXPECT_TRUE(runtime_->get_provider_registry().get_provider("bread0")->is_available());
}
#endif

// #986: requests that wait for bread0 when the stop comes are served after its
// first call. That is a declared safe_state call, or a FAULT hook, before or after
// the change, which the stop lets through when nothing is declared (#251).
enum class StopCalls { Declared, HookBefore, HookAfter };

void expect_the_stop_goes_first(const std::string &name, StopCalls calls) {
    const auto rig = fresh_rig(name);
    auto config = config_for(rig, std::string("      - to: FAULT\n        calls:\n") + kMotorCall);
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    auto &hooks = config.automation.mode_transition_hooks;
    if (calls == StopCalls::Declared) {
        config.safety.safe_state.hooks = hooks.before_transition.at(0).calls;
        hooks.before_transition.clear();
    } else if (calls == StopCalls::HookAfter) {
        hooks.after_transition.swap(hooks.before_transition);
    }
    auto &bread = config.providers.at(0);
    bread.timeout_ms = 9000;
    bread.args.insert(bread.args.end(), {"--stop-chain-estop", "--log-requests", (rig.root / "requests").string()});
    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    ASSERT_TRUE(runtime.get_mode_manager()->set_mode(RuntimeMode::MANUAL, error)) << error;
    const auto requests = [&] {
        std::ifstream in(rig.root / "requests");
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) {
            lines.push_back(line);
        }
        return lines;
    };
    const auto before = requests().size();

    std::ofstream(rig.root / "hold_read") << "1";
    const auto session = runtime.get_provider_registry().get_provider("bread0");
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {  // the first is in progress, the others wait
        threads.emplace_back([&] { (void)session->read("gpio0", {"chain_open"}); });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    threads.emplace_back([&] { runtime.get_safe_state().trigger("test"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(requests().size(), before + 1) << "control: one read in progress";
    std::filesystem::remove(rig.root / "hold_read");
    for (auto &thread : threads) {
        thread.join();
    }
    const auto served = requests();
    ASSERT_GE(served.size(), before + 5);
    EXPECT_EQ(served.at(before), "read gpio0");
    EXPECT_EQ(served.at(before + 1), "call motor0/1");
    // The read after the call goes first as well. The turn is free between the
    // two, so a waiting read may come in between, normally one at most. Without
    // the priority all three would.
    const auto after = std::find(served.begin() + static_cast<std::ptrdiff_t>(before), served.end(), "read motor0");
    EXPECT_LE(after - served.begin(), static_cast<std::ptrdiff_t>(before) + 4);
    runtime.shutdown();
}

TEST(RuntimeModeHooksTest, AStopGoesAheadOfTheRequestsThatWait) {
    expect_the_stop_goes_first("anolis-986-first", StopCalls::Declared);
}

TEST(RuntimeModeHooksTest, AHookThatAStopLetsThroughGoesAheadToo) {
    expect_the_stop_goes_first("anolis-986-first-hook", StopCalls::HookBefore);
}

TEST(RuntimeModeHooksTest, AHookAfterTheChangeThatAStopLetsThroughGoesAheadToo) {
    expect_the_stop_goes_first("anolis-986-first-after", StopCalls::HookAfter);
}

// Any other target keeps the veto: the transition is refused and the calls
// after the failure are not issued.
TEST(RuntimeModeHooksTest, NonFaultHookFailureStillVetoesTheTransition) {
    const auto rig = fresh_rig("anolis-542-veto");
    anolis::runtime::Runtime runtime(
        config_for(rig, std::string("      - to: IDLE\n        calls:\n") + kFailingCall + kMotorCall));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    auto *mode = runtime.get_mode_manager();
    ASSERT_NE(mode, nullptr);
    ASSERT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;

    EXPECT_FALSE(mode->set_mode(RuntimeMode::IDLE, error));
    EXPECT_NE(error.find("bread0/gpio0 set_pwm"), std::string::npos) << error;
    EXPECT_EQ(mode->current_mode(), RuntimeMode::MANUAL);
    EXPECT_EQ(calls_made(rig), "");
    runtime.shutdown();
}

namespace {

// #596: a tree whose root returns SUCCESS or FAILURE after one device call.
constexpr const char *kOneShotSuccess =
    "<Sequence>\n      <CallDevice device_handle=\"bread0/motor0\" function_name=\"set_pwm\" "
    "args='json:{\"pwm\":0}'/>\n      <AlwaysSuccess/>\n    </Sequence>";
constexpr const char *kOneShotFailure =
    "<Sequence>\n      <CallDevice device_handle=\"bread0/motor0\" function_name=\"set_pwm\" "
    "args='json:{\"pwm\":0}'/>\n      <AlwaysFailure/>\n    </Sequence>";
// A FAULT hook, so the refuse-hookless gate admits AUTO. It never fires here.
const std::string kFaultHook = std::string("      - to: FAULT\n        calls:\n") + kMotorCall;

size_t count_of(const std::string &text, const std::string &needle) {
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
        ++count;
    }
    return count;
}

// Runs the runtime's main loop, and so the BT tick loop, for its lifetime.
class MainLoop {
public:
    explicit MainLoop(anolis::runtime::Runtime &runtime) : runtime_(runtime) {
        anolis::runtime::SignalHandler::install();
        thread_ = std::thread([this] { runtime_.run(); });
    }
    MainLoop(const MainLoop &) = delete;
    MainLoop &operator=(const MainLoop &) = delete;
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

// Enters AUTO, lets the tree run for 600 ms (6 ticks at the default 10 Hz),
// and returns what the runtime logged meanwhile. The log is captured before the
// main loop starts and released after it joins, so no thread writes to it
// while it is swapped.
std::string run_in_auto(anolis::runtime::Runtime &runtime) {
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    {
        MainLoop loop(runtime);
        std::string error;
        auto *mode = runtime.get_mode_manager();
        EXPECT_NE(mode, nullptr);
        if (mode != nullptr) {
            EXPECT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
            EXPECT_TRUE(mode->set_mode(RuntimeMode::AUTO, error)) << error;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
    }
    std::cerr.rdbuf(old);
    return captured.str();
}

}  // namespace

// Under on_terminal: stop, a root that returns SUCCESS ends the run: its call
// is made once, not once per tick.
TEST(RuntimeModeHooksTest, StopOnTerminalCallsAOneShotTreeOnce) {
    const auto rig = fresh_rig("anolis-596-stop-success", kOneShotSuccess);
    anolis::runtime::Runtime runtime(config_for(rig, kFaultHook, "  on_terminal: stop\n"));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;

    const std::string log = run_in_auto(runtime);

    EXPECT_EQ(calls_made(rig), "motor0/1\n") << log;
    EXPECT_EQ(count_of(log, "BT completed successfully"), 1u) << log;
}

TEST(RuntimeModeHooksTest, StopOnTerminalCallsATreeThatFailsOnce) {
    const auto rig = fresh_rig("anolis-596-stop-failure", kOneShotFailure);
    anolis::runtime::Runtime runtime(config_for(rig, kFaultHook, "  on_terminal: stop\n"));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;

    const std::string log = run_in_auto(runtime);

    EXPECT_EQ(calls_made(rig), "motor0/1\n") << log;
    EXPECT_EQ(count_of(log, "BT failed"), 1u) << log;
}

// The default, repeat, keeps re-ticking a terminal root, as control-loop trees
// rely on, but logs the terminal result once per change, not once per tick.
TEST(RuntimeModeHooksTest, RepeatOnTerminalReticksAndLogsTheResultOnce) {
    const auto rig = fresh_rig("anolis-596-repeat", kOneShotSuccess);
    anolis::runtime::Runtime runtime(config_for(rig, kFaultHook));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;

    const std::string log = run_in_auto(runtime);

    EXPECT_GE(count_of(calls_made(rig), "motor0/1\n"), 3u) << log;
    EXPECT_EQ(count_of(log, "BT completed successfully"), 1u) << log;
}

namespace {

// anolis#678: bread0/gpio0 has no set_pwm, so the router refuses this call.
constexpr const char *kRefusedEveryTick =
    "<CallDevice device_handle=\"bread0/gpio0\" function_name=\"set_pwm\" args='json:{\"pwm\":0}'/>";

}  // namespace

// anolis#678: automation.max_consecutive_call_failures sets how many failures
// in a row of the same call fault the runtime. At 1, the first refusal enters
// FAULT, and FAULT runs the declared AUTO -> FAULT hook: the safe state.
TEST(RuntimeModeHooksTest, CallFailureLimitFromConfigFaultsAndRunsTheSafeState) {
    const auto rig = fresh_rig("anolis-678-limit", kRefusedEveryTick);
    anolis::runtime::Runtime runtime(config_for(rig, kFaultHook, "  max_consecutive_call_failures: 1\n"));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;

    const std::string log = run_in_auto(runtime);

    EXPECT_NE(log.find("bread0/gpio0 set_pwm failed once"), std::string::npos) << log;
    EXPECT_EQ(calls_made(rig), "motor0/1\n") << log;
}

// anolis#567: a parameter ParameterManager refuses to define fails startup
// rather than leaving the tree to run without it. load_config refuses both of
// these, so each is put into the config after it loads.
TEST(RuntimeModeHooksTest, AParameterThatCannotBeDefinedFailsInitialization) {
    const auto rig = fresh_rig("anolis-567-define");
    const auto loaded = config_for(rig, kFaultHook,
                                   "  parameters:\n"
                                   "    - { name: setpoint, type: double, default: 50.0, min: 0.0, max: 100.0 }\n");
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";

    auto duplicate = loaded;
    duplicate.automation.parameters.push_back(duplicate.automation.parameters.front());
    auto out_of_range = loaded;
    out_of_range.automation.parameters.front().default_value = 150.0;

    for (const auto *config : {&duplicate, &out_of_range}) {
        anolis::runtime::Runtime runtime(*config);
        std::string error;
        EXPECT_FALSE(runtime.initialize(error));
        EXPECT_EQ(error, "Failed to define automation parameter 'setpoint'");
        runtime.shutdown();
    }
}

// anolis#808: what --check-config refuses about a tree and its config is
// refused at start too: a GetParameter reading an undeclared parameter.
TEST(RuntimeModeHooksTest, ATreeReadingAnUndeclaredParameterFailsInitialization) {
    const auto rig = fresh_rig("anolis-808-undeclared", R"(<GetParameter param="not_declared" value="{v}"/>)");
    anolis::runtime::Runtime runtime(config_for(rig, kFaultHook));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    EXPECT_FALSE(runtime.initialize(error));
    EXPECT_NE(error.find("not_declared"), std::string::npos) << error;
    // Refused before any provider started: the helper's devices never
    // registered.
    EXPECT_EQ(0U, runtime.get_registry().device_count());
    runtime.shutdown();
}

// The tree is read again once providers have started; a file that changed
// in between is checked too, not run on the strength of the first check.
TEST(RuntimeModeHooksTest, ATreeChangedWhileProvidersStartIsCheckedAgain) {
#ifdef _WIN32
    GTEST_SKIP() << "the provider swaps the tree through /bin/sh";
#endif
    const auto rig = fresh_rig("anolis-808-changed");
    std::ofstream(rig.root / "bad.xml") << "<root BTCPP_format=\"4\">\n  <BehaviorTree ID=\"MainTree\">\n    "
                                        << R"(<GetParameter param="not_declared" value="{v}"/>)"
                                        << "\n  </BehaviorTree>\n</root>\n";
    auto config = config_for(rig, kFaultHook);
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    // The provider swaps the tree in as it starts, then runs the helper.
    auto &provider = config.providers.at(0);
    provider.args = {"-c", "cp '" + (rig.root / "bad.xml").string() + "' '" + (rig.root / "tree.xml").string() +
                               "' && exec '" + provider.command + "' --stop-chain '" + rig.root.string() + "'"};
    provider.command = "/bin/sh";
    anolis::runtime::Runtime runtime(config);
    std::string error;
    EXPECT_FALSE(runtime.initialize(error));
    EXPECT_NE(error.find("not_declared"), std::string::npos) << error;
    runtime.shutdown();
}

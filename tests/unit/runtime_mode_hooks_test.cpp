// anolishq/anolis#542: mode-transition hooks through a real Runtime. The
// empty-inventory helper in --stop-chain mode lists gpio0, which has no
// functions, so a hook call to it fails in the call router, and motor0, whose
// set_pwm it answers OK and appends to <dir>/calls.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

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

#ifndef _WIN32
// #986: with a provider that does not answer, the FAULT hooks of the others run
// before the rest of its own. SIGSTOP is a provider that says nothing.
void fault_with_a_silent_provider(const std::string &name, bool after, int executor_failures, long &other_ms,
                                  std::chrono::milliseconds &whole) {
    namespace fs = std::filesystem;
    const auto rig = fresh_rig(name);
    fs::create_directories(rig.root / "other");
    fs::create_directories(rig.root / "pids");
    auto config = config_for(rig, std::string("      - to: FAULT\n        calls:\n") + kMotorCall + kMotorCall);
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    auto &bread = config.providers.at(0);
    bread.timeout_ms = 1000;
    bread.executor_failures = executor_failures;
    bread.args.insert(bread.args.end(), {"--pid-dir", (rig.root / "pids").string()});
    auto other = bread;
    other.id = "other0";
    other.args = {"--stop-chain", (rig.root / "other").string()};
    config.providers.push_back(other);
    auto &calls = config.automation.mode_transition_hooks.before_transition.at(0).calls;
    calls.push_back(calls.at(0));
    calls.back().device_handle = "other0/motor0";
    config.polling.interval_ms = 60000;  // the hooks' calls are the only ones
    if (after) {
        config.automation.mode_transition_hooks.after_transition =
            std::move(config.automation.mode_transition_hooks.before_transition);
        config.automation.mode_transition_hooks.before_transition.clear();
    }

    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    auto *mode = runtime.get_mode_manager();
    ASSERT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
    const pid_t pid = std::stoi(fs::directory_iterator(rig.root / "pids")->path().filename().string());
    ASSERT_EQ(kill(pid, SIGSTOP), 0);

    const auto start = std::chrono::steady_clock::now();
    std::atomic<long> other_after_ms{-1};
    std::thread watch([&] {
        while (other_after_ms.load() < 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(8)) {
            if (fs::exists(rig.root / "other" / "calls")) {
                other_after_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    EXPECT_TRUE(mode->set_mode(RuntimeMode::FAULT, error)) << error;
    whole = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    watch.join();
    kill(pid, SIGCONT);
    other_ms = other_after_ms.load();
    runtime.shutdown();
}

void expect_others_first(const std::string &name, bool after) {
    long other_ms = -1;
    std::chrono::milliseconds whole{0};
    fault_with_a_silent_provider(name, after, 3, other_ms, whole);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    EXPECT_GE(other_ms, 900) << "control: bread0's first call is made first, and times out";
    EXPECT_LT(other_ms, 1700) << "it waited for bread0's second call";
    EXPECT_GE(whole.count(), 1900) << "bread0's second call was not made";
}

TEST(RuntimeModeHooksTest, FaultHooksDoNotWaitForAProviderThatDoesNotAnswer) {
    expect_others_first("anolis-986-before", false);
}

TEST(RuntimeModeHooksTest, AfterFaultHooksDoNotWaitForAProviderThatDoesNotAnswer) {
    expect_others_first("anolis-986-after", true);
}

// controller_loss.executor_failures reaches the session: with 1, the first call
// that is not answered ends it, and the second fails without a wait.
TEST(RuntimeModeHooksTest, ExecutorFailuresOfOneEndsTheSessionAtTheFirstTimeout) {
    long other_ms = -1;
    std::chrono::milliseconds whole{0};
    fault_with_a_silent_provider("anolis-986-one", false, 1, other_ms, whole);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    EXPECT_GE(whole.count(), 900) << "control: the first call times out";
    EXPECT_LT(whole.count(), 1700);
}
#endif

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

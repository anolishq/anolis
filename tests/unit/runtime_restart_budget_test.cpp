// anolishq/anolis#556: restart_policy.timeout_ms bounds the whole restart
// attempt. Hello and WaitReady share it, so a replacement that cannot be ready
// within it is refused while it starts, not after it is up; unset, it is
// hello_timeout_ms + ready_timeout_ms, so a provider slower to be ready than
// the old 30 s default can be restarted when that leaves room for discovery.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>

#include <cerrno>
#endif

#include "provider/provider_handle.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"

namespace {

const char *kEmptyInventoryProviderPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

// `restart_policy` is the YAML of the policy's own keys, indented under it.
std::string config_yaml(const std::string &runtime, const std::string &args, int hello_timeout_ms, int ready_timeout_ms,
                        const std::string &restart_policy, int rpc_timeout_ms = 2000) {
    return "runtime: " + runtime + R"(
http:
  enabled: false
providers:
  - id: bread0
    command: ")" +
           std::string(kEmptyInventoryProviderPath) +
           R"("
    args: [)" +
           args + R"(]
    timeout_ms: )" +
           std::to_string(rpc_timeout_ms) + R"(
    hello_timeout_ms: )" +
           std::to_string(hello_timeout_ms) + R"(
    ready_timeout_ms: )" +
           std::to_string(ready_timeout_ms) + R"(
    restart_policy:
      enabled: true
      max_attempts: 1
      backoff_ms: [50]
      success_reset_ms: 100
)" + restart_policy +
           R"(polling:
  interval_ms: 200
telemetry:
  enabled: false
)";
}

std::filesystem::path scratch_dir(const std::string &name) {
    const auto dir = std::filesystem::path(::testing::TempDir()) / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::string quoted(const std::filesystem::path &path) { return "\"" + path.generic_string() + "\""; }

anolis::runtime::RuntimeConfig load(const std::filesystem::path &dir, const std::string &yaml) {
    const auto path = dir / "runtime.yaml";
    std::ofstream(path) << yaml;
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

// Runs the main loop until `done` returns true or `limit` passes, with the log
// captured. Returns whether `done` returned true. The log is read only after the
// loop has joined, so nothing reads it while the runtime writes it.
template <typename Done>
bool run_until(anolis::runtime::Runtime &runtime, const std::filesystem::path &trigger, std::chrono::seconds limit,
               Done done, std::string &log) {
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    // run() ends only on the signal latch; install() clears it before and after.
    anolis::runtime::SignalHandler::install();
    std::thread loop([&runtime] { runtime.run(); });
    std::ofstream(trigger) << "exit";  // the helper removes it and exits

    bool reached = false;
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            reached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::raise(SIGTERM);
    loop.join();
    runtime.shutdown();
    anolis::runtime::SignalHandler::install();
    std::cerr.rdbuf(old);
    log = captured.str();
    return reached;
}

}  // namespace

// The issue's case: WaitReady takes longer than the old 30 s default of
// timeout_ms but well inside ready_timeout_ms. Boot accepts it, and with
// timeout_ms unset the restart now has hello_timeout_ms + ready_timeout_ms, so
// it succeeds. Before, every attempt was refused after start() and, with a
// budget of one attempt, the circuit opened for the 60 s probe interval.
TEST(RuntimeRestartBudgetTest, AProviderSlowerToBeReadyThanTheOldDefaultRestartsWithTheDefaultBudget) {
    const auto dir = scratch_dir("anolis-556-default-budget");
    const auto trigger = dir / "exit-now";
    const auto slow = dir / "slow-ready";
    const auto config = load(dir, config_yaml("{}",
                                              "\"--exit-when\", " + quoted(trigger) + ", \"--slow-ready-when\", " +
                                                  quoted(slow) + ", \"--ready-delay-ms\", \"31000\"",
                                              2000, 40000, ""));
    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    const auto first = runtime.get_provider_registry().get_provider("bread0");
    ASSERT_NE(first, nullptr);
    std::ofstream(slow) << "slow";  // boot was fast; every restart waits 31 s for WaitReady

    std::shared_ptr<anolis::provider::Provider> current;
    std::string log;
    const bool restarted = run_until(
        runtime, trigger, std::chrono::seconds(45),
        [&] {
            current = runtime.get_provider_registry().get_provider("bread0");
            return current != nullptr && current != first && current->is_available();
        },
        log);

    EXPECT_TRUE(restarted) << "the provider was not restarted within 45 s\n" << log;
    EXPECT_EQ(log.find("Restart timeout exceeded"), std::string::npos) << log;
    std::filesystem::remove_all(dir);
}

// #1117: a restarted provider's new handle is given the old one's turn, so
// exchanges on the two wait for each other.
TEST(RuntimeRestartBudgetTest, ARestartedProviderKeepsItsTurn) {
    const auto dir = scratch_dir("anolis-1117-turn");
    const auto trigger = dir / "exit-now";
    anolis::runtime::Runtime runtime(
        load(dir, config_yaml("{}", "\"--exit-when\", " + quoted(trigger), 2000, 5000, "")));
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    const auto first = std::dynamic_pointer_cast<anolis::provider::ProviderHandle>(
        runtime.get_provider_registry().get_provider("bread0"));
    ASSERT_NE(first, nullptr);

    std::shared_ptr<anolis::provider::Provider> current;
    std::string log;
    const bool restarted = run_until(
        runtime, trigger, std::chrono::seconds(30),
        [&] {
            current = runtime.get_provider_registry().get_provider("bread0");
            return current != nullptr && current != first && current->is_available();
        },
        log);
    ASSERT_TRUE(restarted) << "the provider was not restarted within 30 s\n" << log;
    const auto replacement = std::dynamic_pointer_cast<anolis::provider::ProviderHandle>(current);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->turn(), first->turn());
    std::filesystem::remove_all(dir);
}

// #1131: a restart withdraws the provider, then publishes the new session and
// its devices in one step, so the provider's generation moves by two for it;
// publishing the devices and the session apart would move it by three, with a
// moment between in which the new devices sat beside the old session.
TEST(RuntimeRestartBudgetTest, ARestartPublishesTheSessionAndItsDevicesInOneStep) {
    const auto dir = scratch_dir("anolis-1131-publish");
    const auto trigger = dir / "exit-now";
    // A sensor device in both inventories: the file that would drop it never exists.
    anolis::runtime::Runtime runtime(load(
        dir,
        config_yaml("{}", "\"--exit-when\", " + quoted(trigger) + ", \"--sensor-unless\", " + quoted(dir / "never"),
                    2000, 5000, "")));
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    const auto before = runtime.get_registry().inventory();
    const auto *published = before->find_provider("bread0");
    ASSERT_NE(published, nullptr);
    const auto first = published->session;
    const auto generation = published->generation;
    const auto devices = before->devices().size();
    ASSERT_GT(devices, 0U);

    std::shared_ptr<const anolis::registry::Inventory> after;
    std::string log;
    const bool restarted = run_until(
        runtime, trigger, std::chrono::seconds(30),
        [&] {
            after = runtime.get_registry().inventory();
            const auto *now = after->find_provider("bread0");
            return now != nullptr && now->session != nullptr && now->session != first && now->session->is_available();
        },
        log);
    ASSERT_TRUE(restarted) << "the provider was not restarted within 30 s\n" << log;
    EXPECT_EQ(after->find_provider("bread0")->generation, generation + 2);
    EXPECT_FALSE(after->find_provider("bread0")->withdrawn) << "published again after the withdraw";
    EXPECT_EQ(after->devices().size(), devices);
    std::filesystem::remove_all(dir);
}

// #981: a restart checks the declared rates of the provider it replaced. A
// signal that is gone is an error in the log, and the runtime keeps running.
// Another provider that is down cannot say its device is missing, so its
// entries are not checked again and reported as a config error.
TEST(RuntimeRestartBudgetTest, ARestartReportsOnlyItsOwnProvidersUnsampledRates) {
    const auto dir = scratch_dir("anolis-981-restart");
    const auto trigger = dir / "exit-now";
    const auto other_trigger = dir / "other-exit-now";
    const auto drop = dir / "drop-sensor";
    std::string yaml = config_yaml(
        "{}", "\"--exit-when\", " + quoted(trigger) + ", \"--sensor-unless\", " + quoted(drop), 2000, 5000, "");
    const std::string polling = "polling:\n  interval_ms: 200\n";
    const auto at = yaml.find(polling);
    ASSERT_NE(at, std::string::npos);
    yaml.replace(at, polling.size(),
                 "  - id: other0\n    command: \"" + std::string(kEmptyInventoryProviderPath) +
                     "\"\n    args: [\"--exit-when\", " + quoted(other_trigger) + "]\n" + polling +
                     "  min_rates:\n"
                     "    - {device_handle: bread0/sensor0, signal_id: ok, min_hz: 5}\n"
                     "    - {device_handle: other0/dcmt0, signal_id: input, min_hz: 5}\n");
    anolis::runtime::Runtime runtime(load(dir, yaml));
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;  // other0 reports dcmt0 missing: a warning
    const auto first = runtime.get_provider_registry().get_provider("bread0");
    const auto other = runtime.get_provider_registry().get_provider("other0");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(other, nullptr);

    std::ofstream(other_trigger) << "exit";
    const auto down_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (other->is_available() && std::chrono::steady_clock::now() < down_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_FALSE(other->is_available());
    std::ofstream(drop) << "drop";  // the restarted helper will not list sensor0

    std::string log;
    const bool restarted = run_until(
        runtime, trigger, std::chrono::seconds(10),
        [&] {
            const auto current = runtime.get_provider_registry().get_provider("bread0");
            return current != nullptr && current != first && current->is_available();
        },
        log);

    EXPECT_TRUE(restarted) << log;
    EXPECT_NE(log.find("[ERROR] [Runtime] preflight: polling.min_rates: no registered device 'bread0/sensor0'"),
              std::string::npos)
        << log;
    EXPECT_EQ(log.find("other0/dcmt0"), std::string::npos) << log;
    std::filesystem::remove_all(dir);
}

#ifndef _WIN32
namespace {

// The helpers' PIDs, from the files `--pid-dir` leaves.
std::vector<pid_t> launched(const std::filesystem::path &dir) {
    std::vector<pid_t> pids;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        pids.push_back(static_cast<pid_t>(std::stol(entry.path().filename().string())));
    }
    return pids;
}

// Gone, and reaped: a zombie still answers kill(pid, 0), so a replacement that
// was killed but never waited for counts as alive.
bool gone(pid_t pid) { return ::kill(pid, 0) == -1 && errno == ESRCH; }

}  // namespace
#endif

namespace {

using Limits = std::map<std::string, std::chrono::milliseconds>;

// #1234: bread0 restarts beside other0, which is not restarted when it is down.
// Each has sensor0, whose watchdog timeout is what `<id>-watchdog` holds, and the
// limit on the gap between polls is three quarters of it. Each restart of bread0
// comes with a new timeout for it, so its limit says when the restart has given
// the limits, all of them at once.
class RestartHealthTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ =
            scratch_dir(std::string("anolis-1234-") + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::create_directories(dir_ / "other0-pids");
        set_watchdog("bread0", "1000");
        set_watchdog("other0", "2000");
    }
    void TearDown() override {
        stop();
        std::filesystem::remove_all(dir_);
    }

    void start(int interval_ms = 200, const std::string &more_polling = "", int other_timeout_ms = 30000) {
        const auto args = [&](const std::string &id) {
            return "\"--sensor-unless\", " + quoted(dir_ / (id + "-no-sensor")) + ", \"--watchdog-from\", " +
                   quoted(dir_ / (id + "-watchdog")) + ", \"--exit-when\", " + quoted(dir_ / (id + "-exit")) +
                   ", \"--fail-health-when\", " + quoted(dir_ / (id + "-fails")) + ", \"--count-health\", " +
                   quoted(dir_ / (id + "-health"));
        };
        std::string yaml = config_yaml("{shutdown_timeout_ms: 500}", args("bread0"), 2000, 5000, "");
        yaml.replace(yaml.find("max_attempts: 1"), 15, "max_attempts: 3");
        yaml.replace(yaml.find("[50]"), 4, "[50, 50, 50]");
        const std::string polling = "polling:\n  interval_ms: 200\n";
        yaml.replace(yaml.find(polling), polling.size(),
                     "  - id: other0\n    command: \"" + std::string(kEmptyInventoryProviderPath) +
                         "\"\n    timeout_ms: " + std::to_string(other_timeout_ms) + "\n    args: [" + args("other0") +
                         ", \"--pid-dir\", " + quoted(dir_ / "other0-pids") +
                         "]\npolling:\n  interval_ms: " + std::to_string(interval_ms) + "\n" + more_polling);
        runtime_ = std::make_unique<anolis::runtime::Runtime>(load(dir_, yaml));
        std::string error;
        ASSERT_TRUE(runtime_->initialize(error)) << error;
        cerr_ = std::cerr.rdbuf(captured_.rdbuf());
        anolis::runtime::SignalHandler::install();
        loop_ = std::thread([this] { runtime_->run(); });
    }
    // Waits for a restart in progress. Returns the log since start().
    std::string stop() {
        if (loop_.joinable()) {
            std::raise(SIGTERM);
            loop_.join();
            runtime_->shutdown();
            anolis::runtime::SignalHandler::install();
            std::cerr.rdbuf(cerr_);
        }
        return captured_.str();
    }

    void set_watchdog(const std::string &id, const std::string &ms) const {
        std::ofstream(dir_ / (id + "-watchdog")) << ms;
    }
    void touch(const std::string &name) const { std::ofstream(dir_ / name) << "1"; }
    Limits limits() const { return runtime_->get_state_cache().poll_gap_limits(); }
    std::shared_ptr<anolis::provider::Provider> provider(const std::string &id) const {
        return runtime_->get_provider_registry().get_provider(id);
    }
    static bool wait_for(const std::function<bool()> &condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    }
    ::testing::AssertionResult restarts_with_watchdog(int ms) {
        set_watchdog("bread0", std::to_string(ms));
        touch("bread0-exit");
        if (wait_for([&] { return limits()["bread0"] == std::chrono::milliseconds(ms * 3 / 4); })) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << "the restart gave no limits within 20 s";
    }
    std::ptrdiff_t health_reads(const std::string &id) const {
        std::ifstream in(dir_ / (id + "-health"));
        return std::count(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>(), '\n');
    }

    std::filesystem::path dir_;
    std::unique_ptr<anolis::runtime::Runtime> runtime_;
    std::thread loop_;
    std::ostringstream captured_;
    std::streambuf *cerr_ = nullptr;
};

TEST_F(RestartHealthTest, AReportThatComesGivesANewLimitOrNone) {
    ASSERT_NO_FATAL_FAILURE(start());
    EXPECT_EQ(limits(),
              (Limits{{"bread0", std::chrono::milliseconds(750)}, {"other0", std::chrono::milliseconds(1500)}}));
    set_watchdog("other0", "4000");
    ASSERT_TRUE(restarts_with_watchdog(1200));
    EXPECT_EQ(limits()["other0"], std::chrono::milliseconds(3000));
    set_watchdog("other0", "");
    ASSERT_TRUE(restarts_with_watchdog(1400));
    EXPECT_EQ(limits(), (Limits{{"bread0", std::chrono::milliseconds(1050)}})) << "other0 has no watchdog now";
}

TEST_F(RestartHealthTest, AProviderThatIsDownKeepsItsLimit) {
    ASSERT_NO_FATAL_FAILURE(start());
    touch("other0-exit");
    ASSERT_TRUE(wait_for([&] { return !provider("other0")->is_available(); }));
    ASSERT_TRUE(restarts_with_watchdog(1200));
    EXPECT_EQ(limits()["other0"], std::chrono::milliseconds(1500));
}

// The limit it had was for the process that is gone.
TEST_F(RestartHealthTest, ARestartedProviderWhoseReportFailsHasNoLimit) {
    ASSERT_NO_FATAL_FAILURE(start());
    touch("bread0-fails");
    touch("bread0-exit");
    EXPECT_TRUE(wait_for([&] { return !limits().contains("bread0"); }));
    EXPECT_EQ(limits(), (Limits{{"other0", std::chrono::milliseconds(1500)}}));
}

// The rate's device is one bread0 reports missing. The read that the other
// checks use says so too.
TEST_F(RestartHealthTest, ADeclaredRateForAMissingDeviceCostsNoOtherRead) {
    ASSERT_NO_FATAL_FAILURE(
        start(200, "  min_rates:\n    - {device_handle: bread0/dcmt0, signal_id: input, min_hz: 5}\n"));
    const auto before = health_reads("bread0");
    const auto other_before = health_reads("other0");
    ASSERT_TRUE(restarts_with_watchdog(1200));
    const std::string log = stop();
    EXPECT_EQ(health_reads("bread0"), before + 1);
    EXPECT_EQ(health_reads("other0"), other_before + 1);
    EXPECT_NE(log.find("[WARN]  [Runtime] preflight: polling.min_rates: bread0/dcmt0/input is not sampled"),
              std::string::npos)
        << log;
}

#ifndef _WIN32
// A restart asked other0 in turn and waited up to its timeout_ms of 30 s. It keeps
// the limit of its last report, which came at a restart and not at startup, over
// every restart that gets none.
TEST_F(RestartHealthTest, AProviderThatHangsHoldsUpNoRestartAndKeepsItsLimit) {
    ASSERT_NO_FATAL_FAILURE(start());
    set_watchdog("other0", "4000");
    ASSERT_TRUE(restarts_with_watchdog(1200));
    ASSERT_EQ(limits()["other0"], std::chrono::milliseconds(3000));

    const pid_t other = launched(dir_ / "other0-pids").front();
    ::kill(other, SIGSTOP);
    const bool second = static_cast<bool>(restarts_with_watchdog(1400));
    const auto after_second = limits()["other0"];
    const bool third = second && restarts_with_watchdog(1600);
    const auto after_third = limits()["other0"];
    ::kill(other, SIGCONT);
    EXPECT_TRUE(second) << "the restart waited for other0";
    EXPECT_TRUE(third) << "the next restart waited for other0";
    EXPECT_EQ(after_second, std::chrono::milliseconds(3000));
    EXPECT_EQ(after_third, std::chrono::milliseconds(3000));
}

// A shutdown waits for the question a restart asked a provider that hangs. That
// is one timeout_ms, where the restart left it two questions to wait for.
TEST_F(RestartHealthTest, AShutdownDuringARestartWaitsForOneQuestionToAProviderThatHangs) {
    touch("other0-no-sensor");  // so nothing else is asked of it
    ASSERT_NO_FATAL_FAILURE(start(200, "", 2000));
    const auto first = provider("bread0");
    const pid_t other = launched(dir_ / "other0-pids").front();
    ::kill(other, SIGSTOP);
    touch("bread0-exit");
    const bool restarted = wait_for([&] { return provider("bread0") != first; });
    const std::string log = stop();
    EXPECT_TRUE(restarted) << log;
    EXPECT_TRUE(gone(other)) << log;
    const std::string timeout = "[other0] Timeout waiting for response";
    const auto at = log.find(timeout);
    ASSERT_NE(at, std::string::npos) << "it was not asked\n" << log;
    EXPECT_EQ(log.find(timeout, at + 1), std::string::npos) << "it was asked again\n" << log;
}
#endif

}  // namespace

#ifndef _WIN32

// An explicit timeout_ms smaller than hello_timeout_ms + ready_timeout_ms
// still bounds the attempt: WaitReady gets what Hello left of the 2 s, so the
// attempt is refused at about 2 s instead of when the helper answers at 9 s.
// The replacement it refused is stopped and reaped before the restart ends, so
// nothing of it runs on beside the provider entry supervision keeps retrying.
TEST(RuntimeRestartBudgetTest, ARestartThatCannotBeReadyWithinTimeoutMsIsRefusedAndItsReplacementReaped) {
    const auto dir = scratch_dir("anolis-556-refused");
    const auto pids = dir / "pids";
    std::filesystem::create_directories(pids);
    const auto trigger = dir / "exit-now";
    const auto slow = dir / "slow-ready";
    const auto config =
        load(dir, config_yaml("{shutdown_timeout_ms: 500}",
                              "\"--exit-when\", " + quoted(trigger) + ", \"--slow-ready-when\", " + quoted(slow) +
                                  ", \"--ready-delay-ms\", \"9000\", \"--pid-dir\", " + quoted(pids),
                              2000, 10000, "      timeout_ms: 2000\n"));
    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    const auto first = runtime.get_provider_registry().get_provider("bread0");
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(launched(pids).size(), 1u);
    const pid_t booted = launched(pids).front();
    std::ofstream(slow) << "slow";

    pid_t replacement = 0;
    std::chrono::steady_clock::time_point spawned;
    bool reaped = false;
    std::shared_ptr<anolis::provider::Provider> registered;
    std::string log;
    run_until(
        runtime, trigger, std::chrono::seconds(15),
        [&] {
            if (replacement == 0) {
                for (const pid_t pid : launched(pids)) {
                    if (pid != booted) {
                        replacement = pid;
                        spawned = std::chrono::steady_clock::now();
                    }
                }
                return false;
            }
            // 2 s of budget, 0.5 s for stdin EOF the helper ignores, then the
            // kill: about 3 s. Waiting out the 9 s WaitReady would take longer.
            reaped = gone(replacement);
            registered = runtime.get_provider_registry().get_provider("bread0");
            return reaped || std::chrono::steady_clock::now() - spawned > std::chrono::milliseconds(7000);
        },
        log);

    ASSERT_NE(replacement, 0) << "no replacement was launched\n" << log;
    EXPECT_TRUE(reaped) << "replacement " << replacement << " was still running 7 s after it was launched\n" << log;
    EXPECT_NE(log.find("Restart timeout exceeded for provider 'bread0'"), std::string::npos) << log;
    EXPECT_EQ(registered, first) << "a refused replacement was published";
    if (!gone(replacement)) {
        ::kill(replacement, SIGKILL);
    }
    std::filesystem::remove_all(dir);
}

// Discovery's RPCs wait their own timeout_ms, not what is left of the budget,
// so an attempt whose ListDevices outlasts the budget is checked once discovery
// is done: it is refused there, its inventory is not published, and the
// replacement is stopped.
TEST(RuntimeRestartBudgetTest, ARestartWhoseDiscoveryOutlastsTimeoutMsIsRefusedAfterDiscovery) {
    const auto dir = scratch_dir("anolis-556-discovery");
    const auto pids = dir / "pids";
    std::filesystem::create_directories(pids);
    const auto trigger = dir / "exit-now";
    const auto slow = dir / "slow";
    const auto config =
        load(dir, config_yaml("{shutdown_timeout_ms: 500}",
                              "\"--exit-when\", " + quoted(trigger) + ", \"--slow-ready-when\", " + quoted(slow) +
                                  ", \"--ready-delay-ms\", \"0\", \"--list-delay-ms\", \"4000\", "
                                  "\"--pid-dir\", " +
                                  quoted(pids),
                              2000, 10000, "      timeout_ms: 3000\n", 8000));
    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    const auto first = runtime.get_provider_registry().get_provider("bread0");
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(launched(pids).size(), 1u);
    const pid_t booted = launched(pids).front();
    std::ofstream(slow) << "slow";  // boot listed at once; a restart's ListDevices takes 4 s

    pid_t replacement = 0;
    std::chrono::steady_clock::time_point spawned;
    bool reaped = false;
    std::shared_ptr<anolis::provider::Provider> registered;
    std::string log;
    run_until(
        runtime, trigger, std::chrono::seconds(15),
        [&] {
            if (replacement == 0) {
                for (const pid_t pid : launched(pids)) {
                    if (pid != booted) {
                        replacement = pid;
                        spawned = std::chrono::steady_clock::now();
                    }
                }
                return false;
            }
            reaped = gone(replacement);
            registered = runtime.get_provider_registry().get_provider("bread0");
            return reaped || std::chrono::steady_clock::now() - spawned > std::chrono::milliseconds(9000);
        },
        log);

    ASSERT_NE(replacement, 0) << "no replacement was launched\n" << log;
    EXPECT_NE(log.find("Restart timeout exceeded for provider 'bread0' after discovery"), std::string::npos) << log;
    EXPECT_EQ(registered, first) << "a replacement that overran its budget in discovery was published\n" << log;
    EXPECT_TRUE(reaped) << "replacement " << replacement << " was still running 9 s after it was launched";
    if (!gone(replacement)) {
        ::kill(replacement, SIGKILL);
    }
    std::filesystem::remove_all(dir);
}
#endif

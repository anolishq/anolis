// anolishq/anolis#556: restart_policy.timeout_ms bounds the whole restart
// attempt. Hello and WaitReady share it, so a replacement that cannot be ready
// within it is refused while it starts, not after it is up; unset, it is
// hello_timeout_ms + ready_timeout_ms, so a provider slower to be ready than
// the old 30 s default can be restarted when that leaves room for discovery.

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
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

// #1234: other0 is frozen, as a provider that hangs is, and its timeout_ms is
// 15 s. bread0 crashes twice. A restart asked other0 for its health and waited
// that long, so the second could not begin. other0 was not read then, so the
// limit its watchdog had given before the first restart still holds: the time
// it was frozen is a gap between two reads of sensor0 that is warned about.
TEST(RuntimeRestartBudgetTest, ARestartDoesNotWaitForAnotherProviderThatHangsNorForgetItsWatchdog) {
    const auto dir = scratch_dir("anolis-1234-restart");
    const auto pids = dir / "pids";
    const auto other_pids = dir / "other-pids";
    std::filesystem::create_directories(pids);
    std::filesystem::create_directories(other_pids);
    const auto trigger = dir / "exit-now";
    const auto reads = dir / "reads";
    std::string yaml =
        config_yaml("{}", "\"--exit-when\", " + quoted(trigger) + ", \"--pid-dir\", " + quoted(pids), 2000, 5000, "");
    yaml.replace(yaml.find("max_attempts: 1"), 15, "max_attempts: 3");
    yaml.replace(yaml.find("[50]"), 4, "[50, 50, 50]");
    yaml.insert(yaml.find("polling:\n"), "  - id: other0\n    command: \"" + std::string(kEmptyInventoryProviderPath) +
                                             "\"\n    timeout_ms: 15000\n    args: [\"--sensor-unless\", " +
                                             quoted(dir / "never") + ", \"--watchdog-ms\", \"4000\", \"--pid-dir\", " +
                                             quoted(other_pids) + ", \"--log-requests\", " + quoted(reads) + "]\n");
    anolis::runtime::Runtime runtime(load(dir, yaml));
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    ASSERT_EQ(launched(other_pids).size(), 1u);
    const pid_t other = launched(other_pids).front();
    const auto first = runtime.get_provider_registry().get_provider("bread0");

    std::optional<std::chrono::steady_clock::time_point> frozen_at;
    bool crashed_again = false;
    bool third = false;
    std::uintmax_t read_before = 0;
    std::string log;
    const bool reached = run_until(
        runtime, dir / "not-yet", std::chrono::seconds(20),
        [&] {
            if (!frozen_at) {
                if (!std::filesystem::exists(reads) || std::filesystem::file_size(reads) < 60) {
                    return false;  // some good polls first, for the gap to begin at
                }
                ::kill(other, SIGSTOP);
                frozen_at = std::chrono::steady_clock::now();
                std::ofstream(trigger) << "exit";
                return false;
            }
            if (!crashed_again) {
                const auto current = runtime.get_provider_registry().get_provider("bread0");
                if (current != first && current->is_available()) {
                    std::ofstream(trigger) << "exit";
                    crashed_again = true;
                }
                return false;
            }
            if (!third) {
                // The third launch: the first restart has ended, and the limits it set are in force.
                if (launched(pids).size() < 3 ||
                    std::chrono::steady_clock::now() - *frozen_at < std::chrono::seconds(4)) {
                    return false;
                }
                third = true;
                read_before = std::filesystem::file_size(reads);
                ::kill(other, SIGCONT);
            }
            return std::filesystem::file_size(reads) > read_before + 20;  // more than one read since
        },
        log);
    ::kill(other, SIGCONT);

    EXPECT_TRUE(third) << "the second restart did not begin within 20 s\n" << log;
    EXPECT_TRUE(reached) << log;
    EXPECT_NE(log.find("over 3000 ms, three quarters of the shortest command watchdog timeout other0's devices report"),
              std::string::npos)
        << log;
    std::filesystem::remove_all(dir);
}

// #1234: and a signal to stop, while a restart or the question it left behind
// waits for a provider that hangs, does not wait out its timeout_ms of 30 s.
TEST(RuntimeRestartBudgetTest, AStopDoesNotWaitForTheHealthOfAProviderThatHangs) {
    const auto dir = scratch_dir("anolis-1234-stop");
    const auto other_pids = dir / "other-pids";
    std::filesystem::create_directories(other_pids);
    const auto trigger = dir / "exit-now";
    std::string yaml = config_yaml("{shutdown_timeout_ms: 500}", "\"--exit-when\", " + quoted(trigger), 2000, 5000, "");
    yaml.replace(yaml.find("interval_ms: 200"), 16, "interval_ms: 60000");  // no poll of it while it is frozen
    yaml.insert(yaml.find("polling:\n"), "  - id: other0\n    command: \"" + std::string(kEmptyInventoryProviderPath) +
                                             "\"\n    timeout_ms: 30000\n    args: [\"--pid-dir\", " +
                                             quoted(other_pids) + "]\n");
    anolis::runtime::Runtime runtime(load(dir, yaml));
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    ASSERT_EQ(launched(other_pids).size(), 1u);
    const pid_t other = launched(other_pids).front();
    const auto first = runtime.get_provider_registry().get_provider("bread0");
    ::kill(other, SIGSTOP);

    std::chrono::steady_clock::time_point stopped;
    std::string log;
    const bool restarted = run_until(
        runtime, trigger, std::chrono::seconds(20),
        [&] {
            const auto current = runtime.get_provider_registry().get_provider("bread0");
            if (current == first || !current->is_available()) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));  // for other0 to be asked
            stopped = std::chrono::steady_clock::now();
            return true;
        },
        log);
    const auto took = std::chrono::steady_clock::now() - stopped;

    EXPECT_TRUE(restarted) << log;
    EXPECT_LT(took, std::chrono::seconds(15)) << log;
    EXPECT_TRUE(gone(other)) << log;
    std::filesystem::remove_all(dir);
}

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

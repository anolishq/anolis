// The runtime's check of the names its automation definition uses (#824),
// against a real provider process: at startup, and while and after that
// provider restarts. The provider is the empty-inventory helper, which always
// reports rlht0 unreachable and lists motor0 and, on request, sensor0.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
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

#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"

namespace {

namespace fs = std::filesystem;
using anolis::automation::DefinitionCheck;

bool wait_for(const std::function<bool()> &condition, std::chrono::seconds limit = std::chrono::seconds(20)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// The findings as {"device/function-or-signal": cause}.
std::map<std::string, std::string> causes(const DefinitionCheck &check) {
    std::map<std::string, std::string> out;
    for (const auto &finding : check.findings) {
        out[finding.device_handle + "/" + finding.function.value_or(finding.signal_id.value_or("-"))] =
            to_string(finding.cause);
    }
    return out;
}

using Causes = std::map<std::string, std::string>;

class RuntimeDefinitionCheckTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        dir_ = fs::path(::testing::TempDir()) / ("anolis-824-runtime-" + std::to_string(nonce));
        fs::create_directories(dir_);
    }
    void stop() {
        if (loop_.joinable()) {
            std::raise(SIGTERM);
            loop_.join();
        }
        if (runtime_) {
            runtime_->shutdown();
            runtime_.reset();
        }
        anolis::runtime::SignalHandler::install();
    }
    void TearDown() override {
        stop();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // `nodes` in one Sequence. The helper leaves out sensor0 once `no-sensor`
    // exists, and motor0's set_pwm once `no-set-pwm` does, as of its next start.
    void initialize(const std::string &nodes, const std::string &more_args = "",
                    const std::string &second_provider_args = "", const std::string &second_provider_keys = "") {
        std::ofstream(dir_ / "tree.xml") << R"(<root BTCPP_format="4"><BehaviorTree ID="Main"><Sequence>)" << nodes
                                         << "</Sequence></BehaviorTree></root>";
        const auto file = [&](const char *name) { return "\"" + (dir_ / name).generic_string() + "\""; };
        std::ofstream(dir_ / "config.yaml")
            << R"(
runtime: {}
http:
  enabled: false
providers:
  - id: bread0
    command: ")"
            << PROVIDER_EMPTY_INVENTORY_HELPER_PATH << R"("
    args: ["--exit-when", )"
            << file("exit") << R"(, "--stop-chain", )" << "\"" << dir_.generic_string() << "\""
            << R"(, "--sensor-unless", )" << file("no-sensor") << R"(, "--no-set-pwm-if", )" << file("no-set-pwm")
            << R"(, "--slow-health-when", )" << file("slow-health") << R"(, "--no-hint-if", )" << file("no-hint")
            << more_args << R"(]
    timeout_ms: 15000
    hello_timeout_ms: 5000
    ready_timeout_ms: 10000
    restart_policy:
      enabled: true
      max_attempts: 8
      backoff_ms: [50, 50, 50, 50, 50, 50, 50, 50]
      timeout_ms: 20000
      success_reset_ms: 100
)"
            << (second_provider_args.empty()
                    ? std::string()
                    : std::string("  - id: other0\n    command: \"") + PROVIDER_EMPTY_INVENTORY_HELPER_PATH +
                          "\"\n    args: [" + second_provider_args + "]\n" + second_provider_keys)
            << R"(polling:
  interval_ms: 100
telemetry:
  enabled: false
safety:
  on_startup: leave
automation:
  enabled: true
  behavior_tree: tree.xml
)";
        anolis::runtime::RuntimeConfig config;
        std::string error;
        ASSERT_TRUE(anolis::runtime::load_config((dir_ / "config.yaml").string(), config, error)) << error;
        runtime_ = std::make_unique<anolis::runtime::Runtime>(config);
        std::ostringstream captured;
        std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
        const bool ok = runtime_->initialize(error);
        std::cerr.rdbuf(old);
        log_ = captured.str();
        ASSERT_TRUE(ok) << error;
    }

    void run() {
        anolis::runtime::SignalHandler::install();
        loop_ = std::thread([this] { runtime_->run(); });
    }
    void touch(const char *name) { std::ofstream(dir_ / name).flush(); }

    // Ends the provider process; the supervisor starts another.
    void crash_provider() { touch("exit"); }
    std::uint64_t generation() const {
        return runtime_->get_registry().inventory()->find_provider("bread0")->generation;
    }

    // Restarts bread0 and waits until the restart has read every provider's health.
    void restart_and_read_health() {
        const auto before = generation();
        crash_provider();
        ASSERT_TRUE(wait_for([&] {
            return generation() >= before + 2 &&
                   causes(runtime_->check_automation_definition()).at("bread0/rlht0/go") == "device_absent";
        }));
    }
    std::string second_with_file(const std::string &flag, const char *name) const {
        return "\"" + flag + "\", \"" + (dir_ / name).generic_string() + "\"";
    }

    // Whether the line holding `text` is at `level`.
    bool logged(const std::string &level, const std::string &text) const {
        std::istringstream in(log_);
        for (std::string line; std::getline(in, line);) {
            if (line.find(text) != std::string::npos && line.find("[" + level + "]") != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    fs::path dir_;
    std::string log_;
    std::unique_ptr<anolis::runtime::Runtime> runtime_;
    std::thread loop_;
};

const char *kAbsentOnBoth = R"(<CallDevice device_handle="bread0/rlht0" function_name="go"/>
                                <CallDevice device_handle="other0/rlht0" function_name="go"/>)";

const char *kAllThree = R"(
    <CallDevice name="pump" device_handle="bread0/motor0" function_name="set_pwm" args='json:{"pwm":1}'/>
    <ReadSignal device_handle="bread0/sensor0" signal_id="ok" value="{v}"/>
    <CallDevice name="heat" device_handle="bread0/rlht0" function_name="set_power" args="{a}"/>)";

TEST_F(RuntimeDefinitionCheckTest, StartupLogsEachFindingAtItsLevelAndStarts) {
    ASSERT_NO_FATAL_FAILURE(initialize(std::string(kAllThree) + R"(
        <CallDevice name="typo" device_handle="bread0/motor0" function_name="set_pmw"/>
        <CallDevice name="ghost" device_handle="bread0/motr0" function_name="set_pwm"/>)"));
    EXPECT_EQ((Causes{{"bread0/rlht0/set_power", "device_absent"},
                      {"bread0/motor0/set_pmw", "unknown_function"},
                      {"bread0/motr0/set_pwm", "unknown_device"}}),
              causes(runtime_->check_automation_definition()));
    EXPECT_TRUE(logged("ERROR", "Function not found: set_pmw on device bread0/motor0")) << log_;
    EXPECT_TRUE(logged("ERROR", "typo")) << "the log says where: " << log_;
    EXPECT_TRUE(logged("ERROR", "bread0 lists no device 'motr0'")) << log_;
    EXPECT_TRUE(logged("WARN", "bread0 reports device 'rlht0' missing: probe failed")) << log_;
    EXPECT_TRUE(logged("INFO", "not checked: bread0/rlht0/set_power, the arguments of bread0/rlht0/set_power")) << log_;
}

TEST_F(RuntimeDefinitionCheckTest, ADeviceIsUnverifiedWhenTheHealthReadFails) {
    ASSERT_NO_FATAL_FAILURE(initialize(kAllThree, ", \"--fail-health\""));
    EXPECT_EQ((Causes{{"bread0/rlht0/set_power", "device_unverified"}}),
              causes(runtime_->check_automation_definition()));
    EXPECT_TRUE(logged("WARN", "its health could not be read (get_health failed)")) << log_;
}

TEST_F(RuntimeDefinitionCheckTest, AListedDeviceThatCannotBeDescribedIsAWarning) {
    ASSERT_NO_FATAL_FAILURE(
        initialize(R"(<CallDevice device_handle="bread0/broken0" function_name="go"/>)", ", \"--undescribed\""));
    EXPECT_EQ((Causes{{"bread0/broken0/go", "device_unverified"}}), causes(runtime_->check_automation_definition()));
    EXPECT_TRUE(logged("WARN", "bread0 lists device 'broken0', but it could not be registered: DescribeDevice failed"))
        << log_;
    run();
    const auto before = generation();
    crash_provider();
    ASSERT_TRUE(wait_for([&] { return generation() >= before + 2; }));
    const auto after = runtime_->check_automation_definition();
    ASSERT_EQ(1U, after.findings.size());
    EXPECT_NE(std::string::npos, after.findings[0].message.find("could not be registered")) << "after a restart too";
}

// The health read for the declared calls serves the check too. One more would
// spend up to a call's timeout of the startup budget, or of a restart.
TEST_F(RuntimeDefinitionCheckTest, AMissingDeviceCostsNoHealthRead) {
    const auto reads = [&] {
        std::ifstream in(dir_ / "reads");
        return std::count(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>(), '\n');
    };
    const auto reads_with = [&](const std::string &nodes) {
        std::vector<std::ptrdiff_t> seen;
        initialize(nodes, ", \"--count-health\", \"" + (dir_ / "reads").generic_string() + "\"");
        seen.push_back(reads());
        run();
        const auto before = generation();
        crash_provider();
        EXPECT_TRUE(wait_for([&] { return generation() >= before + 2; }));
        stop();  // waits for the restart to return
        seen.push_back(reads());
        fs::remove(dir_ / "reads");
        return seen;
    };
    const auto without =
        reads_with(R"(<CallDevice device_handle="bread0/motor0" function_name="set_pwm" args="{a}"/>)");
    const auto with = reads_with(kAllThree);
    EXPECT_GT(without[0], 0);
    EXPECT_EQ(without[1], without[0] + 1) << "a restart reads the health too, once (#1234)";
    EXPECT_EQ(without, with);
}

// A restart logs its own provider's findings again, and no other's.
TEST_F(RuntimeDefinitionCheckTest, ARestartLogsOnlyItsOwnProvider) {
    initialize(R"(<CallDevice device_handle="bread0/motor0" function_name="nope"/>
                  <CallDevice device_handle="other0/dcmt3" function_name="nope"/>)",
               "", "\"--allowed-values\"");
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    run();
    const auto before = generation();
    crash_provider();
    EXPECT_TRUE(wait_for([&] { return generation() >= before + 2; }));
    stop();  // waits for the restart to return
    std::cerr.rdbuf(old);
    const std::string log = log_ + captured.str();
    const auto count = [&log](const std::string &text) {
        int found = 0;
        for (auto at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) {
            ++found;
        }
        return found;
    };
    EXPECT_EQ(2, count("behavior_tree: bread0/motor0/nope: Function not found"));
    EXPECT_EQ(1, count("behavior_tree: other0/dcmt3/nope: Function not found"));
}

TEST_F(RuntimeDefinitionCheckTest, ARestartChangesTheFindings) {
    ASSERT_NO_FATAL_FAILURE(initialize(kAllThree));
    const Causes complete{{"bread0/rlht0/set_power", "device_absent"}};
    const Causes reduced{{"bread0/rlht0/set_power", "device_absent"},
                         {"bread0/motor0/set_pwm", "unknown_function"},
                         {"bread0/sensor0/ok", "unknown_device"}};
    ASSERT_EQ(complete, causes(runtime_->check_automation_definition()));
    run();
    const auto becomes = [&](const Causes &expected) {
        return wait_for([&] { return causes(runtime_->check_automation_definition()) == expected; });
    };

    touch("no-sensor");
    touch("no-set-pwm");
    crash_provider();
    EXPECT_TRUE(becomes(reduced));

    fs::remove(dir_ / "no-sensor");
    fs::remove(dir_ / "no-set-pwm");
    crash_provider();
    EXPECT_TRUE(becomes(complete));
}

// #1173: chain_open is there, but without a hint the runtime does not poll it.
// StateCache holds a reading of it exactly when the check finds nothing.
TEST_F(RuntimeDefinitionCheckTest, ASignalWithoutAPollHintIsAWarningUntilARestartGivesOne) {
    const std::string nodes = R"(<CheckQuality device_handle="bread0/gpio0" signal_id="chain_open"/>
                                 <ReadSignal device_handle="bread0/gpio0" signal_id="chain_open" value="{v}"/>)";
    const auto has_reading = [&] {
        return runtime_->get_state_cache().get_signal_value("bread0/gpio0", "chain_open") != nullptr;
    };
    std::ofstream(dir_ / "chain") << "1";
    touch("no-hint");
    ASSERT_NO_FATAL_FAILURE(initialize(nodes));
    EXPECT_EQ((Causes{{"bread0/gpio0/chain_open", "signal_not_polled"}}),
              causes(runtime_->check_automation_definition()));
    EXPECT_FALSE(has_reading()) << "initialize() has polled once";
    EXPECT_TRUE(logged("WARN", "bread0/gpio0/chain_open is not polled: its provider gives it no poll_hint_hz")) << log_;

    run();
    fs::remove(dir_ / "no-hint");
    crash_provider();
    EXPECT_TRUE(wait_for([&] { return runtime_->check_automation_definition().findings.empty(); }));
    EXPECT_TRUE(wait_for(has_reading));
}

TEST_F(RuntimeDefinitionCheckTest, ASignalWithAPollHintGivesNoFinding) {
    std::ofstream(dir_ / "chain") << "1";
    ASSERT_NO_FATAL_FAILURE(
        initialize(R"(<ReadSignal device_handle="bread0/gpio0" signal_id="chain_open" value="{v}"/>)"));
    EXPECT_TRUE(runtime_->check_automation_definition().findings.empty());
    EXPECT_NE(nullptr, runtime_->get_state_cache().get_signal_value("bread0/gpio0", "chain_open"));
}

// other0 dies and is not restarted. The restart of bread0 finds its health
// unreadable, which says nothing new of its missing device.
TEST_F(RuntimeDefinitionCheckTest, AnotherProvidersRestartKeepsWhatADeadOneSaid) {
    const Causes both{{"bread0/rlht0/go", "device_absent"}, {"other0/rlht0/go", "device_absent"}};
    ASSERT_NO_FATAL_FAILURE(initialize(kAbsentOnBoth, "", second_with_file("--exit-when", "other-exit")));
    ASSERT_EQ(both, causes(runtime_->check_automation_definition()));
    run();
    touch("other-exit");
    ASSERT_TRUE(wait_for([&] { return !runtime_->get_provider_registry().get_provider("other0")->is_available(); }));
    restart_and_read_health();
    EXPECT_EQ(both, causes(runtime_->check_automation_definition()));
}

// A read that failed at startup is no answer. A provider is asked again at its
// own restart, and not at another's (#1234).
TEST_F(RuntimeDefinitionCheckTest, AFailedHealthReadIsReplacedAtTheProvidersOwnRestart) {
    touch("fails");
    const std::string fails = second_with_file("--fail-health-when", "fails");
    ASSERT_NO_FATAL_FAILURE(initialize(kAbsentOnBoth, ", " + fails, fails));
    ASSERT_EQ((Causes{{"bread0/rlht0/go", "device_unverified"}, {"other0/rlht0/go", "device_unverified"}}),
              causes(runtime_->check_automation_definition()));
    fs::remove(dir_ / "fails");
    run();
    restart_and_read_health();
    EXPECT_EQ((Causes{{"bread0/rlht0/go", "device_absent"}, {"other0/rlht0/go", "device_unverified"}}),
              causes(runtime_->check_automation_definition()));
}

// other0 dies and its restart fails, so it is withdrawn. What its old process
// said of rlht0 is no answer then, whatever else restarts (#1234).
TEST_F(RuntimeDefinitionCheckTest, AnotherProvidersRestartDoesNotReviveWhatAWithdrawnOneSaid) {
    ASSERT_NO_FATAL_FAILURE(initialize(
        kAbsentOnBoth, "",
        second_with_file("--exit-when", "other-exit") + ", " + second_with_file("--slow-ready-when", "other-slow"),
        "    ready_timeout_ms: 1000\n"
        "    restart_policy: {enabled: true, max_attempts: 1, backoff_ms: [50]}\n"));
    const auto other = [&] { return runtime_->get_registry().inventory()->find_provider("other0")->withdrawn; };
    ASSERT_FALSE(other());
    run();
    touch("other-slow");  // ready too late
    touch("other-exit");
    ASSERT_TRUE(wait_for(other));
    restart_and_read_health();
    EXPECT_TRUE(other());
    EXPECT_EQ((Causes{{"bread0/rlht0/go", "device_absent"}, {"other0/rlht0/go", "device_unverified"}}),
              causes(runtime_->check_automation_definition()));
}

// The provider is published, and its health read takes as long as the test
// likes. The check answers meanwhile, and does not guess at a missing
// device.
TEST_F(RuntimeDefinitionCheckTest, TheCheckDoesNotWaitForAHealthRead) {
    ASSERT_NO_FATAL_FAILURE(initialize(kAllThree));
    run();
    const auto before = generation();
    touch("slow-health");
    touch("no-sensor");
    crash_provider();
    ASSERT_TRUE(wait_for([&] { return fs::exists(dir_ / "slow-health.waiting"); })) << "no health read was held";
    ASSERT_EQ(before + 2, generation()) << "withdrawn and published";

    const auto start = std::chrono::steady_clock::now();
    const auto during = causes(runtime_->check_automation_definition());
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ((Causes{{"bread0/rlht0/set_power", "device_unverified"}, {"bread0/sensor0/ok", "device_unverified"}}),
              during);
    EXPECT_LT(took, std::chrono::seconds(1));
    EXPECT_TRUE(fs::exists(dir_ / "slow-health.waiting")) << "the read ended before the check";

    fs::remove(dir_ / "slow-health");
    EXPECT_TRUE(wait_for([&] {
        return causes(runtime_->check_automation_definition()) ==
               Causes{{"bread0/rlht0/set_power", "device_absent"}, {"bread0/sensor0/ok", "unknown_device"}};
    }));
}

// #1234: a restarted provider has its whole timeout for its health report:
// nothing reads its missing devices again before its next restart.
TEST_F(RuntimeDefinitionCheckTest, ASlowFirstHealthReportOfARestartedProviderIsWaitedFor) {
    ASSERT_NO_FATAL_FAILURE(initialize(kAllThree));
    run();
    touch("slow-health");
    crash_provider();
    ASSERT_TRUE(wait_for([&] { return fs::exists(dir_ / "slow-health.waiting"); })) << "no health read was held";
    std::this_thread::sleep_for(std::chrono::seconds(2));
    fs::remove(dir_ / "slow-health");
    EXPECT_TRUE(wait_for(
        [&] { return causes(runtime_->check_automation_definition()).at("bread0/rlht0/set_power") == "device_absent"; },
        std::chrono::seconds(5)));
}

// Checks race with restarts that add and drop sensor0 and set_pwm together, so
// one without the other is a mix of two inventories; and a report read for
// another generation would judge rlht0 and sensor0 differently.
TEST_F(RuntimeDefinitionCheckTest, AReplyNeverMixesTwoInventories) {
    ASSERT_NO_FATAL_FAILURE(initialize(kAllThree));
    run();
    std::atomic<bool> done{false};
    std::atomic<int> complete{0};
    std::atomic<int> reduced{0};
    std::atomic<int> unverified{0};
    std::atomic<int> mixed{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i) {
        readers.emplace_back([&] {
            while (!done) {
                auto found = causes(runtime_->check_automation_definition());
                const std::string absent = found["bread0/rlht0/set_power"];
                const std::string sensor = found["bread0/sensor0/ok"];
                const std::string pwm = found["bread0/motor0/set_pwm"];
                unverified += absent == "device_unverified" ? 1 : 0;
                if ((absent == "device_absent" || absent == "device_unverified") && sensor.empty() && pwm.empty()) {
                    ++complete;
                } else if (pwm == "unknown_function" &&
                           ((absent == "device_absent" && sensor == "unknown_device") ||
                            (absent == "device_unverified" && sensor == "device_unverified"))) {
                    ++reduced;
                } else {
                    ++mixed;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });
    }
    bool restarted = true;
    for (int round = 0; round < 6 && restarted; ++round) {
        for (const char *name : {"no-sensor", "no-set-pwm"}) {
            if (round % 2 == 0) {
                touch(name);
            } else {
                fs::remove(dir_ / name);
            }
        }
        const auto before = generation();
        crash_provider();
        restarted = wait_for([&] {
            const auto found = causes(runtime_->check_automation_definition());
            return generation() >= before + 2 && found.at("bread0/rlht0/set_power") == "device_absent";
        });
    }
    done = true;
    for (auto &reader : readers) {
        reader.join();
    }
    EXPECT_TRUE(restarted);
    EXPECT_EQ(0, mixed);
    EXPECT_GT(complete, 0);
    EXPECT_GT(reduced, 0);
    EXPECT_GT(unverified, 0) << "no check fell inside a restart";
}

}  // namespace

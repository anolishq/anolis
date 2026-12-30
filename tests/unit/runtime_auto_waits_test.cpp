// D9 (kernel RFC, #1165): AUTO waits for a returning device. While a device
// that came back from a transport loss has its safe state re-asserted, an
// operator's MANUAL -> AUTO is refused, naming the device, whether it is asked
// for during the re-assert or asked for before it and committed during it.
//
// The rig is the stop-chain helper: bread0's motor0 reads fail at the transport
// while <dir>/motor0_off exists, and a call waits while <dir>/hold_call exists,
// so the test keeps the re-assert running. p2's gpio0 carries a hook on
// MANUAL -> AUTO, which waits the same way while <dir2>/hold_call exists.

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <string>
#include <system_error>
#include <thread>

#include "control/mode_manager.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"
#include "runtime/signal_handler.hpp"

namespace {

using anolis::automation::RuntimeMode;

const char *kHelperPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

struct Rig {
    std::filesystem::path root;
    std::filesystem::path bread0() const { return root / "bread0"; }
    std::filesystem::path p2() const { return root / "p2"; }
};

Rig fresh_rig(const std::string &name) {
    Rig rig{std::filesystem::path(::testing::TempDir()) / name};
    std::filesystem::remove_all(rig.root);
    std::filesystem::create_directories(rig.root / "config");
    std::filesystem::create_directories(rig.bread0());
    std::filesystem::create_directories(rig.p2());
    std::ofstream(rig.bread0() / "estop") << "0";
    std::ofstream(rig.root / "tree.xml") << "<root BTCPP_format=\"4\">\n  <BehaviorTree ID=\"MainTree\">\n"
                                            "    <AlwaysSuccess/>\n  </BehaviorTree>\n</root>\n";
    return rig;
}

void set_file(const std::filesystem::path &path, const std::string &value) { std::ofstream(path) << value; }

// Removes the file, or finds it gone. Windows refuses to delete a file the
// helper has open for a read, so this tries again for a few seconds where a
// plain remove() would throw and leave the other files set (#1141).
bool remove_file(const std::filesystem::path &path) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        if (!ec) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ADD_FAILURE() << "could not remove " << path << ": " << ec.message();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// `auto_hook` adds a hook on MANUAL -> AUTO that calls p2/gpio0.
anolis::runtime::RuntimeConfig config_for(const Rig &rig, bool auto_hook) {
    const auto path = rig.root / "config" / "runtime.yaml";
    const std::string helper = std::string("\"") + kHelperPath + "\"";
    std::ofstream out(path);
    out << "runtime:\n  data_dir: \"" << (rig.root / "data").generic_string()
        << "\"\nhttp:\n  enabled: false\nproviders:\n"
        << "  - id: bread0\n    command: " << helper << "\n    args: [\"--stop-chain\", \""
        << rig.bread0().generic_string() << "\", \"--stop-chain-estop\"]\n"
        << "    timeout_ms: 15000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
        << "  - id: p2\n    command: " << helper << "\n    args: [\"--stop-chain\", \"" << rig.p2().generic_string()
        << "\", \"--stop-chain-actuating\"]\n"
        << "    timeout_ms: 15000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
        << "polling:\n  interval_ms: 100\ntelemetry:\n  enabled: false\n"
        << "safety:\n  on_startup: leave\n  safe_state:\n    zero_is_safe: true\n"
        << "automation:\n  enabled: true\n  behavior_tree: \"" << (rig.root / "tree.xml").generic_string() << "\"\n"
        << "  mode_transition_hooks:\n    before_transition:\n"
        << "      - to: FAULT\n        calls:\n"
        << "          - { device_handle: bread0/motor0, function_name: set_pwm, args: { pwm: 0 } }\n"
        << "          - { device_handle: p2/gpio0, function_name: set_pwm, args: { pwm: 0 } }\n";
    if (auto_hook) {
        out << "      - from: MANUAL\n        to: AUTO\n        calls:\n"
            << "          - { device_handle: p2/gpio0, function_name: set_pwm, args: { pwm: 0 } }\n";
    }
    out.close();
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

bool eventually(const std::function<bool()> &condition, std::chrono::milliseconds within = std::chrono::seconds(8)) {
    const auto deadline = std::chrono::steady_clock::now() + within;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return condition();
}

// Runs the runtime's main loop, and so polling, for its lifetime.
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

constexpr const char *kMotor = "bread0/motor0";

// Brings motor0 up, latches it with a transport loss, and leaves the runtime
// in MANUAL with bread0's calls held.
void lose_motor0(anolis::runtime::Runtime &runtime, const Rig &rig) {
    ASSERT_TRUE(eventually([&] {
        const auto s = runtime.get_state_cache().get_device_state(kMotor);
        return s != nullptr && s->signals.count("estop") == 1;
    })) << "motor0 never answered a poll";
    std::string error;
    ASSERT_TRUE(runtime.get_mode_manager()->set_mode(RuntimeMode::MANUAL, error)) << error;
    set_file(rig.bread0() / "hold_call", "1");
    set_file(rig.bread0() / "motor0_off", "1");
    ASSERT_TRUE(eventually([&] { return runtime.get_device_loss_book().is_transport_lost(kMotor); }));
}

// motor0 comes back; its re-assert starts and waits on bread0's held call.
void return_motor0(anolis::runtime::Runtime &runtime, const Rig &rig) {
    ASSERT_TRUE(remove_file(rig.bread0() / "motor0_off"));
    ASSERT_TRUE(eventually([&] { return std::filesystem::exists(rig.bread0() / "calling"); }))
        << "motor0's return did not start its re-assert";
    ASSERT_TRUE(runtime.get_device_loss_book().is_running(kMotor));
}

}  // namespace

std::string read_file(const std::filesystem::path &path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// AUTO asked for while a returning device's re-assert runs is refused before
// the transition's hooks run, and the refusal names the device. Once the
// re-assert has finished, AUTO is entered and the re-arm releases the device.
TEST(RuntimeAutoWaitsTest, AutoAskedForDuringAReassertIsRefused) {
    const auto rig = fresh_rig("anolis-d9-during");
    anolis::runtime::Runtime runtime(config_for(rig, true));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    MainLoop loop(runtime);
    lose_motor0(runtime, rig);
    return_motor0(runtime, rig);
    auto *mode = runtime.get_mode_manager();

    EXPECT_FALSE(mode->set_mode(RuntimeMode::AUTO, error)) << "AUTO was entered while motor0's re-assert ran";
    EXPECT_NE(error.find(kMotor), std::string::npos) << error;
    EXPECT_EQ(mode->current_mode(), RuntimeMode::MANUAL);
    EXPECT_EQ(read_file(rig.p2() / "calls").find("gpio0/"), std::string::npos)
        << "the MANUAL -> AUTO hook ran for a refused request";

    ASSERT_TRUE(remove_file(rig.bread0() / "hold_call"));
    ASSERT_TRUE(eventually([&] { return !runtime.get_device_loss_book().is_running(kMotor); }));
    EXPECT_TRUE(mode->set_mode(RuntimeMode::AUTO, error)) << error;
    EXPECT_FALSE(runtime.get_device_loss_book().is_latched(kMotor)) << "the re-arm did not release motor0";

    // In AUTO, a device that comes back does not end AUTO, and the operator
    // may leave AUTO while its re-assert runs: only entering AUTO waits.
    ASSERT_TRUE(remove_file(rig.bread0() / "calling"));
    set_file(rig.bread0() / "hold_call", "1");
    set_file(rig.bread0() / "motor0_off", "1");
    ASSERT_TRUE(eventually([&] { return runtime.get_device_loss_book().is_transport_lost(kMotor); }));
    return_motor0(runtime, rig);
    EXPECT_EQ(mode->current_mode(), RuntimeMode::AUTO) << "a device that came back ended AUTO";
    EXPECT_TRUE(mode->set_mode(RuntimeMode::MANUAL, error)) << error;
    ASSERT_TRUE(remove_file(rig.bread0() / "hold_call"));
}

// AUTO asked for before the device came back, and committed while its
// re-assert runs, is refused at the commit. The MANUAL -> AUTO hook on p2
// holds the transition between its request and its commit.
TEST(RuntimeAutoWaitsTest, AutoCommittedDuringAReassertIsRefused) {
    const auto rig = fresh_rig("anolis-d9-commit");
    anolis::runtime::Runtime runtime(config_for(rig, true));
    ASSERT_FALSE(::testing::Test::HasFailure()) << "the config did not load";
    std::string error;
    ASSERT_TRUE(runtime.initialize(error)) << error;
    MainLoop loop(runtime);
    lose_motor0(runtime, rig);
    auto *mode = runtime.get_mode_manager();

    set_file(rig.p2() / "hold_call", "1");
    std::string auto_error;
    auto entered = std::async(std::launch::async, [&] { return mode->set_mode(RuntimeMode::AUTO, auto_error); });
    ASSERT_TRUE(eventually([&] { return std::filesystem::exists(rig.p2() / "calling"); }))
        << "the MANUAL -> AUTO hook did not start";
    return_motor0(runtime, rig);
    ASSERT_TRUE(remove_file(rig.p2() / "hold_call"));

    EXPECT_FALSE(entered.get()) << "AUTO was committed while motor0's re-assert ran";
    EXPECT_NE(auto_error.find(kMotor), std::string::npos) << auto_error;
    EXPECT_EQ(mode->current_mode(), RuntimeMode::MANUAL);

    ASSERT_TRUE(remove_file(rig.bread0() / "hold_call"));
    ASSERT_TRUE(eventually([&] { return !runtime.get_device_loss_book().is_running(kMotor); }));
    error.clear();
    EXPECT_TRUE(mode->set_mode(RuntimeMode::AUTO, error)) << error;
}

#include "provider/provider_handle.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <pthread.h>

#include <csignal>
#endif

#include "anolis_build_config.hpp"

namespace {

const char *kHelloMismatchProviderPath = PROVIDER_HELLO_MISMATCH_HELPER_PATH;
const char *kStalledReadProviderPath = PROVIDER_STALLED_READ_HELPER_PATH;
const char *kEmptyInventoryProviderPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

using namespace std::chrono_literals;
namespace adpp = anolis::deviceprovider::v1;

// Normal operation timeout for the stalled-read provider: the read that never
// answers holds the session this long.
constexpr int kStalledTimeoutMs = 1500;

std::chrono::milliseconds elapsed_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
}

// A start, with its own error as the failure message.
::testing::AssertionResult started(anolis::provider::ProviderHandle &handle,
                                   std::optional<std::chrono::milliseconds> budget = std::nullopt) {
    const auto result = handle.start(budget);
    if (result.ok()) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << result.error().message;
}

// A function to call, by the id and name a provider knows it by.
anolis::values::FunctionSpec function(uint32_t id, const std::string &name) {
    anolis::values::FunctionSpec spec;
    spec.function_id = id;
    spec.function_name = name;
    return spec;
}

// Starts a ReadSignals that the provider never answers, and returns once it
// has had time to take the session.
std::future<bool> start_stuck_read(anolis::provider::ProviderHandle &handle) {
    auto stuck = std::async(std::launch::async, [&handle] { return handle.read("dev0", {}).ok(); });
    std::this_thread::sleep_for(200ms);
    return stuck;
}

}  // namespace

TEST(ProviderHandleTest, StartFailsOnHelloProtocolVersionMismatch) {
    const std::filesystem::path helper_path(kHelloMismatchProviderPath);
    ASSERT_TRUE(std::filesystem::exists(helper_path)) << "Missing helper executable: " << helper_path.string();

    anolis::provider::ProviderHandle handle("proto-mismatch", helper_path.string(), {}, 1000, 1000, 1000, 1000);

    const auto result = handle.start(std::nullopt);
    ASSERT_FALSE(result.ok());
    EXPECT_NE(result.error().message.find("Protocol version mismatch"), std::string::npos)
        << "Unexpected error: " << result.error().message;
    EXPECT_FALSE(handle.is_available());
}

// A start returns what the provider said in Hello, its metadata included,
// which controller-loss stage 2 reads (#1101).
TEST(ProviderHandleTest, StartReturnsTheHandshake) {
    anolis::provider::ProviderHandle handle("empty", kEmptyInventoryProviderPath, {}, 5000, 1000, 1000, 1000);
    const auto started = handle.start(std::nullopt);
    ASSERT_TRUE(started.ok()) << started.error().message;
    EXPECT_EQ(started.value().provider_name, "empty-inventory-helper");
    EXPECT_EQ(started.value().provider_version, "0.0.1");
    EXPECT_EQ(started.value().metadata, (std::map<std::string, std::string>{{"supports_wait_ready", "true"}}));
    handle.stop();
}

// A start that fails before any exchange reports Unavailable, with why (#1101).
TEST(ProviderHandleTest, AFailedStartIsUnavailableAndSaysWhy) {
    anolis::provider::ProviderHandle handle("missing", "/nonexistent/anolis-provider", {}, 1000, 1000, 1000, 1000);
    const auto started = handle.start(std::nullopt);
    ASSERT_FALSE(started.ok());
    EXPECT_EQ(started.error().code, anolis::values::Status::Unavailable);
    EXPECT_FALSE(started.error().message.empty());
}

// The device ids come back in the order the provider lists them, which is not
// sorted: rlht1, dcmt3, gpio0, motor0 (#1101).
TEST(ProviderHandleTest, ListDevicesKeepsTheProvidersOrder) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_list_order_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    anolis::provider::ProviderHandle handle("p0", kEmptyInventoryProviderPath,
                                            {"--mixed", "--allowed-values", "--stop-chain", dir.string()}, 5000, 1000,
                                            1000, 1000);
    ASSERT_TRUE(started(handle));
    const auto listed = handle.list_devices();
    ASSERT_TRUE(listed.ok()) << listed.error().message;
    EXPECT_EQ(listed.value(), (std::vector<std::string>{"rlht1", "dcmt3", "gpio0", "motor0"}));
    handle.stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(ProviderHandleTest, TryGetHealthAnswersOnAnIdleSession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    const auto read = handle.health(250ms);
    EXPECT_TRUE(read.ok()) << read.error().message;
    handle.stop();
}

// #411: behind a call that holds the session, a health read with a wait gives
// up after it instead of the call's timeout.
TEST(ProviderHandleTest, TryGetHealthGivesUpOnABusySession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    auto stuck = start_stuck_read(handle);

    const auto start = std::chrono::steady_clock::now();
    const auto read = handle.health(250ms);
    ASSERT_FALSE(read.ok());
    EXPECT_EQ(read.error().code, anolis::values::Status::DeadlineExceeded);
    const auto waited = elapsed_since(start);
    EXPECT_GE(waited, 250ms);
    EXPECT_LT(waited, 1000ms) << "waited out the stuck read";

    EXPECT_FALSE(stuck.get());
    handle.stop();
}

// A health read without a wait still queues behind the stuck read, which is
// what the startup watchdog preflight relies on.
TEST(ProviderHandleTest, GetHealthWaitsForABusySession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    auto stuck = start_stuck_read(handle);

    const auto start = std::chrono::steady_clock::now();
    (void)handle.health(std::nullopt);
    EXPECT_GE(elapsed_since(start), 1000ms) << "did not wait for the stuck read";

    EXPECT_FALSE(stuck.get());
    handle.stop();
}

// #556: a startup budget is shared by Hello and WaitReady. Each answers in
// 700 ms, well inside its own 2000 ms timeout even on a slow process start, so
// start() accepts the provider; but together they take 1400 ms, so a 1000 ms
// budget refuses it at the budget.
namespace {

anolis::provider::ProviderHandle slow_startup_handle() {
    return anolis::provider::ProviderHandle("slow-startup", kEmptyInventoryProviderPath,
                                            {"--hello-delay-ms", "700", "--ready-delay-ms", "700"}, 1000, 2000, 2000,
                                            500);
}

}  // namespace

TEST(ProviderHandleTest, StartGivesHelloAndWaitReadyEachTheirOwnTimeout) {
    auto handle = slow_startup_handle();
    EXPECT_TRUE(started(handle));
    EXPECT_TRUE(handle.is_available());
    EXPECT_TRUE(handle.stop());
}

TEST(ProviderHandleTest, StartWithinRefusesWhenHelloAndWaitReadyTogetherOutlastTheBudget) {
    auto handle = slow_startup_handle();
    const auto start = std::chrono::steady_clock::now();
    const auto result = handle.start(1000ms);
    EXPECT_FALSE(result.ok());
    const auto waited = elapsed_since(start);
    EXPECT_GE(waited, 1000ms);
    EXPECT_LT(waited, 2000ms) << "WaitReady waited its own timeout, not what Hello left of the budget";
    ASSERT_FALSE(result.ok());
    EXPECT_FALSE(result.error().message.empty());
    EXPECT_FALSE(handle.is_available());
    EXPECT_TRUE(handle.stop()) << "the refused provider was not reaped";
}

TEST(ProviderHandleTest, StartWithinAcceptsWhenHelloAndWaitReadyFitTheBudget) {
    auto handle = slow_startup_handle();
    EXPECT_TRUE(started(handle, 5000ms));
    EXPECT_TRUE(handle.is_available());
    EXPECT_TRUE(handle.stop());
}

TEST(ProviderHandleTest, StartWithinCutsHelloToTheBudget) {
    anolis::provider::ProviderHandle handle("slow-hello", kEmptyInventoryProviderPath, {"--hello-delay-ms", "2500"},
                                            1000, 4000, 1000, 500);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(handle.start(1000ms).ok());
    const auto waited = elapsed_since(start);
    EXPECT_GE(waited, 1000ms);
    EXPECT_LT(waited, 2500ms) << "Hello waited its own timeout, not the budget";
    EXPECT_FALSE(handle.is_available());
    EXPECT_TRUE(handle.stop()) << "the refused provider was not reaped";
}

// #559: a stop during startup does not wait out Hello or WaitReady, which can
// be minutes, and the provider is reaped as on any failed start.
TEST(ProviderHandleTest, AStopEndsTheWaitForHelloAndForWaitReady) {
    for (const std::string delayed : {"--hello-delay-ms", "--ready-delay-ms"}) {
        SCOPED_TRACE(delayed);
        anolis::provider::ProviderHandle handle("slow", kEmptyInventoryProviderPath, {delayed, "20000"}, 1000, 30000,
                                                30000, 500);
        const auto start = std::chrono::steady_clock::now();
        handle.abandon_start_when([start] { return elapsed_since(start) >= 1000ms; });
        const auto result = handle.start(std::nullopt);
        EXPECT_LT(elapsed_since(start), 5000ms);
        ASSERT_FALSE(result.ok());
        EXPECT_EQ(result.error().message, "The runtime is stopping");
        EXPECT_FALSE(handle.is_available());
        EXPECT_TRUE(handle.stop()) << "the provider was not reaped";
    }
}

// #1234: a health read that waits only so long for the session also gives up its
// reply once the runtime is stopping. The session stays usable for the calls a
// shutdown makes, and the reply that comes late is not taken for another's.
TEST(ProviderHandleTest, AStopEndsTheWaitForAHealthReport) {
    const auto hold = std::filesystem::path(::testing::TempDir()) / "anolis-1234-hold-health";
    std::filesystem::remove(hold);
    anolis::provider::ProviderHandle handle("held", kEmptyInventoryProviderPath,
                                            {"--slow-health-when", hold.generic_string()}, 9000, 5000, 5000, 500);
    std::atomic<bool> stopping{false};
    handle.abandon_health_reports_when([&stopping] { return stopping.load(); });
    ASSERT_TRUE(started(handle));
    EXPECT_TRUE(handle.health(250ms).ok()) << "nothing is stopping";

    std::ofstream(hold) << "hold";
    std::thread stop([&stopping] {
        std::this_thread::sleep_for(300ms);
        stopping = true;
    });
    const auto start = std::chrono::steady_clock::now();
    const auto given_up = handle.health(250ms);
    EXPECT_LT(elapsed_since(start), 5000ms);
    stop.join();
    ASSERT_FALSE(given_up.ok());
    EXPECT_EQ(given_up.error().message, "The runtime is stopping");
    EXPECT_TRUE(handle.is_available());

    std::filesystem::remove(hold);  // both replies come now, the late one first
    EXPECT_TRUE(handle.health(std::nullopt).ok()) << "one without a limit is waited for";
    EXPECT_TRUE(handle.stop());
}

#ifndef _WIN32
// #559: SIGTERM and SIGINT now arrive while providers start, and a signal
// always interrupts poll(). That is not a failure of the provider's pipe.
TEST(ProviderHandleTest, ASignalDuringAWaitForTheProviderDoesNotFailIt) {
    struct sigaction caught = {};
    struct sigaction previous = {};
    caught.sa_handler = [](int) {};
    ASSERT_EQ(sigaction(SIGUSR1, &caught, &previous), 0);
    {
        auto handle = slow_startup_handle();
        const pthread_t waiting = pthread_self();
        std::thread signaller([waiting] {
            for (int i = 0; i < 20; ++i) {
                std::this_thread::sleep_for(20ms);
                pthread_kill(waiting, SIGUSR1);
            }
        });
        EXPECT_TRUE(started(handle));
        signaller.join();
        EXPECT_TRUE(handle.stop());
    }
    sigaction(SIGUSR1, &previous, nullptr);
}
#endif

// The provider is told how long it has: WaitReady's max_wait_ms_hint is the
// wait the runtime will give it, its own ready timeout at boot and what is left
// of the budget on a restart.
namespace {

int wait_ready_hint(bool budgeted) {
    const auto hint_file = std::filesystem::path(::testing::TempDir()) /
                           (std::string("anolis-556-hint-") + (budgeted ? "budgeted" : "boot"));
    std::filesystem::remove(hint_file);
    anolis::provider::ProviderHandle handle("hint", kEmptyInventoryProviderPath,
                                            {"--hello-delay-ms", "300", "--hint-to", hint_file.string()}, 1000, 3000,
                                            5000, 500);
    EXPECT_TRUE(budgeted ? started(handle, 4000ms) : started(handle));
    handle.stop();
    int hint = -1;
    std::ifstream(hint_file) >> hint;
    std::filesystem::remove(hint_file);
    return hint;
}

}  // namespace

// #545: the Hello names the runtime's own version, not a literal.
TEST(ProviderHandleTest, HelloSendsTheRuntimeVersionAsClientVersion) {
    const auto hello_file = std::filesystem::path(::testing::TempDir()) / "anolis-545-hello";
    std::filesystem::remove(hello_file);
    anolis::provider::ProviderHandle handle("hello", kEmptyInventoryProviderPath, {"--hello-to", hello_file.string()},
                                            1000, 3000, 5000, 500);
    ASSERT_TRUE(started(handle));
    handle.stop();
    std::string client_version;
    std::ifstream(hello_file) >> client_version;
    std::filesystem::remove(hello_file);
    EXPECT_EQ(client_version, ANOLIS_VERSION);
}

TEST(ProviderHandleTest, WaitReadyHintIsTheReadyTimeoutWithoutABudget) { EXPECT_EQ(wait_ready_hint(false), 5000); }

TEST(ProviderHandleTest, WaitReadyHintIsWhatHelloLeftOfTheBudget) {
    const int hint = wait_ready_hint(true);
    EXPECT_GT(hint, 0);
    EXPECT_LE(hint, 3700) << "Hello took 300 ms of the 4000 ms budget";
}

// #950: a failed exchange reports its own code and message, whatever exchange
// came after it.
TEST(ProviderHandleTest, AFailedExchangeKeepsItsOwnErrorAfterAnotherExchange) {
    anolis::provider::ProviderHandle handle("fails", kEmptyInventoryProviderPath, {"--fail-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));

    const auto called = handle.call("rlht0", function(2, "set_mode"), {}, [] { return true; });
    const auto read = handle.read("dcmt1", {"pwm"});

    ASSERT_FALSE(called.ok());
    ASSERT_FALSE(read.ok());
    EXPECT_EQ(anolis::values::Status::FailedPrecondition, called.error().code);
    EXPECT_NE(called.error().message.find("rlht0/set_mode refused"), std::string::npos) << called.error().message;
    EXPECT_EQ(anolis::values::Status::Unavailable, read.error().code);
    EXPECT_NE(read.error().message.find("dcmt1 did not answer"), std::string::npos) << read.error().message;
    handle.stop();
}

// #950 as it happened: a call and a poll's read share one session on two
// threads. Each failure carries its own code and names its own request;
// read from the shared fields after the exchange, most runs report the
// other's.
TEST(ProviderHandleTest, ConcurrentFailuresEachReportTheirOwnError) {
    anolis::provider::ProviderHandle handle("fails", kEmptyInventoryProviderPath, {"--fail-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    // The race shows in 6 of 10 runs at 5000 rounds and 9 of 10 at 20000 (#951).
    // A round trip to the helper costs about 10 ms on Windows against well under
    // one on Linux, so there 20000 took 8 minutes: the code is the same, and the
    // Linux lanes and ThreadSanitizer keep the full count.
#ifdef _WIN32
    constexpr int kRounds = 1000;
#else
    constexpr int kRounds = 20000;
#endif
    std::atomic<int> call_wrong{0};
    std::atomic<int> read_wrong{0};

    std::thread caller([&] {
        for (int i = 0; i < kRounds; ++i) {
            const auto called = handle.call("rlht0", function(2, "set_mode"), {}, [] { return true; });
            if (called.ok() || called.error().code != anolis::values::Status::FailedPrecondition ||
                called.error().message.find("rlht0/set_mode refused") == std::string::npos) {
                ++call_wrong;
            }
        }
    });
    std::thread reader([&] {
        for (int i = 0; i < kRounds; ++i) {
            const auto read = handle.read("dcmt1", {"pwm"});
            if (read.ok() || read.error().code != anolis::values::Status::Unavailable ||
                read.error().message.find("dcmt1 did not answer") == std::string::npos) {
                ++read_wrong;
            }
        }
    });
    caller.join();
    reader.join();

    EXPECT_EQ(0, call_wrong.load()) << "calls reporting another exchange's error, of " << kRounds;
    EXPECT_EQ(0, read_wrong.load()) << "reads reporting another exchange's error, of " << kRounds;
    handle.stop();
}

// #1004: a call that waits behind a read is asked about only once the read is
// over, and a refusal sends nothing and leaves the session healthy.
TEST(ProviderHandleTest, ACallIsAskedAboutOnceItHasTheSession) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_dispatch_check_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    std::ofstream(dir / "hold_read") << "1";
    anolis::provider::ProviderHandle handle("held", kEmptyInventoryProviderPath, {"--stop-chain", dir.string()}, 15000,
                                            1000, 1000, 1000);
    ASSERT_TRUE(started(handle));

    std::atomic<bool> read_over{false};
    auto read = std::async(std::launch::async, [&] { return handle.read("gpio0", {"chain_open"}).ok(); });
    for (int i = 0; i < 500 && !fs::exists(dir / "reading"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(fs::exists(dir / "reading")) << "control: the read must hold the session";

    std::atomic<int> asked{0};
    bool asked_after_read = false;
    auto call = std::async(std::launch::async, [&] {
        return handle
            .call("motor0", function(1, "set_pwm"), {},
                  [&] {
                      ++asked;
                      asked_after_read = read_over.load();
                      return false;
                  })
            .ok();
    });
    // Long enough for the call to reach the session. If it has not, the check
    // below still holds, so a slow host cannot fail this.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(0, asked.load()) << "asked while another exchange held the session";
    read_over.store(true);
    fs::remove(dir / "hold_read");

    EXPECT_TRUE(read.get());
    EXPECT_FALSE(call.get());
    EXPECT_EQ(1, asked.load());
    EXPECT_TRUE(asked_after_read);
    EXPECT_FALSE(fs::exists(dir / "calls")) << "a refused call was sent";
    EXPECT_TRUE(handle.is_available());
    handle.stop();
    fs::remove_all(dir);
}

// #1059: a reply that accepts a call and is still running it is a failure that
// names the provider and the operation, and says the call was sent; the session
// stays healthy, since the provider answered.
TEST(ProviderHandleTest, AnAsynchronousReplyIsAFailureThatSaysTheCallWasSent) {
    anolis::provider::ProviderHandle handle("async0", kEmptyInventoryProviderPath, {"--async-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    const auto called = handle.call("dev0", function(1, "calibrate"), {}, [] { return true; });
    ASSERT_FALSE(called.ok());
    EXPECT_EQ(anolis::values::Status::Unimplemented, called.error().code);
    EXPECT_NE(called.error().message.find("async0"), std::string::npos) << called.error().message;
    EXPECT_NE(called.error().message.find("op-7"), std::string::npos) << called.error().message;
    EXPECT_NE(called.error().message.find("was sent"), std::string::npos) << called.error().message;
    EXPECT_TRUE(handle.is_available());
    handle.stop();
}

// A call goes to the provider with the spec's function id (#1101).
TEST(ProviderHandleTest, ACallSendsTheSpecsFunctionId) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_call_id_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    anolis::provider::ProviderHandle handle("p0", kEmptyInventoryProviderPath, {"--stop-chain", dir.string()}, 5000,
                                            1000, 1000, 1000);
    ASSERT_TRUE(started(handle));
    const auto called = handle.call("motor0", function(7, "set_pwm"), {}, [] { return true; });
    EXPECT_TRUE(called.ok()) << called.error().message;
    handle.stop();
    std::string recorded;
    std::getline(std::ifstream(dir / "calls"), recorded);
    EXPECT_EQ(recorded, "motor0/7");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// #1117: a call on a stopped session fails at once, without asking the
// dispatch check and without waiting for the turn.
TEST(ProviderHandleTest, ACallOnAStoppedSessionFailsWithoutAskingTheDispatchCheck) {
    // The turn is held elsewhere, as a replacement starting under it holds it:
    // a call that waited for it would not come back until it is given back.
    auto turn = std::make_shared<anolis::provider::ProviderTurn>();
    anolis::provider::ProviderHandle handle("stopped", kEmptyInventoryProviderPath, {}, 1000, 1000, 1000, 1000, turn);
    ASSERT_TRUE(started(handle));
    ASSERT_TRUE(handle.stop());
    auto replacement_starting = turn->take();

    std::atomic<int> asked{0};
    auto call = std::async(std::launch::async, [&] {
        return handle.call("dev0", function(1, "f"), {}, [&] {
            ++asked;
            return true;
        });
    });
    const bool came_back = call.wait_for(5s) == std::future_status::ready;
    replacement_starting = anolis::provider::ProviderTurn::Held();  // let a waiting call through
    EXPECT_TRUE(came_back) << "the call on the stopped handle waited for the turn";
    const auto called = call.get();
    ASSERT_FALSE(called.ok());
    EXPECT_EQ(0, asked.load());
    EXPECT_EQ(anolis::values::Status::Unavailable, called.error().code);
    EXPECT_EQ("Provider session not healthy", called.error().message);
}

// #1117: a call that waited behind a read that ended the session (the read
// timed out) fails once served, still without asking the dispatch check.
TEST(ProviderHandleTest, ACallBehindAnExchangeThatEndedTheSessionFailsWithoutAskingTheDispatchCheck) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000, nullptr, 1);  // one missed reply ends it
    ASSERT_TRUE(started(handle));
    auto stuck = start_stuck_read(handle);
    std::atomic<int> asked{0};
    const auto called = handle.call("dev0", function(1, "f"), {}, [&] {
        ++asked;
        return true;
    });
    EXPECT_FALSE(stuck.get()) << "control: the read must time out";
    ASSERT_FALSE(called.ok());
    EXPECT_EQ(0, asked.load());
    EXPECT_EQ(anolis::values::Status::Unavailable, called.error().code);
    EXPECT_EQ("Provider session not healthy", called.error().message);
    handle.stop();
}

// #1117: two handles given one turn, as a provider's old and new handles are,
// make one exchange at a time between them.
TEST(ProviderHandleTest, HandlesGivenOneTurnWaitForEachOther) {
    auto turn = std::make_shared<anolis::provider::ProviderTurn>();
    anolis::provider::ProviderHandle old_handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                                1000, turn);
    anolis::provider::ProviderHandle new_handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                                1000, turn);
    ASSERT_TRUE(started(old_handle));
    ASSERT_TRUE(started(new_handle));
    auto stuck = start_stuck_read(old_handle);
    const auto read = new_handle.health(250ms);
    EXPECT_FALSE(read.ok()) << "the new handle was served while the old one held the turn";
    if (!read.ok()) {
        EXPECT_EQ(anolis::values::Status::DeadlineExceeded, read.error().code);
    }
    EXPECT_FALSE(stuck.get());
    old_handle.stop();
    new_handle.stop();
}

// #1117: a reader in a loop, as the poller is, and callers on the same session
// are served in turn. Turns are first come, first served, and each caller has
// at most one call waiting, so between two of the reader's reads the provider
// answers about one call per caller, and nearly every gap holds a call. The
// handle's old mutex let either side starve the other. Counted from the
// provider's own log of what it answered, not from the turn. The widest gap
// between reads is printed, as a figure.
TEST(ProviderHandleTest, AReaderAndItsCallersAreServedInTurn) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_starvation_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    const fs::path log = dir / "requests";
    // The chain file is there, so each read answers at once: the helper
    // retries a missing one for 50 ms, which would swamp the turn's share.
    std::ofstream(dir / "chain") << "0";
    anolis::provider::ProviderHandle handle("p0", kEmptyInventoryProviderPath,
                                            {"--stop-chain", dir.string(), "--log-requests", log.string()}, 5000, 1000,
                                            1000, 1000);
    ASSERT_TRUE(started(handle));

    constexpr int kCallers = 3;
    constexpr int kReads = 60;
    std::atomic<bool> reading{true};
    std::atomic<int> callers_going{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < kCallers; ++i) {
        callers.emplace_back([&] {
            bool first = true;
            while (reading.load()) {
                (void)handle.call("motor0", function(1, "set_pwm"), {{"pwm", anolis::values::Value{int64_t{1}}}},
                                  [] { return true; });
                if (first) {
                    first = false;
                    ++callers_going;
                }
            }
        });
    }
    // The reads start once every caller is in its loop; otherwise the reader
    // can finish before the threads have started.
    while (callers_going.load() < kCallers) {
        std::this_thread::yield();
    }
    std::chrono::steady_clock::duration widest{};
    auto last = std::chrono::steady_clock::now();
    for (int i = 0; i < kReads; ++i) {
        (void)handle.read("gpio0", {"chain_open"});
        const auto now = std::chrono::steady_clock::now();
        if (i > 0) {
            widest = std::max(widest, now - last);
        }
        last = now;
    }
    reading = false;
    for (auto &caller : callers) {
        caller.join();
    }
    handle.stop();

    std::ifstream in(log);
    int reads = 0;
    int calls_since_read = 0;
    int most_calls_between_reads = 0;
    int calls = 0;
    int gaps_with_a_call = 0;
    int gaps_over_twice_the_callers = 0;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("read gpio0", 0) == 0) {
            if (reads > 0) {
                most_calls_between_reads = std::max(most_calls_between_reads, calls_since_read);
                gaps_with_a_call += calls_since_read > 0 ? 1 : 0;
                gaps_over_twice_the_callers += calls_since_read > 2 * kCallers ? 1 : 0;
            }
            ++reads;
            calls_since_read = 0;
        } else if (line.rfind("call ", 0) == 0) {
            ++calls_since_read;
            ++calls;
        }
    }
    std::cout << "[ figure   ] " << kReads << " reads against " << kCallers << " callers (" << calls
              << " calls): widest gap between reads "
              << std::chrono::duration_cast<std::chrono::microseconds>(widest).count()
              << " us, most calls between two reads " << most_calls_between_reads << ", gaps with a call "
              << gaps_with_a_call << " of " << (reads - 1) << ", gaps over " << 2 * kCallers << " calls "
              << gaps_over_twice_the_callers << std::endl;
    EXPECT_EQ(reads, kReads);
    EXPECT_GT(calls, 0) << "control: the callers must have run";
    // A reader descheduled for one time slice on a busy runner can see dozens
    // of calls in that gap, so the bound is on how many gaps run long, not on
    // the longest.
    EXPECT_LE(gaps_over_twice_the_callers, (kReads - 1) / 10) << "the callers starved the reader";
    // Each caller is queued again as soon as its call ends, so with turns
    // served in order nearly every gap holds a call; half leaves room for a
    // slow runner.
    EXPECT_GE(gaps_with_a_call, (kReads - 1) / 2) << "the reader shut the callers out";
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// A reply with no call in it fails the call as INTERNAL, not as the envelope's OK.
TEST(ProviderHandleTest, AReplyWithNoCallFailsAsInternal) {
    anolis::provider::ProviderHandle handle("bare", kEmptyInventoryProviderPath, {"--bare-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(started(handle));
    const auto called = handle.call("dev0", function(1, "f"), {}, [] { return true; });
    ASSERT_FALSE(called.ok());
    EXPECT_EQ(anolis::values::Status::Internal, called.error().code);
    EXPECT_EQ("Response missing call field", called.error().message);
    handle.stop();
}

// Reads that do not come back in time (#986). The stalled-read helper answers a
// read as its signal id says.
class ProviderTimeoutTest : public ::testing::Test {
protected:
    static constexpr int kTimeoutMs = 300;

    static anolis::provider::ExchangeError failed_read(anolis::provider::ProviderHandle &handle,
                                                       const std::vector<std::string> &how) {
        const auto read = handle.read("dev0", how);
        EXPECT_FALSE(read.ok());
        return read.ok() ? anolis::provider::ExchangeError{} : read.error();
    }

    anolis::provider::ProviderHandle handle_{
        "stalled", kStalledReadProviderPath, {}, kTimeoutMs, 1000, 1000, 1000, nullptr, 3};
};

TEST_F(ProviderTimeoutTest, OneReplyThatDoesNotComeKeepsTheSession) {
    ASSERT_TRUE(started(handle_));
    const auto error = failed_read(handle_, {});
    EXPECT_EQ(error.code, anolis::values::Status::DeadlineExceeded);
    EXPECT_TRUE(error.no_reply);
    EXPECT_TRUE(error.may_have_been_written);
    EXPECT_TRUE(handle_.is_available());
    EXPECT_TRUE(handle_.read("dev0", {"answer"}).ok());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, ALateReplyIsDiscardedAndTheNextReadGetsItsOwn) {
    ASSERT_TRUE(started(handle_));
    // The late reply is an error, so taking it for the next read's would show.
    EXPECT_TRUE(failed_read(handle_, {"error:450"}).no_reply);
    // Sent while the provider still sleeps: the late reply comes first.
    const auto next = handle_.read("dev0", {"answer"});
    EXPECT_TRUE(next.ok()) << next.error().message;
    EXPECT_TRUE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, ALateReplyThatCameWhileIdleIsDiscarded) {
    ASSERT_TRUE(started(handle_));
    EXPECT_TRUE(failed_read(handle_, {"error:400"}).no_reply);
    std::this_thread::sleep_for(300ms);
    const auto next = handle_.read("dev0", {"answer"});
    EXPECT_TRUE(next.ok()) << next.error().message;
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, ThreeInARowEndTheSession) {
    ASSERT_TRUE(started(handle_));
    EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    EXPECT_TRUE(handle_.is_available());
    EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    EXPECT_FALSE(handle_.is_available());
    const auto after = failed_read(handle_, {"answer"});
    EXPECT_EQ(after.code, anolis::values::Status::Unavailable);
    EXPECT_FALSE(after.no_reply) << "nothing was sent, so no reply was due";
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, AReplyInTimeStartsTheCountAgainAnErrorIncluded) {
    ASSERT_TRUE(started(handle_));
    for (int round = 0; round < 2; ++round) {
        EXPECT_TRUE(failed_read(handle_, {}).no_reply);
        EXPECT_TRUE(failed_read(handle_, {}).no_reply);
        EXPECT_FALSE(failed_read(handle_, {"error:0"}).no_reply);
        EXPECT_TRUE(handle_.is_available()) << "round " << round;
    }
    handle_.stop();
}

// A provider that is always late never answers in time, so its late replies do
// not keep the session.
TEST_F(ProviderTimeoutTest, LateRepliesDoNotStartTheCountAgain) {
    ASSERT_TRUE(started(handle_));
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(handle_.is_available()) << "read " << i;
        EXPECT_TRUE(failed_read(handle_, {"late:350"}).no_reply);
    }
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

// A provider that answers for one device and not for another is still given up.
TEST_F(ProviderTimeoutTest, AnotherDevicesRepliesDoNotHideOneThatIsStuck) {
    ASSERT_TRUE(started(handle_));
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(handle_.is_available()) << "read " << i;
        EXPECT_TRUE(handle_.read("dev1", {"answer"}).ok());
        EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    }
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

// Nor do the device's own replies to calls hide that its reads never come back.
TEST_F(ProviderTimeoutTest, RepliesToCallsDoNotHideReadsThatAreStuck) {
    ASSERT_TRUE(started(handle_));
    anolis::values::FunctionSpec function;
    function.function_id = 1;
    function.function_name = "set_pwm";
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(handle_.is_available()) << "read " << i;
        const auto called = handle_.call("dev0", function, {}, [] { return true; });
        EXPECT_TRUE(called.ok()) << "call " << i;
        EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    }
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

// A device left out of the inventory for one slow reply would be out of every
// stop's reach until a restart.
TEST_F(ProviderTimeoutTest, OneMissedReplyInDiscoveryEndsTheSession) {
    ASSERT_TRUE(started(handle_));
    EXPECT_FALSE(handle_.describe_device("dev0").ok());
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, TimeoutsOfSeveralDevicesCountTogether) {
    ASSERT_TRUE(started(handle_));
    EXPECT_FALSE(handle_.read("dev1", {}).ok());
    EXPECT_FALSE(handle_.read("dev2", {}).ok());
    EXPECT_TRUE(handle_.is_available());
    EXPECT_FALSE(handle_.read("dev3", {}).ok());
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

// #986: a provider that answers for itself while its devices' requests do not
// come back is still given up (controller-loss RFC, position 13).
TEST_F(ProviderTimeoutTest, HealthRepliesDoNotStartTheDevicesCountAgain) {
    ASSERT_TRUE(started(handle_));
    for (int i = 0; i < 3; ++i) {
        const auto report = handle_.health(std::nullopt);
        EXPECT_TRUE(report.ok()) << "health " << i;
        EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    }
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, HealthRepliesDoNotHideCallsThatAreStuck) {
    ASSERT_TRUE(started(handle_));
    anolis::values::FunctionSpec function;
    function.function_id = 1;
    function.function_name = "stuck";
    for (int i = 0; i < 3; ++i) {
        const auto report = handle_.health(std::nullopt);
        EXPECT_TRUE(report.ok()) << "health " << i;
        const auto called = handle_.call("dev0", function, {}, [] { return true; });
        ASSERT_FALSE(called.ok()) << "call " << i;
        EXPECT_TRUE(called.error().no_reply);
    }
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, HealthRequestsAloneCountToo) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kTimeoutMs, 1000, 1000, 1000,
                                            nullptr, 2);
    ASSERT_TRUE(started(handle));
    EXPECT_TRUE(failed_read(handle, {"late:1200"}).no_reply);
    // The helper sleeps through both.
    EXPECT_FALSE(handle.health(std::nullopt).ok());
    EXPECT_TRUE(handle.is_available()) << "a health request was counted for the device";
    EXPECT_FALSE(handle.health(std::nullopt).ok());
    EXPECT_FALSE(handle.is_available());
    handle.stop();
}

// Heartbeats (#987): the helper supports controller loss with --will.
class ProviderHeartbeatTest : public ProviderTimeoutTest {
protected:
    static std::unique_ptr<anolis::provider::ProviderHandle> handle(std::vector<std::string> args) {
        return std::make_unique<anolis::provider::ProviderHandle>("stalled", kStalledReadProviderPath, std::move(args),
                                                                  kTimeoutMs, 1000, 1000, 1000, nullptr, 3);
    }
    // One whose heartbeats wait long enough for an answer on a slow host too.
    static std::unique_ptr<anolis::provider::ProviderHandle> patient(std::vector<std::string> args) {
        auto made = handle(std::move(args));
        made->set_heartbeat_reply_wait(10s);
        return made;
    }
    // Whether a heartbeat was sent and has no answer.
    static bool unanswered(anolis::provider::ProviderHandle &handle) {
        const auto beat = handle.heartbeat(yes);
        return beat.ok() && !beat.value().answered;
    }
    static bool yes() { return true; }
};

TEST_F(ProviderHeartbeatTest, OnlyAProviderThatSaysSoSupportsIt) {
    ASSERT_TRUE(started(handle_));
    EXPECT_FALSE(handle_.supports_controller_loss());
    handle_.stop();
    auto no = handle({"--no-will"});
    ASSERT_TRUE(started(*no));
    EXPECT_FALSE(no->supports_controller_loss());
    no->stop();
    auto will = handle({"--will"});
    ASSERT_TRUE(started(*will));
    EXPECT_TRUE(will->supports_controller_loss());
    will->stop();
}

TEST_F(ProviderHeartbeatTest, ObservesAndReportsTheLossOnce) {
    auto will = patient({"--will"});
    ASSERT_TRUE(started(*will));
    const auto observed = will->observe_controller(900ms, yes);
    ASSERT_TRUE(observed.ok()) << observed.error().message;
    EXPECT_TRUE(observed.value().answered);
    EXPECT_TRUE(observed.value().losses.empty());
    const auto beat = will->heartbeat(yes);
    ASSERT_TRUE(beat.ok()) << beat.error().message;
    EXPECT_TRUE(beat.value().answered);
    ASSERT_EQ(beat.value().losses.size(), 1u);
    EXPECT_EQ(beat.value().losses[0].episode, 4u);
    ASSERT_TRUE(beat.value().losses[0].started_at.has_value());
    EXPECT_EQ(beat.value().losses[0].started_at->time_since_epoch(), std::chrono::milliseconds(1000500));
    const auto after = will->heartbeat(yes);
    ASSERT_TRUE(after.ok());
    EXPECT_TRUE(after.value().losses.empty()) << "reported twice";
    will->stop();
}

TEST_F(ProviderHeartbeatTest, IsNotSentWhenItsCheckRefusesOnceItHasTheTurn) {
    auto will = handle({"--will", "--stuck-heartbeats"});
    ASSERT_TRUE(started(*will));
    const auto beat = will->heartbeat([] { return false; });
    ASSERT_FALSE(beat.ok());
    EXPECT_FALSE(beat.error().may_have_been_written);
    EXPECT_FALSE(beat.error().no_reply);
    will->stop();
}

// A provider that answers everything but heartbeats is as useful as before, and
// its other misses count as they did.
TEST_F(ProviderHeartbeatTest, MissedHeartbeatsDoNotCountTowardsTheEndOfTheSession) {
    auto will = handle({"--will", "--stuck-heartbeats"});
    ASSERT_TRUE(started(*will));
    EXPECT_TRUE(unanswered(*will));
    EXPECT_TRUE(unanswered(*will));
    EXPECT_TRUE(failed_read(*will, {}).no_reply);
    EXPECT_TRUE(failed_read(*will, {}).no_reply);
    EXPECT_TRUE(will->is_available());
    EXPECT_TRUE(unanswered(*will));
    EXPECT_TRUE(will->is_available());
    EXPECT_TRUE(failed_read(*will, {}).no_reply);
    EXPECT_FALSE(will->is_available());
    will->stop();
}

// A stop waits for the exchange in progress, and one without an answer in time
// while it runs ends the session: not for a heartbeat.
TEST_F(ProviderHeartbeatTest, AMissedHeartbeatNeitherHoldsUpAStopNorEndsTheSession) {
    anolis::provider::ProviderTurns turns;
    anolis::provider::ProviderHandle will("stalled", kStalledReadProviderPath, {"--will", "--stuck-heartbeats"}, 10000,
                                          1000, 1000, 1000, turns.for_id("p"), 3);
    ASSERT_TRUE(started(will));
    const auto making_safe = turns.make_safe();
    const auto began = std::chrono::steady_clock::now();
    EXPECT_TRUE(unanswered(will));
    EXPECT_LT(std::chrono::steady_clock::now() - began, 5s) << "it waited out the provider's timeout";
    EXPECT_TRUE(will.is_available());
    const auto called =
        will.call("dev0", function(1, "off"), {}, [] { return true; }, anolis::provider::Priority::Stop);
    EXPECT_TRUE(called.ok()) << "the stop's call";
    will.stop();
}

// A write to a provider that reads nothing blocks once its pipe is full.
TEST_F(ProviderHeartbeatTest, NoMoreAreSentWhileThreeHaveNoAnswer) {
    auto will = handle({"--will", "--slow-heartbeats"});
    ASSERT_TRUE(started(*will));
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(unanswered(*will)) << "heartbeat " << i;
    }
    const auto fourth = will->heartbeat(yes);
    ASSERT_FALSE(fourth.ok());
    EXPECT_FALSE(fourth.error().may_have_been_written);
    EXPECT_TRUE(will->is_available());
    // The answers have come: the next one takes them in and goes out.
    std::this_thread::sleep_for(2500ms);
    EXPECT_TRUE(unanswered(*will));
    EXPECT_TRUE(will->is_available());
    will->stop();
}

// A provider reports a loss once, so the report must not go with a late reply,
// nor when every reply is late.
TEST_F(ProviderHeartbeatTest, ALossInALateReplyComesWithTheNext) {
    for (const bool read_between : {false, true}) {
        auto will = handle({"--will", read_between ? "--slow-first-heartbeat" : "--slow-heartbeats"});
        ASSERT_TRUE(started(*will));
        EXPECT_TRUE(unanswered(*will));
        std::this_thread::sleep_for(1000ms);
        if (read_between) {
            EXPECT_TRUE(will->read("dev0", {"answer"}).ok());
        }
        const auto next = will->heartbeat(yes);
        ASSERT_TRUE(next.ok()) << next.error().message;
        ASSERT_EQ(next.value().losses.size(), 1u) << "read between: " << read_between;
        EXPECT_EQ(next.value().losses[0].episode, 4u);
        const auto after = will->heartbeat(yes);
        ASSERT_TRUE(after.ok());
        EXPECT_TRUE(after.value().losses.empty()) << "reported twice";
        will->stop();
    }
}

// Or it would be asked for ever: whoever sends them stops at an error.
TEST_F(ProviderHeartbeatTest, ALateRefusalIsTheErrorOfTheNext) {
    auto will = handle({"--will", "--slow-first-heartbeat", "--refuse-first-heartbeat"});
    ASSERT_TRUE(started(*will));
    EXPECT_TRUE(unanswered(*will));
    std::this_thread::sleep_for(1000ms);
    const auto next = will->heartbeat(yes);
    ASSERT_FALSE(next.ok());
    EXPECT_TRUE(next.error().may_have_been_written);
    EXPECT_FALSE(next.error().no_reply);
    EXPECT_NE(next.error().message.find("no beats"), std::string::npos) << next.error().message;
    EXPECT_TRUE(will->is_available());
    EXPECT_TRUE(will->read("dev0", {"answer"}).ok());
    will->stop();
}

// Controller-loss RFC, position 13: a reader that answers heartbeats while a
// handler is stuck on its bus is still given up.
TEST_F(ProviderHeartbeatTest, AnsweredHeartbeatsDoNotHideReadsThatAreStuck) {
    auto will = patient({"--will"});
    ASSERT_TRUE(started(*will));
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(will->is_available()) << "read " << i;
        // A device each, so only the count over all of them ends the session.
        const auto read = will->read("dev" + std::to_string(i), {});
        ASSERT_FALSE(read.ok());
        EXPECT_TRUE(read.error().no_reply);
        if (i < 2) {
            const auto beat = will->heartbeat(yes);
            EXPECT_TRUE(beat.ok() && beat.value().answered);
        }
    }
    EXPECT_FALSE(will->is_available());
    will->stop();
}

// Polling cannot starve it.
TEST_F(ProviderHeartbeatTest, GoesAheadOfAReadThatWaitedFirst) {
    auto turn = std::make_shared<anolis::provider::ProviderTurn>();
    anolis::provider::ProviderHandle will("stalled", kStalledReadProviderPath, {"--will"}, 5000, 1000, 1000, 1000,
                                          turn);
    ASSERT_TRUE(started(will));
    auto in_progress = turn->take();
    std::mutex order_mutex;
    std::vector<std::string> order;
    const auto done = [&](const char *what) {
        std::lock_guard<std::mutex> lock(order_mutex);
        order.emplace_back(what);
    };
    const auto wait_for_waiters = [&](std::size_t count) {
        for (int i = 0; i < 5000 && turn->waiting() < count; ++i) {
            std::this_thread::sleep_for(1ms);
        }
        return turn->waiting() == count;
    };
    std::thread reader([&] {
        // Slow, so that the order they finish in is the order they were served in.
        EXPECT_TRUE(will.read("dev0", {"late:200"}).ok());
        done("read");
    });
    EXPECT_TRUE(wait_for_waiters(1));
    std::thread beater([&] {
        EXPECT_TRUE(will.heartbeat(yes).ok());
        done("heartbeat");
    });
    EXPECT_TRUE(wait_for_waiters(2));
    in_progress = anolis::provider::ProviderTurn::Held();
    reader.join();
    beater.join();
    EXPECT_EQ(order, (std::vector<std::string>{"heartbeat", "read"}));
    will.stop();
}

class ProviderMakingSafeTest : public ProviderTimeoutTest {
protected:
    anolis::provider::ProviderTurns turns_;
    anolis::provider::ProviderHandle in_runtime_{"stalled", kStalledReadProviderPath, {}, kTimeoutMs, 1000, 1000,
                                                 1000,      turns_.for_id("stalled"), 3};
};

// While outputs are being made safe, the calls to other providers wait for this
// one: the first timeout ends the session, as before #986.
TEST_F(ProviderMakingSafeTest, OneTimeoutEndsTheSession) {
    ASSERT_TRUE(started(in_runtime_));
    {
        const auto making_safe = turns_.make_safe();
        EXPECT_TRUE(in_runtime_.read("dev0", {"answer"}).ok());
    }
    EXPECT_TRUE(failed_read(in_runtime_, {}).no_reply);
    EXPECT_TRUE(in_runtime_.is_available()) << "after the scope, one is not enough";
    EXPECT_TRUE(in_runtime_.read("dev0", {"answer"}).ok());
    const auto making_safe = turns_.make_safe();
    EXPECT_TRUE(failed_read(in_runtime_, {}).no_reply);
    EXPECT_FALSE(in_runtime_.is_available());
    in_runtime_.stop();
}

TEST_F(ProviderMakingSafeTest, AnExchangeAlreadyInProgressIsIncluded) {
    ASSERT_TRUE(started(in_runtime_));
    std::thread poll([&] { EXPECT_TRUE(failed_read(in_runtime_, {}).no_reply); });
    std::this_thread::sleep_for(100ms);
    const auto making_safe = turns_.make_safe();
    poll.join();
    EXPECT_FALSE(in_runtime_.is_available());
    in_runtime_.stop();
}

TEST_F(ProviderTimeoutTest, WithOneAllowedTheFirstEndsTheSession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kTimeoutMs, 1000, 1000, 1000,
                                            nullptr, 1);
    ASSERT_TRUE(started(handle));
    EXPECT_TRUE(failed_read(handle, {}).no_reply);
    EXPECT_FALSE(handle.is_available());
    handle.stop();
}

// Damaged framing ends the session at once, whatever the count.
TEST_F(ProviderTimeoutTest, AFrameThatStopsHalfWayEndsTheSession) {
    ASSERT_TRUE(started(handle_));
    const auto error = failed_read(handle_, {"half"});
    EXPECT_EQ(error.code, anolis::values::Status::Unavailable);
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, AFrameThatIsNoReplyEndsTheSession) {
    ASSERT_TRUE(started(handle_));
    EXPECT_EQ(failed_read(handle_, {"garbage"}).code, anolis::values::Status::Internal);
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

TEST_F(ProviderTimeoutTest, AReplyToARequestNeverSentEndsTheSession) {
    ASSERT_TRUE(started(handle_));
    // Also after a timeout: only the request that timed out may answer late.
    EXPECT_TRUE(failed_read(handle_, {}).no_reply);
    EXPECT_EQ(failed_read(handle_, {"wrong-id"}).code, anolis::values::Status::Internal);
    EXPECT_FALSE(handle_.is_available());
    handle_.stop();
}

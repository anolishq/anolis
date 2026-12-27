#include "provider/provider_handle.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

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

// Starts a ReadSignals that the provider never answers, and returns once it
// has had time to take the session.
std::future<bool> start_stuck_read(anolis::provider::ProviderHandle &handle) {
    auto stuck = std::async(std::launch::async, [&handle] {
        adpp::ReadSignalsResponse response;
        adpp::Status_Code status{};
        return handle.read_signals("dev0", {}, response, status);
    });
    std::this_thread::sleep_for(200ms);
    return stuck;
}

}  // namespace

TEST(ProviderHandleTest, StartFailsOnHelloProtocolVersionMismatch) {
    const std::filesystem::path helper_path(kHelloMismatchProviderPath);
    ASSERT_TRUE(std::filesystem::exists(helper_path)) << "Missing helper executable: " << helper_path.string();

    anolis::provider::ProviderHandle handle("proto-mismatch", helper_path.string(), {}, 1000, 1000, 1000, 1000);

    EXPECT_FALSE(handle.start(std::nullopt).ok());
    EXPECT_NE(handle.last_error().find("Protocol version mismatch"), std::string::npos)
        << "Unexpected error: " << handle.last_error();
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
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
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
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    adpp::GetHealthResponse response;
    EXPECT_TRUE(handle.try_get_health(response, 250ms)) << handle.last_error();
    handle.stop();
}

// #411: behind a call that holds the session, try_get_health gives up after
// its wait instead of the call's timeout.
TEST(ProviderHandleTest, TryGetHealthGivesUpOnABusySession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    auto stuck = start_stuck_read(handle);

    const auto start = std::chrono::steady_clock::now();
    adpp::GetHealthResponse response;
    EXPECT_FALSE(handle.try_get_health(response, 250ms));
    const auto waited = elapsed_since(start);
    EXPECT_GE(waited, 250ms);
    EXPECT_LT(waited, 1000ms) << "waited out the stuck read";

    EXPECT_FALSE(stuck.get());
    handle.stop();
}

// The plain get_health still queues behind the stuck read, which is what the
// startup watchdog preflight relies on.
TEST(ProviderHandleTest, GetHealthWaitsForABusySession) {
    anolis::provider::ProviderHandle handle("stalled", kStalledReadProviderPath, {}, kStalledTimeoutMs, 1000, 1000,
                                            1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    auto stuck = start_stuck_read(handle);

    const auto start = std::chrono::steady_clock::now();
    adpp::GetHealthResponse response;
    handle.get_health(response);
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
    EXPECT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    EXPECT_TRUE(handle.is_available());
    EXPECT_TRUE(handle.stop());
}

TEST(ProviderHandleTest, StartWithinRefusesWhenHelloAndWaitReadyTogetherOutlastTheBudget) {
    auto handle = slow_startup_handle();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(handle.start(1000ms).ok());
    const auto waited = elapsed_since(start);
    EXPECT_GE(waited, 1000ms);
    EXPECT_LT(waited, 2000ms) << "WaitReady waited its own timeout, not what Hello left of the budget";
    EXPECT_FALSE(handle.last_error().empty());
    EXPECT_FALSE(handle.is_available());
    EXPECT_TRUE(handle.stop()) << "the refused provider was not reaped";
}

TEST(ProviderHandleTest, StartWithinAcceptsWhenHelloAndWaitReadyFitTheBudget) {
    auto handle = slow_startup_handle();
    EXPECT_TRUE(handle.start(5000ms).ok()) << handle.last_error();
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
    EXPECT_TRUE(budgeted ? handle.start(4000ms).ok() : handle.start(std::nullopt).ok()) << handle.last_error();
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
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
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

// #950: a failed exchange reports its own code and message, though the
// provider's shared last error has since moved on to another exchange.
TEST(ProviderHandleTest, AFailedExchangeKeepsItsOwnErrorAfterAnotherExchange) {
    anolis::provider::ProviderHandle handle("fails", kEmptyInventoryProviderPath, {"--fail-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();

    adpp::CallResponse call_response;
    anolis::provider::ExchangeError call_error;
    EXPECT_FALSE(handle.call("rlht0", 2, "set_mode", {}, call_response, call_error, [] { return true; }));

    adpp::ReadSignalsResponse read_response;
    anolis::provider::ExchangeError read_error;
    EXPECT_FALSE(handle.read_signals("dcmt1", {"pwm"}, read_response, read_error));

    EXPECT_EQ(anolis::values::Status::FailedPrecondition, call_error.code);
    EXPECT_NE(call_error.message.find("rlht0/set_mode refused"), std::string::npos) << call_error.message;
    EXPECT_EQ(anolis::values::Status::Unavailable, read_error.code);
    EXPECT_NE(read_error.message.find("dcmt1 did not answer"), std::string::npos) << read_error.message;
    // The shared field is the later exchange's, which is what a caller that
    // looked after the call would have reported.
    EXPECT_NE(handle.last_error().find("dcmt1"), std::string::npos) << handle.last_error();
    handle.stop();
}

// #950 as it happened: a call and a poll's read share one session on two
// threads. Each failure carries its own code and names its own request;
// read from the shared fields after the exchange, most runs report the
// other's.
TEST(ProviderHandleTest, ConcurrentFailuresEachReportTheirOwnError) {
    anolis::provider::ProviderHandle handle("fails", kEmptyInventoryProviderPath, {"--fail-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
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
            adpp::CallResponse response;
            anolis::provider::ExchangeError error;
            handle.call("rlht0", 2, "set_mode", {}, response, error, [] { return true; });
            if (error.code != anolis::values::Status::FailedPrecondition ||
                error.message.find("rlht0/set_mode refused") == std::string::npos) {
                ++call_wrong;
            }
        }
    });
    std::thread reader([&] {
        for (int i = 0; i < kRounds; ++i) {
            adpp::ReadSignalsResponse response;
            anolis::provider::ExchangeError error;
            handle.read_signals("dcmt1", {"pwm"}, response, error);
            if (error.code != anolis::values::Status::Unavailable ||
                error.message.find("dcmt1 did not answer") == std::string::npos) {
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
// over, and a refusal sends nothing and leaves the last exchange's error alone.
TEST(ProviderHandleTest, ACallIsAskedAboutOnceItHasTheSession) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("anolis_dispatch_check_test-" + std::to_string(nonce));
    fs::create_directories(dir);
    std::ofstream(dir / "hold_read") << "1";
    anolis::provider::ProviderHandle handle("held", kEmptyInventoryProviderPath, {"--stop-chain", dir.string()}, 15000,
                                            1000, 1000, 1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    const std::string error_before = handle.last_error();

    std::atomic<bool> read_over{false};
    auto read = std::async(std::launch::async, [&] {
        adpp::ReadSignalsResponse response;
        adpp::Status_Code status;
        return handle.read_signals("gpio0", {"chain_open"}, response, status);
    });
    for (int i = 0; i < 500 && !fs::exists(dir / "reading"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(fs::exists(dir / "reading")) << "control: the read must hold the session";

    std::atomic<int> asked{0};
    bool asked_after_read = false;
    anolis::provider::ExchangeError error;
    auto call = std::async(std::launch::async, [&] {
        adpp::CallResponse response;
        return handle.call("motor0", 1, "set_pwm", {}, response, error, [&] {
            ++asked;
            asked_after_read = read_over.load();
            return false;
        });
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
    EXPECT_EQ(adpp::Status_Code_CODE_OK, handle.last_status_code());
    EXPECT_EQ(error_before, handle.last_error());
    EXPECT_TRUE(handle.is_available());
    handle.stop();
    fs::remove_all(dir);
}

// A reply with no call in it fails the call as INTERNAL, not as the envelope's OK.
TEST(ProviderHandleTest, AReplyWithNoCallFailsAsInternal) {
    anolis::provider::ProviderHandle handle("bare", kEmptyInventoryProviderPath, {"--bare-calls"}, 1000, 1000, 1000,
                                            1000);
    ASSERT_TRUE(handle.start(std::nullopt).ok()) << handle.last_error();
    adpp::CallResponse response;
    anolis::provider::ExchangeError error;
    EXPECT_FALSE(handle.call("dev0", 1, "f", {}, response, error, [] { return true; }));
    EXPECT_EQ(anolis::values::Status::Internal, error.code);
    EXPECT_EQ("Response missing call field", error.message);
    handle.stop();
}

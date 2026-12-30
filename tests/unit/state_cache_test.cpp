#include "state/state_cache.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

#include "events/event_emitter.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "provider/provider_session.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "state/device_loss_book.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

class StateCacheTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        provider_registry = std::make_unique<registry::ProviderRegistry>(*registry);
        mock_provider = std::make_shared<StrictMock<MockProviderHandle>>();
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Return(true));
        provider_registry->add_provider("sim0", mock_provider);
    }

    void RegisterMockDevice() {
        // Mock list_devices
        EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
            Device dev;
            dev.set_device_id("dev1");
            dev.set_label("Test Device");
            devices.push_back(dev);
            return true;
        }));

        // Mock describe_device
        EXPECT_CALL(*mock_provider, describe_device("dev1", _))
            .WillOnce(Invoke([](const std::string &, DescribeDeviceResponse &response) {
                auto *device = response.mutable_device();
                device->set_device_id("dev1");
                device->set_label("Test Device");

                // Add a signal
                auto *caps = response.mutable_capabilities();
                auto *sig = caps->add_signals();
                sig->set_signal_id("temp");
                sig->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                sig->set_poll_hint_hz(1.0);  // Implies default
                return true;
            }));

        registry->discover_provider("sim0", *mock_provider);
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<registry::ProviderRegistry> provider_registry;
    std::shared_ptr<MockProviderHandle> mock_provider;
    std::unique_ptr<state::StateCache> state_cache;
};

TEST_F(StateCacheTest, Initialization) {
    state_cache = std::make_unique<state::StateCache>(*registry, 100);
    EXPECT_TRUE(state_cache->initialize());
}

TEST_F(StateCacheTest, PollAndRead) {
    RegisterMockDevice();

    state_cache = std::make_unique<state::StateCache>(*registry, 100);
    EXPECT_TRUE(state_cache->initialize());

    // Expect polls
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &ids, ReadSignalsResponse &response,
                            anolis::deviceprovider::v1::Status_Code &) {
            // Verify we are asked for "temp"
            bool asking_temp = false;
            for (const auto &id : ids)
                if (id == "temp") asking_temp = true;
            if (!asking_temp) {
                return false;
            }

            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
            return true;
        }));

    state_cache->poll_once(*provider_registry);

    auto result = state_cache->get_signal_value("sim0/dev1", "temp");
    ASSERT_TRUE(result != nullptr);
    EXPECT_DOUBLE_EQ(std::get<double>(result->value), 25.5);
    EXPECT_FALSE(result->is_stale(std::chrono::seconds(2)));
}

TEST_F(StateCacheTest, Staleness) {
    RegisterMockDevice();
    state_cache = std::make_unique<state::StateCache>(*registry, 100);
    EXPECT_TRUE(state_cache->initialize());

    // 1. Initial State: Stale Quality
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                            anolis::deviceprovider::v1::Status_Code &) {
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_STALE);
            return true;
        }));

    state_cache->poll_once(*provider_registry);
    auto result = state_cache->get_signal_value("sim0/dev1", "temp");
    ASSERT_TRUE(result != nullptr);
    EXPECT_TRUE(result->is_stale(std::chrono::seconds(2)));
}

TEST_F(StateCacheTest, TimeBasedStaleness) {
    RegisterMockDevice();
    state_cache = std::make_unique<state::StateCache>(*registry, 100);
    EXPECT_TRUE(state_cache->initialize());

    // 1. Poll with OK quality
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                            anolis::deviceprovider::v1::Status_Code &) {
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
            return true;
        }));

    // Perform poll
    state_cache->poll_once(*provider_registry);

    // Capture the time "now" effectively used by the poll (it uses system_clock internally for setting timestamp during
    // poll) Actually, poll_once sets the timestamp = now(). We can't easily inject time into poll_once without
    // refactoring StateCache::poll_once too, BUT we can use the time we pass to is_stale to simulate the passage of
    // time relative to whenever the poll happened.

    auto result = state_cache->get_signal_value("sim0/dev1", "temp");
    ASSERT_TRUE(result != nullptr);

    // Get the timestamp from the result (it's public in the struct usually, or accessible)
    // Wait, CachedSignalValue struct definition in header:
    // struct CachedSignalValue { ... time_point timestamp; ... }
    // It's a struct, so public by default.

    auto poll_time = result->timestamp;

    // Check at poll time -> Not stale
    EXPECT_FALSE(result->is_stale(std::chrono::seconds(2), poll_time));
    EXPECT_EQ(result->age(poll_time).count(), 0);

    // Check 1 second later -> Not stale (limit is 2000ms)
    EXPECT_FALSE(result->is_stale(std::chrono::seconds(2), poll_time + std::chrono::seconds(1)));

    // Check 3 seconds later -> Stale
    EXPECT_TRUE(result->is_stale(std::chrono::seconds(2), poll_time + std::chrono::seconds(3)));
    EXPECT_GE(result->age(poll_time + std::chrono::seconds(3)).count(), 3000);
}

TEST_F(StateCacheTest, ConcurrencyStress) {
    RegisterMockDevice();
    state_cache = std::make_unique<state::StateCache>(*registry, 10);  // Fast poll
    EXPECT_TRUE(state_cache->initialize());

    std::atomic<bool> running{true};
    std::atomic<bool> failed{false};

    // Writer Thread (Simulated Poll)
    std::thread writer([&]() {
        // Setup a persistent expectation that returns changing values
        EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
            .WillRepeatedly(Invoke([](const std::string &, const std::vector<std::string> &,
                                      ReadSignalsResponse &response, anolis::deviceprovider::v1::Status_Code &) {
                auto *v = response.add_values();
                v->set_signal_id("temp");
                v->mutable_value()->set_double_value(rand() % 100);
                v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
                return true;
            }));

        while (running) {
            state_cache->poll_once(*provider_registry);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    // Reader Threads
    std::vector<std::thread> readers;
    readers.reserve(5);
    for (int i = 0; i < 5; ++i) {
        readers.emplace_back([&]() {
            while (running) {
                try {
                    auto res = state_cache->get_signal_value("sim0/dev1", "temp");
                    // Just access it to ensure no segfault
                    if (res && std::get<double>(res->value) < -1) failed = true;
                } catch (...) {
                    failed = true;
                }
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    running = false;

    writer.join();
    for (auto &t : readers) t.join();

    EXPECT_FALSE(failed);
}

TEST_F(StateCacheTest, InitializeIsIdempotentAndDoesNotDuplicatePollConfigs) {
    RegisterMockDevice();
    state_cache = std::make_unique<state::StateCache>(*registry, 100);

    EXPECT_TRUE(state_cache->initialize());
    EXPECT_TRUE(state_cache->initialize());

    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .Times(1)
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                            anolis::deviceprovider::v1::Status_Code &) {
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(42.0);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
            return true;
        }));

    state_cache->poll_once(*provider_registry);
}

TEST_F(StateCacheTest, MissingProviderMarksCachedDeviceUnavailable) {
    RegisterMockDevice();
    state_cache = std::make_unique<state::StateCache>(*registry, 100);
    EXPECT_TRUE(state_cache->initialize());

    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .Times(1)
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                            anolis::deviceprovider::v1::Status_Code &) {
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
            return true;
        }));

    state_cache->poll_once(*provider_registry);

    ASSERT_TRUE(provider_registry->remove_provider("sim0"));
    state_cache->poll_once(*provider_registry);

    auto state = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(state != nullptr);
    EXPECT_FALSE(state->provider_available);
}

//=============================================================================
// Device loss (#285), as the book records it
//=============================================================================

namespace {

// A loss or a return the device-loss book recorded for a device, as the
// cache's reachability edges reported them until #1165: a loss on the first
// failure the device answered or could not answer since it was last back, and
// one more if that outage worsens to a transport failure (#764).
struct ReachabilityEvent {
    std::string device_handle;
    bool reachable;
    bool transport;  // a loss the device could not answer
};

// A read that succeeds with one value, and one that fails with a given code.
auto good_read() {
    return Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                     anolis::deviceprovider::v1::Status_Code &status) {
        auto *v = response.add_values();
        v->set_signal_id("temp");
        v->mutable_value()->set_double_value(25.5);
        v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
        status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
        return true;
    });
}

auto failed_read(anolis::deviceprovider::v1::Status_Code code) {
    return Invoke([code](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                         anolis::deviceprovider::v1::Status_Code &status) {
        status = code;
        return false;
    });
}

}  // namespace

// The host's shutdown flag, as StateCache is given it (#350). Only the
// shutdown tests set it; every reachability test clears it in SetUp.
namespace {
std::atomic<bool> host_shutting_down{false};
bool test_shutting_down() { return host_shutting_down.load(); }
}  // namespace

class StateCacheReachabilityTest : public StateCacheTest {
protected:
    void SetUp() override {
        StateCacheTest::SetUp();
        RegisterMockDevice();
        host_shutting_down.store(false);
        state_cache = std::make_unique<state::StateCache>(*registry, 100, &test_shutting_down);
        ASSERT_TRUE(state_cache->initialize());
        // The poll loop logs last_error() on a failed read.
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("read failed"));
    }

    // Record the loss or return the book holds for the device since the last
    // look: one step reads it once at most. A device a restart drops is not
    // listed, so its #801 loss is not seen here; those tests look at the latch.
    void look() {
        const auto now = state_cache->device_loss_book().reach("sim0/dev1");
        const auto was = last_reach_.value_or(state::DeviceLossBook::Reach{});
        if (now && now->loss_reported && (!was.loss_reported || (now->loss_transport && !was.loss_transport))) {
            events.push_back({"sim0/dev1", false, now->loss_transport});
        } else if (now && was.loss_reported && !now->loss_reported) {
            events.push_back({"sim0/dev1", true, false});
        }
        last_reach_ = now;
    }
    void poll() {
        state_cache->poll_once(*provider_registry);
        look();
    }
    void rebuild() {
        state_cache->rebuild_poll_configs("sim0");
        look();
    }
    void mark_provider_lost() {
        state_cache->mark_provider_lost("sim0");
        look();
    }
    bool latched() const { return state_cache->device_loss_book().is_latched("sim0/dev1"); }

    std::vector<ReachabilityEvent> events;

private:
    std::optional<state::DeviceLossBook::Reach> last_reach_;
};

// The single most important property: the loss is judged by the code of the
// read that failed, NOT the provider's shared last-value field. A concurrent
// RPC on another thread (a health probe answering OK, a tree call) can
// overwrite that field between the failing read returning and the poll loop
// looking. Here the shared field says OK while the read itself says
// DEADLINE_EXCEEDED; the latch must see DEADLINE_EXCEEDED or a dark board is
// never latched.
TEST_F(StateCacheReachabilityTest, LossEdgeCarriesTheFailingReadsStatusNotTheSharedField) {
    EXPECT_CALL(*mock_provider, last_status_code())
        .WillRepeatedly(Return(anolis::deviceprovider::v1::Status_Code_CODE_OK));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED));

    poll();

    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].device_handle, "sim0/dev1");
    EXPECT_FALSE(events[0].reachable);
    EXPECT_TRUE(events[0].transport);
    EXPECT_TRUE(latched());
}

// The host is told once when a read's loss latches the device, outside the
// cache's lock, so it can log the loss and say whether a stop explains it
// (#483). A loss the device answered, a provider loss and the repeats of an
// outage already latched tell it nothing.
TEST_F(StateCacheReachabilityTest, TheHostIsToldOnceWhenAReadsLossLatches) {
    std::vector<std::string> engaged;
    state_cache->set_latch_engaged_sink([&engaged](const std::string &handle) { engaged.push_back(handle); });
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(Invoke([&available](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                      anolis::deviceprovider::v1::Status_Code &status) {
            available = false;  // the provider did not answer
            status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
            return false;
        }))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    poll();
    EXPECT_TRUE(engaged.empty()) << "a loss the device answered does not latch";
    poll();
    available = true;
    EXPECT_TRUE(engaged.empty()) << "a provider loss does not latch";
    poll();
    EXPECT_EQ(engaged, std::vector<std::string>{"sim0/dev1"});
    poll();
    EXPECT_EQ(engaged, std::vector<std::string>{"sim0/dev1"}) << "told again for an outage already latched";
}

// The poll loop re-reports a lost device every cycle. A loss is recorded on
// the EDGE only; the latch is idempotent, but the safe-state re-issue on the
// return is not something to run every 2.5 s.
TEST_F(StateCacheReachabilityTest, FiresOncePerEdgeNotOncePerFailedPoll) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read())
        .WillOnce(good_read());

    for (int i = 0; i < 5; ++i) {
        poll();
    }

    ASSERT_EQ(events.size(), 2U);
    EXPECT_FALSE(events[0].reachable);
    EXPECT_TRUE(events[0].transport);
    EXPECT_TRUE(events[1].reachable);
    EXPECT_EQ(state_cache->device_loss_book().due(), std::vector<std::string>{"sim0/dev1"})
        << "one re-assert for the return, not one per good read";
}

// #764: the worst status of an outage decides the latch. A transient INTERNAL
// alone does not latch, but UNAVAILABLE later in the same outage must, and the
// device's return must then re-assert its safe state.
TEST_F(StateCacheReachabilityTest, UnavailableAfterInternalInTheSameOutageLatches) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read());

    poll();
    ASSERT_EQ(events.size(), 1U) << "control: the INTERNAL read must have recorded the first loss";
    EXPECT_FALSE(latched()) << "control: INTERNAL alone does not latch";

    poll();
    EXPECT_TRUE(latched()) << "UNAVAILABLE during the outage did not latch";

    poll();
    EXPECT_EQ(state_cache->device_loss_book().due(), std::vector<std::string>{"sim0/dev1"})
        << "the return did not ask for a safe-state re-assert";
}

// The further edge is for a worsening only: a status that does not worsen the
// outage stays silent, so the book still records one loss per outage otherwise.
TEST_F(StateCacheReachabilityTest, AStatusThatDoesNotWorsenTheOutageFiresNoFurtherEdge) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    for (int i = 0; i < 5; ++i) {
        poll();
    }

    ASSERT_EQ(events.size(), 2U) << "INTERNAL, then the first transport failure, and nothing after";
    EXPECT_FALSE(events[0].transport);
    EXPECT_TRUE(events[1].transport);
}

// A device that starts reachable and stays reachable produces no edge. In
// particular the FIRST successful poll must not fire "became reachable": that
// would re-issue safe state to every device at startup.
TEST_F(StateCacheReachabilityTest, NoEdgeWhileHealthy) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).Times(3).WillRepeatedly(good_read());

    for (int i = 0; i < 3; ++i) {
        poll();
    }

    EXPECT_TRUE(events.empty());
}

// The supervised-provider-restart path marks every device of the provider
// unavailable WITHOUT recording a loss. That is deliberate: the devices
// did not lose power, and latching on a supervised restart would recreate the
// spurious-re-arm problem the transport classification exists to avoid.
TEST_F(StateCacheReachabilityTest, ProviderUnavailableRecordsNoLoss) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());
    poll();

    ASSERT_TRUE(provider_registry->remove_provider("sim0"));
    poll();

    auto state = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(state != nullptr);
    EXPECT_FALSE(state->provider_available);
    EXPECT_TRUE(events.empty());
}

// A supervised provider restart rebuilds poll configs. The rebuilt state must
// inherit the device's reachability: if it was lost before the restart, its
// first successful poll afterwards IS the return edge, and resetting the flag
// to "reachable" during the rebuild would swallow it.
TEST_F(StateCacheReachabilityTest, ReturnEdgeSurvivesProviderRebuild) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read());

    poll();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_FALSE(events[0].reachable);

    rebuild();
    auto state = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(state != nullptr);
    EXPECT_FALSE(state->provider_available) << "rebuild must not claim a device reachable before polling it";

    poll();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_TRUE(events[1].reachable);
}

// A rebuild carries how the outage was classified, so a device already reported
// as a transport loss does not report another after a provider restart.
TEST_F(StateCacheReachabilityTest, TransportLossCarriedAcrossARebuildFiresNoFurtherEdge) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    poll();
    rebuild();
    poll();

    EXPECT_EQ(events.size(), 1U);
}

// An OUT-OF-BAND failure -- the provider itself did not answer and its session
// is now unhealthy -- is provider loss, not device loss, whichever thread
// notices it first. The device goes unavailable but no loss is recorded, the
// same outcome as the poll loop's own is_available() check. The status code
// alone cannot make this distinction: a hung provider yields DEADLINE_EXCEEDED
// exactly like a dark board does.
TEST_F(StateCacheReachabilityTest, OutOfBandFailureRecordsNoLoss) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([&available](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                      anolis::deviceprovider::v1::Status_Code &status) {
            // What ProviderHandle does on a transport failure: mark the session
            // unhealthy and report a transport-class code.
            available = false;
            status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
            return false;
        }));

    poll();

    auto state = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(state != nullptr);
    EXPECT_FALSE(state->provider_available);
    EXPECT_TRUE(events.empty());
}

// A board that is dark when its provider dies. Provider loss marks the device
// unavailable without recording a loss; the supervisor restarts the provider; the
// first poll afterwards fails IN-BAND because the board is still dark. That
// is the loss, and it must be recorded -- deriving it from provider_available,
// which the restart carried over as false, would swallow it and the board
// would never latch for that outage.
TEST_F(StateCacheReachabilityTest, DeviceDarkAcrossProviderRestartStillLatches) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read());

    // Provider loss, seen by the poll loop: no loss recorded.
    ASSERT_TRUE(provider_registry->remove_provider("sim0"));
    poll();
    ASSERT_TRUE(events.empty());
    ASSERT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);

    // Supervisor brings the provider back and rebuilds; the board is still dark.
    provider_registry->add_provider("sim0", mock_provider);
    rebuild();
    poll();

    ASSERT_EQ(events.size(), 1U) << "the first in-band failure after a provider restart is the loss edge";
    EXPECT_FALSE(events[0].reachable);
    EXPECT_TRUE(events[0].transport);

    // And the board's return is still reported once.
    poll();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_TRUE(events[1].reachable);
}

// A provider that says nothing in time is not a device loss either, though its
// session goes on (#986): the device goes unavailable, and neither the loss nor
// its return is recorded, so no operator has to re-arm.
TEST_F(StateCacheReachabilityTest, AReadWithNoReplyIsTheProvidersNotTheDevices) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED))
        .WillOnce(good_read());
    mock_provider->own_failure =
        provider::ExchangeError{anolis::values::Status::DeadlineExceeded, "Timeout waiting for response", true, true};

    poll();
    EXPECT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);
    EXPECT_TRUE(events.empty());

    poll();
    EXPECT_TRUE(state_cache->get_device_state("sim0/dev1")->provider_available);
    EXPECT_TRUE(events.empty());
}

// The provider's own DEADLINE_EXCEEDED says that the device did not answer it,
// which is a device loss as before.
TEST_F(StateCacheReachabilityTest, ADeadlineTheProviderReportsIsStillADeviceLoss) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED));

    poll();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_FALSE(events[0].reachable);
    EXPECT_TRUE(events[0].transport);
}

//=============================================================================
// Read failures during shutdown (#350)
//
// On a stop, the providers get the signal at the same time as the runtime and
// exit under the poll loop. Those failed reads are the shutdown, not a device
// fault: no ERROR line and no loss edge. Before shutdown, the same failure is
// still both.
//=============================================================================

namespace {

std::string poll_once_capturing_log(state::StateCache &cache, registry::ProviderRegistry &providers) {
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    cache.poll_once(providers);
    std::cerr.rdbuf(old);
    return captured.str();
}

}  // namespace

class StateCacheShutdownTest : public StateCacheReachabilityTest {
protected:
    static void request_shutdown() { host_shutting_down.store(true); }
    std::string poll_capturing_log() {
        auto log = poll_once_capturing_log(*state_cache, *provider_registry);
        look();
        return log;
    }
};

TEST_F(StateCacheShutdownTest, ReadFailureBeforeShutdownLogsErrorAndReportsLoss) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));

    const std::string log = poll_capturing_log();

    EXPECT_NE(log.find("[ERROR] [StateCache] ReadSignals failed for dev1"), std::string::npos) << log;
    ASSERT_EQ(events.size(), 1U);
    EXPECT_FALSE(events[0].reachable);
}

// #950: the failure logged is this read's own, though the provider's shared
// last error already describes another exchange.
TEST_F(StateCacheShutdownTest, AFailedReadLogsItsOwnErrorNotTheLastExchanges) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));
    mock_provider->own_failure = provider::ExchangeError{anolis::values::Status::Unavailable, "dev1 did not answer"};
    ON_CALL(*mock_provider, last_error()).WillByDefault(Return("rlht0/set_mode refused"));

    const std::string log = poll_capturing_log();

    EXPECT_NE(log.find("ReadSignals failed for dev1: dev1 did not answer"), std::string::npos) << log;
    EXPECT_EQ(log.find("rlht0"), std::string::npos) << log;
}

TEST_F(StateCacheShutdownTest, ReadFailureAfterShutdownIsNotAnErrorOrALoss) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE));
    request_shutdown();

    const std::string log = poll_capturing_log();

    EXPECT_EQ(log.find("[ERROR]"), std::string::npos) << log;
    EXPECT_TRUE(events.empty()) << "a read failure during shutdown must not report a device loss";
    auto state = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(state != nullptr);
    EXPECT_FALSE(state->provider_available) << "the failed read still invalidates the cached snapshot";
}

//=============================================================================
// Repeated read failures in the log (#1144)
//
// A device that stays unreachable is polled for as long as it is gone. Its
// first failure, a changed message and its return are logged when they happen;
// the repeats in between are counted into one line a minute. Time is a clock
// the test moves, given to StateCache at construction.
//=============================================================================

namespace {

std::chrono::steady_clock::time_point read_log_now;
std::chrono::steady_clock::time_point test_read_log_clock() { return read_log_now; }

std::vector<std::string> lines_with(const std::string &log, const std::string &text) {
    std::vector<std::string> found;
    std::istringstream in(log);
    for (std::string line; std::getline(in, line);) {
        if (line.find(text) != std::string::npos) {
            found.push_back(line);
        }
    }
    return found;
}

}  // namespace

class StateCacheReadFailureLogTest : public StateCacheShutdownTest {
protected:
    void SetUp() override {
        StateCacheShutdownTest::SetUp();
        read_log_now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        state_cache = std::make_unique<state::StateCache>(*registry, 100, &test_shutting_down, &test_read_log_clock);
        ASSERT_TRUE(state_cache->initialize());
        EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([this] { return provider_up; }));
        EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
            .WillRepeatedly(Invoke([this](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                          anolis::deviceprovider::v1::Status_Code &status) {
                status = mock_provider->own_failure ? anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE
                                                    : anolis::deviceprovider::v1::Status_Code_CODE_OK;
                return !mock_provider->own_failure;
            }));
    }

    // One poll, whose read fails with `message`, or succeeds when it is empty.
    // The clock then moves on, so consecutive polls are `step` apart.
    std::string poll(const std::string &message, std::chrono::milliseconds step = std::chrono::seconds(1)) {
        mock_provider->own_failure.reset();
        if (!message.empty()) {
            mock_provider->own_failure = provider::ExchangeError{anolis::values::Status::Unavailable, message};
        }
        const std::string log = poll_once_capturing_log(*state_cache, *provider_registry);
        read_log_now += step;
        return log;
    }

    bool provider_up = true;
};

TEST_F(StateCacheReadFailureLogTest, AnHourUnreachableLogsALineAMinuteAndTheReturn) {
    std::string log = poll("no ack");
    EXPECT_EQ(lines_with(log, "[ERROR] [StateCache] ReadSignals failed for dev1: no ack").size(), 1U) << log;

    std::string repeats;
    for (int i = 1; i < 60; ++i) {
        repeats += poll("no ack");
    }
    EXPECT_EQ(repeats, "") << "a repeat was logged within the minute";

    for (int i = 60; i < 3600; ++i) {
        log += poll("no ack");
    }
    EXPECT_EQ(lines_with(log, "dev1").size(), 60U) << log;
    // Every summary covers the 60 reads since the line before it.
    EXPECT_EQ(
        lines_with(log,
                   "[ERROR] [StateCache] ReadSignals failed again for sim0/dev1: no ack (latest of 60 failed read(s) "
                   "in the last 60.0 s)")
            .size(),
        59U)
        << log;

    const std::string back = poll("");
    EXPECT_EQ(
        lines_with(back, "[INFO]  [StateCache] sim0/dev1 is read again after 3600.0 s and 3600 failed read(s)").size(),
        1U)
        << back;
    EXPECT_EQ(poll(""), "") << "the return is logged once";
}

TEST_F(StateCacheReadFailureLogTest, ADifferentMessageIsLoggedAtOnce) {
    poll("no ack");
    poll("no ack");
    std::string log = poll("bus timeout");
    EXPECT_EQ(lines_with(log, "[ERROR] [StateCache] ReadSignals failed for dev1: bus timeout").size(), 1U) << log;

    // One not seen for a minute is news again.
    for (int i = 0; i < 90; ++i) {
        poll("bus timeout");
    }
    log = poll("no ack");
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev1: no ack").size(), 1U) << log;

    log = poll("");
    EXPECT_EQ(lines_with(log, "after 94.0 s and 94 failed read(s)").size(), 1U) << log;
}

// A flaky bus fails every other read. A good read in between does not make the
// same failure news, so this logs less than a line for each failed read.
TEST_F(StateCacheReadFailureLogTest, ADeviceThatFailsEveryOtherReadIsLimited) {
    std::string log;
    for (int i = 0; i < 1800; ++i) {
        log += poll("no ack");
        log += poll("");
    }
    const size_t lines = lines_with(log, "dev1").size();
    EXPECT_EQ(lines, 120U) << "1800 reads failed";
    // Only a failure that was logged has a return.
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 1.0 s and 1 failed read(s)").size(), 60U);
    EXPECT_EQ(
        lines_with(log, "failed again for sim0/dev1: no ack (latest of 30 failed read(s) in the last 59.0 s)").size(),
        59U);
}

TEST_F(StateCacheReadFailureLogTest, AFailureAfterAQuietMinuteIsLoggedAtOnce) {
    poll("no ack");
    poll("");
    EXPECT_EQ(poll("no ack"), "") << "the same failure within the minute was logged";
    for (int i = 0; i < 60; ++i) {
        EXPECT_EQ(poll(""), "") << "a return was logged for a failure that was not";
    }
    // The one that was not logged is counted here.
    std::string log = poll("no ack");
    EXPECT_EQ(lines_with(log,
                         "[ERROR] [StateCache] ReadSignals failed for dev1: no ack (latest of 2 failed read(s) in "
                         "the last 62.0 s)")
                  .size(),
              1U)
        << log;
    log = poll("");
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 1.0 s and 1 failed read(s)").size(), 1U) << log;
}

TEST_F(StateCacheReadFailureLogTest, ANewMessageSoonAfterAReturnIsLoggedAtOnce) {
    poll("no ack");
    poll("");
    std::string log = poll("bus timeout");
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev1: bus timeout").size(), 1U) << log;
    log = poll("");
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 1.0 s and 1 failed read(s)").size(), 1U) << log;
}

// An outage that starts as a repeat has no line of its own yet. It gets the
// summary when the minute is up, and its return speaks of it alone. The return
// before it accounted for the reads up to there, so the summary counts from it.
TEST_F(StateCacheReadFailureLogTest, ALongOutageSoonAfterAnotherGetsItsSummaryAndItsOwnReturn) {
    poll("no ack");  // 0 s
    poll("no ack");
    poll("no ack");
    poll("");  // 3 s
    std::string log;
    for (int i = 4; i < 60; ++i) {
        log += poll("no ack");
    }
    EXPECT_EQ(log, "");
    log = poll("no ack");  // 60 s
    EXPECT_EQ(
        lines_with(log, "failed again for sim0/dev1: no ack (latest of 57 failed read(s) in the last 57.0 s)").size(),
        1U)
        << log;
    for (int i = 61; i < 104; ++i) {
        poll("no ack");
    }
    log = poll("");  // 104 s
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 100.0 s and 100 failed read(s)").size(), 1U) << log;
}

// A provider's message can depend on the step that failed, so one outage can
// alternate between two. Each is new once.
TEST_F(StateCacheReadFailureLogTest, AlternatingMessagesAreLoggedOnceEachThenCounted) {
    std::string log;
    for (int i = 0; i < 3600; ++i) {
        log += poll(i % 2 == 0 ? "write failed" : "read timed out");
    }
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev1: write failed").size(), 1U) << log;
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev1: read timed out").size(), 1U) << log;
    EXPECT_LE(lines_with(log, "dev1").size(), 61U) << log;
}

// A message with a value in it is a different one each time. It gets a few
// lines a minute, not one a read.
TEST_F(StateCacheReadFailureLogTest, AMessageThatChangesOnEveryReadIsStillLimited) {
    std::string log;
    for (int i = 0; i < 3600; ++i) {
        log += poll("register reads " + std::to_string(i));
    }
    EXPECT_EQ(lines_with(log, "dev1").size(), 240U) << log;
}

// Polls further apart than the minute: each read is a line, and none claims a
// message is new.
TEST_F(StateCacheReadFailureLogTest, PollsSlowerThanTheLimitStillSummarise) {
    poll("no ack", std::chrono::minutes(2));
    const std::string log = poll("no ack", std::chrono::minutes(2));
    EXPECT_EQ(
        lines_with(log, "failed again for sim0/dev1: no ack (latest of 1 failed read(s) in the last 120.0 s)").size(),
        1U)
        << log;
}

TEST_F(StateCacheReadFailureLogTest, AFailureDuringShutdownIsNotCountedAndHasNoReturn) {
    request_shutdown();
    EXPECT_EQ(poll("provider exited"), "");
    host_shutting_down.store(false);
    EXPECT_EQ(poll(""), "") << "a return was logged for a failure never reported";
}

TEST_F(StateCacheReadFailureLogTest, AHealthyDeviceLogsNoReturn) {
    EXPECT_EQ(poll(""), "");
    EXPECT_EQ(poll(""), "");
}

// A restart rebuilds the device's state. The device has been gone since before
// it, so its return says so, and its repeats stay repeats.
TEST_F(StateCacheReadFailureLogTest, AProviderRestartDoesNotEndTheOutage) {
    poll("no ack");
    provider_up = false;
    poll("no ack");
    provider_up = true;
    state_cache->rebuild_poll_configs("sim0");
    std::string log = poll("no ack");
    EXPECT_EQ(lines_with(log, "ReadSignals").size(), 0U) << log;
    log = poll("");
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 3.0 s and 2 failed read(s)").size(), 1U) << log;
}

// A device dropped by a restart logs nothing while it is away. Lost before it
// went, its return ends that outage; healthy, it comes back as a new device.
TEST_F(StateCacheReadFailureLogTest, ARemovedDeviceThatComesBackEndsOnlyAnOutageThatWasLogged) {
    const auto remove_and_return = [this] {
        registry->commit_provider_devices("sim0", {}, true);
        state_cache->rebuild_poll_configs("sim0");
        EXPECT_EQ(poll(""), "");
        RegisterMockDevice();
        state_cache->rebuild_poll_configs("sim0");
    };
    poll("no ack");
    remove_and_return();
    const std::string log = poll("");
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 2.0 s and 1 failed read(s)").size(), 1U) << log;

    remove_and_return();
    EXPECT_EQ(poll(""), "") << "a return was logged for a device that had not failed";
}

// The log must not end at the return from a blip when a longer outage followed.
TEST_F(StateCacheReadFailureLogTest, AnUnloggedOutageOfTenSecondsLogsItsReturn) {
    poll("no ack");
    poll("");
    for (int i = 0; i < 9; ++i) {
        EXPECT_EQ(poll("no ack"), "");
    }
    EXPECT_EQ(poll(""), "") << "a 9 s outage logged its return";
    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(poll("no ack"), "");
    }
    const std::string log = poll("");
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 10.0 s and 10 failed read(s)").size(), 1U) << log;
}

// Lines in an hour for devices that fail in a pattern: `bad` failed reads, then
// `good` ones. CHANGELOG.md gives some of these.
TEST_F(StateCacheReadFailureLogTest, LinesInAnHour) {
    struct Pattern {
        const char *name;
        int step_s, bad, good;
        bool changing;
        size_t lines;
    };
    for (const Pattern &p : {
             Pattern{"gone", 1, 1, 0, false, 60},
             Pattern{"every other read", 1, 1, 1, false, 120},
             Pattern{"longest outages without a return", 1, 9, 1, false, 120},
             Pattern{"shortest outages with a return", 1, 10, 1, false, 387},
             Pattern{"every other read, 10 s apart", 10, 1, 1, false, 240},
             Pattern{"every other read, 30 s apart", 30, 1, 1, false, 120},
             Pattern{"changing message, every other read", 1, 1, 1, true, 480},
         }) {
        state_cache = std::make_unique<state::StateCache>(*registry, 100, &test_shutting_down, &test_read_log_clock);
        ASSERT_TRUE(state_cache->initialize());
        std::string log;
        int failed = 0;
        for (int i = 0; i < 3600 / p.step_s; ++i) {
            const bool fails = i % (p.bad + p.good) < p.bad;
            failed += fails ? 1 : 0;
            const std::string message = p.changing ? "register reads " + std::to_string(i) : "no ack";
            log += poll(fails ? message : "", std::chrono::seconds(p.step_s));
        }
        EXPECT_EQ(lines_with(log, "dev1").size(), p.lines) << p.name << ", " << failed << " failed reads";
    }
}

// Every failed read is counted by a line, unless it was in an outage under 10 s
// and the device has not failed since the last line. Random outages, checked
// against the reads themselves: a line's count and time must fit the reads it
// speaks of, and a failure line must leave none out.
TEST_F(StateCacheReadFailureLogTest, EveryFailedReadIsAccountedFor) {
    static const std::regex counted(
        R"(ReadSignals failed .*\((?:latest of )?(\d+) failed read\(s\) in the last (\d+)\.0 s\))");
    static const std::regex back(R"(is read again after (\d+)\.0 s and (\d+) failed read\(s\))");
    std::mt19937 rng(1144);
    for (int sequence = 0; sequence < 150; ++sequence) {
        state_cache = std::make_unique<state::StateCache>(*registry, 100, &test_shutting_down, &test_read_log_clock);
        ASSERT_TRUE(state_cache->initialize());
        const unsigned messages = 1 + rng() % 6;
        const int step = std::vector<int>{1, 1, 3, 25, 70}[rng() % 5];
        const unsigned change = 2 + rng() % 40;  // the state changes one poll in `change`
        std::vector<int> failed;                 // when each read failed
        size_t accounted = 0;                    // how many of them, from the first, a line has counted
        int outage_start = -1;
        int last_failure_line = 0;
        bool logged = false;
        for (int i = 0; i < 300; ++i) {
            const int now = i * step;
            const bool fails = rng() % change == 0 ? outage_start < 0 : outage_start >= 0;
            const std::string log =
                poll(fails ? "m" + std::to_string(rng() % messages) : "", std::chrono::seconds(step));
            const std::string where =
                "sequence " + std::to_string(sequence) + " at " + std::to_string(now) + " s: " + log;
            const auto failed_from = [&failed](int from) {
                return static_cast<size_t>(failed.end() - std::lower_bound(failed.begin(), failed.end(), from));
            };
            std::smatch match;
            if (fails) {
                failed.push_back(now);
                if (outage_start < 0) {
                    outage_start = now;
                }
                if (lines_with(log, "ReadSignals failed").empty()) {
                    ASSERT_LT(now - last_failure_line, 60) << where;
                    continue;
                }
                size_t count = 1;
                if (std::regex_search(log, match, counted)) {
                    count = std::stoul(match[1]);
                    ASSERT_EQ(count, failed_from(now - std::stoi(match[2]) + 1)) << where;
                }
                ASSERT_GE(count, failed.size() - accounted) << "failed reads left out, " << where;
                accounted = failed.size();
                last_failure_line = now;
                logged = true;
            } else if (outage_start >= 0) {
                const bool has_return = std::regex_search(log, match, back);
                ASSERT_EQ(has_return, logged || now - outage_start >= 10) << where;
                if (has_return) {
                    ASSERT_EQ(std::stoi(match[1]), now - outage_start) << where;
                    ASSERT_EQ(std::stoul(match[2]), failed_from(outage_start)) << where;
                    if (failed.size() - accounted <= failed_from(outage_start)) {
                        accounted = failed.size();
                    }
                }
                outage_start = -1;
                logged = false;
            } else {
                ASSERT_EQ(log, "") << where;
            }
        }
    }
}

// Each device has its own record: another one's failures, messages and good
// reads change nothing in it.
TEST_F(StateCacheReadFailureLogTest, DevicesDoNotShareARecord) {
    EXPECT_CALL(*mock_provider, list_devices(_)).WillOnce(Invoke([](std::vector<Device> &devices) {
        for (const char *id : {"dev1", "dev2"}) {
            Device device;
            device.set_device_id(id);
            devices.push_back(device);
        }
        return true;
    }));
    EXPECT_CALL(*mock_provider, describe_device(_, _))
        .Times(2)
        .WillRepeatedly(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
            response.mutable_device()->set_device_id(id);
            auto *signal = response.mutable_capabilities()->add_signals();
            signal->set_signal_id("temp");
            signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            signal->set_poll_hint_hz(1.0);
            return true;
        }));
    ASSERT_TRUE(registry->discover_provider("sim0", *mock_provider));
    ASSERT_TRUE(state_cache->initialize());
    bool dev2_fails = false;
    EXPECT_CALL(*mock_provider, read_signals("dev2", _, _, _))
        .WillRepeatedly(
            Invoke([&dev2_fails](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                 anolis::deviceprovider::v1::Status_Code &) { return !dev2_fails; }));

    std::string log = poll("no ack") + poll("no ack");  // 0 s and 1 s, dev2 well
    EXPECT_EQ(lines_with(log, "[StateCache]").size(), 1U) << log;
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev1: no ack").size(), 1U) << log;

    dev2_fails = true;
    log = poll("no ack");  // 2 s
    EXPECT_EQ(lines_with(log, "[StateCache]").size(), 1U) << log;
    EXPECT_EQ(lines_with(log, "ReadSignals failed for dev2: no ack").size(), 1U) << log;

    dev2_fails = false;
    log = poll("no ack");  // 3 s
    EXPECT_EQ(lines_with(log, "[StateCache]").size(), 1U) << log;
    EXPECT_EQ(lines_with(log, "sim0/dev2 is read again after 1.0 s and 1 failed read(s)").size(), 1U) << log;
    log = poll("");  // 4 s
    EXPECT_EQ(lines_with(log, "[StateCache]").size(), 1U) << log;
    EXPECT_EQ(lines_with(log, "sim0/dev1 is read again after 4.0 s and 4 failed read(s)").size(), 1U) << log;
}

// The poll loop and a read after a call count into one record.
TEST_F(StateCacheReadFailureLogTest, ReadsOnTwoThreadsShareTheLimit) {
    mock_provider->own_failure = provider::ExchangeError{anolis::values::Status::Unavailable, "no ack"};
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    std::thread after_call([this] {
        for (int i = 0; i < 500; ++i) {
            state_cache->poll_device_now("sim0/dev1", *provider_registry);
        }
    });
    for (int i = 0; i < 500; ++i) {
        state_cache->poll_once(*provider_registry);
    }
    after_call.join();
    std::cerr.rdbuf(old);
    EXPECT_EQ(lines_with(captured.str(), "ReadSignals").size(), 1U) << captured.str();

    const std::string log = poll("");
    EXPECT_EQ(lines_with(log, "and 1000 failed read(s)").size(), 1U) << log;
}

//=============================================================================
// device_availability events (#300)
//
// The event mirrors provider_available: one `available: false` on the first
// loss from either path (a failed read, or the provider found unavailable or
// missing by the poll loop, which is what a supervised restart looks like),
// one `available: true` on the first successful read after it. Nothing on
// the first poll, nothing per repeated failure, and no loss event once
// shutdown is requested -- so never a `true` without a `false` before it.
//=============================================================================

class StateCacheAvailabilityEventTest : public StateCacheShutdownTest {
protected:
    void SetUp() override {
        StateCacheShutdownTest::SetUp();
        emitter = std::make_shared<events::EventEmitter>(100, 4);
        subscription = emitter->subscribe();
        ASSERT_TRUE(subscription != nullptr);
        state_cache->set_event_emitter(emitter);
    }

    // Every device_availability event emitted so far, in order.
    std::vector<events::DeviceAvailabilityEvent> availability() {
        while (auto event = subscription->try_pop()) {
            all_events.push_back(*event);
            if (const auto *a = std::get_if<events::DeviceAvailabilityEvent>(&*event)) {
                seen.push_back(*a);
            }
        }
        return seen;
    }

    // Every device_removed event emitted so far, in order.
    std::vector<events::DeviceRemovedEvent> removed() {
        availability();
        std::vector<events::DeviceRemovedEvent> out;
        for (const auto &event : all_events) {
            if (const auto *r = std::get_if<events::DeviceRemovedEvent>(&event)) {
                out.push_back(*r);
            }
        }
        return out;
    }

    std::shared_ptr<events::EventEmitter> emitter;
    std::unique_ptr<events::Subscription> subscription;
    std::vector<events::DeviceAvailabilityEvent> seen;
    std::vector<events::Event> all_events;  // every event, in emission order
};

// A subscriber learns the device is back before it sees the values of the
// read that brought it back, so a value never arrives for a device the
// subscriber still believes is unavailable.
TEST_F(StateCacheAvailabilityEventTest, RecoveryPrecedesTheReadsStateUpdate) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read());

    poll();
    poll();
    availability();

    ASSERT_EQ(all_events.size(), 3U);
    const auto *loss = std::get_if<events::DeviceAvailabilityEvent>(&all_events[0]);
    const auto *recovery = std::get_if<events::DeviceAvailabilityEvent>(&all_events[1]);
    const auto *value = std::get_if<events::StateUpdateEvent>(&all_events[2]);
    ASSERT_TRUE(loss != nullptr && !loss->available);
    ASSERT_TRUE(recovery != nullptr) << "available:true must come before the read's state_update";
    EXPECT_TRUE(recovery->available);
    ASSERT_TRUE(value != nullptr);
    EXPECT_EQ(value->signal_id, "temp");
}

// A quality change has no event of its own (#564): a subscriber learns of it
// from a state_update, also when the value stays the same.
TEST_F(StateCacheAvailabilityEventTest, QualityChangeWithTheSameValueSendsAStateUpdate) {
    using anolis::deviceprovider::v1::SignalValue_Quality;
    const auto read = [](SignalValue_Quality quality) {
        return Invoke([quality](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                                anolis::deviceprovider::v1::Status_Code &status) {
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_type(anolis::deviceprovider::v1::ValueType::VALUE_TYPE_DOUBLE);
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(quality);
            status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
            return true;
        });
    };
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(read(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK))
        .WillOnce(read(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK))
        .WillOnce(read(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_STALE))
        .WillOnce(read(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK));

    for (int i = 0; i < 4; ++i) {
        poll();
    }
    availability();

    std::vector<events::Quality> qualities;
    for (const auto &event : all_events) {
        const auto *update = std::get_if<events::StateUpdateEvent>(&event);
        ASSERT_TRUE(update != nullptr);
        EXPECT_EQ(std::get<double>(update->value), 25.5);
        qualities.push_back(update->quality);
    }
    EXPECT_EQ(qualities,
              (std::vector<events::Quality>{events::Quality::OK, events::Quality::STALE, events::Quality::OK}));
}

TEST_F(StateCacheAvailabilityEventTest, FailedReadEmitsOneLossAndOneRecovery) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read())
        .WillOnce(good_read());

    for (int i = 0; i < 5; ++i) {
        poll();
    }

    const auto events_seen = availability();
    ASSERT_EQ(events_seen.size(), 2U);
    EXPECT_EQ(events_seen[0].provider_id, "sim0");
    EXPECT_EQ(events_seen[0].device_id, "dev1");
    EXPECT_FALSE(events_seen[0].available);
    EXPECT_GT(events_seen[0].timestamp_ms, 0);
    EXPECT_EQ(events_seen[1].device_id, "dev1");
    EXPECT_TRUE(events_seen[1].available);
}

TEST_F(StateCacheAvailabilityEventTest, NoEventWhileHealthy) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).Times(3).WillRepeatedly(good_read());

    for (int i = 0; i < 3; ++i) {
        poll();
    }

    EXPECT_TRUE(availability().empty()) << "the first successful poll is not a recovery";
}

// A crashed provider's handle stays registered and reports unavailable until
// the supervisor replaces it. That path never reads, so the loss must come
// from mark_provider_devices_unavailable, or the restart's recovery event
// would arrive with no loss before it.
TEST_F(StateCacheAvailabilityEventTest, SupervisedRestartEmitsLossThenRecovery) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read()).WillOnce(good_read());

    poll();
    ASSERT_TRUE(availability().empty());

    available = false;
    for (int i = 0; i < 3; ++i) {
        poll();
    }
    auto events_seen = availability();
    ASSERT_EQ(events_seen.size(), 1U) << "one loss for the outage, not one per poll";
    EXPECT_EQ(events_seen[0].device_id, "dev1");
    EXPECT_FALSE(events_seen[0].available);

    available = true;
    rebuild();
    poll();

    events_seen = availability();
    ASSERT_EQ(events_seen.size(), 2U);
    EXPECT_TRUE(events_seen[1].available);
}

TEST_F(StateCacheAvailabilityEventTest, MissingProviderEmitsLoss) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());
    poll();

    ASSERT_TRUE(provider_registry->remove_provider("sim0"));
    poll();
    poll();

    const auto events_seen = availability();
    ASSERT_EQ(events_seen.size(), 1U);
    EXPECT_FALSE(events_seen[0].available);
}

// An out-of-band read failure is provider loss: no loss recorded, but the device
// is unavailable all the same, and the event follows provider_available.
TEST_F(StateCacheAvailabilityEventTest, OutOfBandReadFailureEmitsLoss) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([&available](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                      anolis::deviceprovider::v1::Status_Code &status) {
            available = false;
            status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
            return false;
        }));

    poll();
    poll();

    const auto events_seen = availability();
    ASSERT_EQ(events_seen.size(), 1U);
    EXPECT_FALSE(events_seen[0].available);
    EXPECT_TRUE(events.empty()) << "provider loss still records no device loss";
}

TEST_F(StateCacheAvailabilityEventTest, NoLossEventAfterShutdownAndNoLoneRecovery) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read());
    request_shutdown();

    poll_capturing_log();
    ASSERT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);
    poll();

    EXPECT_TRUE(availability().empty()) << "no loss after shutdown, so no recovery to report either";
}

TEST_F(StateCacheAvailabilityEventTest, NoLossEventWhenProviderGoesDownDuringShutdown) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());
    poll();
    request_shutdown();

    ASSERT_TRUE(provider_registry->remove_provider("sim0"));
    poll();

    EXPECT_TRUE(availability().empty());
}

// #350, #801: a restart that marks its provider lost during shutdown reports no
// device going unavailable, as the poll loop would not.
TEST_F(StateCacheAvailabilityEventTest, NoUnavailableEventWhenTheProviderIsMarkedLostDuringShutdown) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());
    poll();
    request_shutdown();

    mark_provider_lost();

    ASSERT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);
    EXPECT_TRUE(availability().empty());
}

// #350, #801: a device dropped from the inventory during shutdown, while its
// provider was lost, is the shutdown and not a board gone dark: no transport
// loss edge.
TEST_F(StateCacheAvailabilityEventTest, NoLossEdgeForADeviceDroppedDuringShutdown) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());
    poll();
    mark_provider_lost();
    request_shutdown();

    registry->commit_provider_devices("sim0", {}, true);
    rebuild();

    ASSERT_TRUE(state_cache->get_device_state("sim0/dev1") == nullptr);
    EXPECT_FALSE(latched()) << "a device dropped during shutdown is not a transport loss";
}

//=============================================================================
// device_removed events (#402)
//
// A supervised restart can republish an inventory without a device. The
// rebuild drops that device's state, and a subscriber that last saw
// `available: false` for it would otherwise be left holding a device that no
// longer exists, since no `available: true` can ever follow.
//=============================================================================

TEST_F(StateCacheAvailabilityEventTest, DeviceRemovedWhileUnavailableEmitsDeviceRemoved) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillRepeatedly(good_read());

    state_cache->poll_once(*provider_registry);
    available = false;
    state_cache->poll_once(*provider_registry);
    available = true;
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);
    state_cache->poll_once(*provider_registry);

    const auto removals = removed();
    ASSERT_EQ(all_events.size(), 3U) << "state_update, the loss, then the removal and nothing after it";
    ASSERT_TRUE(std::holds_alternative<events::StateUpdateEvent>(all_events[0]));
    const auto *loss = std::get_if<events::DeviceAvailabilityEvent>(&all_events[1]);
    ASSERT_TRUE(loss != nullptr && !loss->available);
    ASSERT_EQ(removals.size(), 1U);
    ASSERT_TRUE(std::holds_alternative<events::DeviceRemovedEvent>(all_events[2]));
    EXPECT_EQ(removals[0].provider_id, "sim0");
    EXPECT_EQ(removals[0].device_id, "dev1");
    EXPECT_GT(removals[0].timestamp_ms, 0);
    EXPECT_TRUE(state_cache->get_device_state("sim0/dev1") == nullptr);
}

TEST_F(StateCacheAvailabilityEventTest, DeviceRemovedWhileAvailableEmitsDeviceRemoved) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillOnce(good_read());

    state_cache->poll_once(*provider_registry);
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);

    const auto removals = removed();
    EXPECT_TRUE(seen.empty()) << "an available device that goes away sends no availability edge";
    ASSERT_EQ(removals.size(), 1U);
    EXPECT_EQ(removals[0].provider_id, "sim0");
    EXPECT_EQ(removals[0].device_id, "dev1");
    EXPECT_TRUE(state_cache->get_device_state("sim0/dev1") == nullptr);
}

TEST_F(StateCacheAvailabilityEventTest, RebuildThatKeepsTheDeviceEmitsNoRemoval) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _)).WillRepeatedly(good_read());

    state_cache->poll_once(*provider_registry);
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);

    EXPECT_TRUE(removed().empty()) << "a device the restart republished was not removed";
    EXPECT_TRUE(state_cache->get_device_state("sim0/dev1") != nullptr);
}

// The poll thread and a control call's post-call refresh (poll_device_now)
// can read the same device at once. The availability edges must reach
// subscribers in the order the cache made them, or a subscriber is left
// believing the opposite of what the cache says.
namespace {
thread_local bool t_fail_reads = false;
}  // namespace

class StateCacheAvailabilityOrderTest : public StateCacheTest {
protected:
    void SetUp() override {
        StateCacheTest::SetUp();
        RegisterMockDevice();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        ASSERT_TRUE(state_cache->initialize());
        emitter = std::make_shared<events::EventEmitter>(100, 4);
        subscription = emitter->subscribe(events::EventFilter::all(), 100000);
        ASSERT_TRUE(subscription != nullptr);
        state_cache->set_event_emitter(emitter);
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("read failed"));
    }

    std::shared_ptr<events::EventEmitter> emitter;
    std::unique_ptr<events::Subscription> subscription;
};

TEST_F(StateCacheAvailabilityOrderTest, EdgesStayOrderedAcrossThreads) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillRepeatedly(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &response,
                                  anolis::deviceprovider::v1::Status_Code &status) {
            if (t_fail_reads) {
                status = anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;
                return false;
            }
            auto *v = response.add_values();
            v->set_signal_id("temp");
            v->mutable_value()->set_double_value(25.5);
            v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
            status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
            return true;
        }));

    constexpr int kIterations = 2000;
    std::ostringstream discarded;  // one ERROR line per failed read
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    std::thread failing([this] {
        t_fail_reads = true;
        for (int i = 0; i < kIterations; ++i) {
            state_cache->poll_device_now("sim0/dev1", *provider_registry);
        }
    });
    std::thread succeeding([this] {
        for (int i = 0; i < kIterations; ++i) {
            state_cache->poll_device_now("sim0/dev1", *provider_registry);
        }
    });
    failing.join();
    succeeding.join();
    std::cerr.rdbuf(old);

    std::vector<bool> edges;
    while (auto event = subscription->try_pop()) {
        if (const auto *a = std::get_if<events::DeviceAvailabilityEvent>(&*event)) {
            edges.push_back(a->available);
        }
    }
    ASSERT_EQ(subscription->dropped_count(), 0U);
    ASSERT_FALSE(edges.empty()) << "the two threads never interleaved";

    // Alternating from false: the first index that breaks it, or -1.
    long first_bad = -1;
    for (size_t i = 0; i < edges.size(); ++i) {
        if (edges[i] != (i % 2 == 1)) {
            first_bad = static_cast<long>(i);
            break;
        }
    }
    EXPECT_EQ(first_bad, -1) << "out-of-order availability edge among " << edges.size();
    EXPECT_EQ(edges.back(), state_cache->get_device_state("sim0/dev1")->provider_available)
        << "the last edge a subscriber saw contradicts the cache";
}

//=============================================================================
// Device loss across threads and restarts (#403, #424, #801)
//
// The cache tells the device-loss book what each read found under its own
// lock, so a device's inputs reach the book in the order they were decided,
// whichever thread read it (#1165). Until then they were edges delivered
// outside the lock, and could arrive out of order (#403, #1164).
//=============================================================================

class StateCacheLossTest : public StateCacheTest {
protected:
    void SetUp() override {
        StateCacheTest::SetUp();
        RegisterMockDevice();
        state_cache = std::make_unique<state::StateCache>(*registry, 100);
        ASSERT_TRUE(state_cache->initialize());
        EXPECT_CALL(*mock_provider, last_error()).WillRepeatedly(Return("read failed"));
        EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
            .WillRepeatedly(Invoke([](const std::string &, const std::vector<std::string> &,
                                      ReadSignalsResponse &response, anolis::deviceprovider::v1::Status_Code &status) {
                if (t_fail_reads) {
                    status = anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;
                    return false;
                }
                auto *v = response.add_values();
                v->set_signal_id("temp");
                v->mutable_value()->set_double_value(25.5);
                v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
                status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
                return true;
            }));
    }

    bool latched() const { return state_cache->device_loss_book().is_latched("sim0/dev1"); }

    // Re-asserts asked for so far: each taken as the host thread takes it.
    int reasserts() {
        while (const auto handle = state_cache->device_loss_book().take_due()) {
            state_cache->device_loss_book().finished(*handle);
            ++reasserts_;
        }
        return reasserts_;
    }

    void fail_one_poll() {
        std::ostringstream discarded;  // the failed read logs an ERROR line
        std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
        t_fail_reads = true;
        state_cache->poll_once(*provider_registry);
        t_fail_reads = false;
        std::cerr.rdbuf(old);
    }

private:
    int reasserts_ = 0;
};

// A loss latches and the return asks for the safe-state re-issue.
TEST_F(StateCacheLossTest, ALossLatchesAndItsReturnReasserts) {
    std::ostringstream discarded;
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    t_fail_reads = true;
    state_cache->poll_device_now("sim0/dev1", *provider_registry);
    t_fail_reads = false;
    std::cerr.rdbuf(old);
    EXPECT_TRUE(latched());

    state_cache->poll_device_now("sim0/dev1", *provider_registry);
    EXPECT_TRUE(latched()) << "a return does not re-arm; only MANUAL -> AUTO does";
    EXPECT_EQ(reasserts(), 1);
}

// #424: a device latched after a transport loss, removed by a provider restart
// that republishes a smaller inventory, then registered again under the same
// id. Its first good read after it returns is a return, and its safe state is
// re-asserted. While it is gone it stays latched (decided on #424): a device
// that comes back from a loss is not commandable by automation until
// MANUAL -> AUTO re-arms it.
TEST_F(StateCacheLossTest, DeviceRemovedWhileLatchedReturnsWithAReturn) {
    state_cache->poll_once(*provider_registry);  // 1. a good read
    fail_one_poll();                             // 2. a transport loss
    ASSERT_TRUE(latched());

    registry->commit_provider_devices("sim0", {}, true);  // 3. the restart drops it
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);
    ASSERT_TRUE(state_cache->get_device_state("sim0/dev1") == nullptr);
    EXPECT_TRUE(latched()) << "the latch keeps a device removed while lost";

    RegisterMockDevice();  // 4. it returns under the same id
    state_cache->rebuild_poll_configs("sim0");
    const auto returned = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(returned != nullptr);
    EXPECT_FALSE(returned->provider_available) << "a returned device has not been read since its loss";

    state_cache->poll_once(*provider_registry);  // 5. and 6. two good reads
    state_cache->poll_once(*provider_registry);

    EXPECT_EQ(reasserts(), 1) << "the first good read after the return re-asserts safe state, once";
    EXPECT_TRUE(latched()) << "a return does not re-arm; only MANUAL -> AUTO does";
    EXPECT_EQ(state_cache->device_loss_book().rearm(), std::vector<std::string>{"sim0/dev1"});
}

// #801: a board that goes dark with its provider. Provider loss latches nothing
// (#301), and the restarted provider, probing the still-dark bus, no longer
// lists the device, so no later read can report a loss either. Dropped from
// the inventory while unavailable, the device takes a transport loss then: it
// latches, and its return after it is registered again re-asserts safe state,
// as in #424.
TEST_F(StateCacheLossTest, DeviceDroppedByARestartWhileItsProviderWasLostLatches) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    std::vector<std::string> engaged;
    state_cache->set_latch_engaged_sink([&engaged](const std::string &handle) { engaged.push_back(handle); });

    state_cache->poll_once(*provider_registry);  // 1. a good read
    available = false;                           // 2. the provider dies
    state_cache->poll_once(*provider_registry);
    ASSERT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);
    ASSERT_FALSE(latched()) << "provider loss alone does not latch (#301)";

    available = true;  // 3. the restarted provider lists no devices
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    ASSERT_TRUE(state_cache->get_device_state("sim0/dev1") == nullptr);
    EXPECT_TRUE(latched()) << "a device dropped while unavailable latches";
    EXPECT_EQ(engaged, std::vector<std::string>{"sim0/dev1"}) << "the host is told, to log it";

    RegisterMockDevice();  // 4. it returns under the same id
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);
    state_cache->poll_once(*provider_registry);

    EXPECT_EQ(reasserts(), 1) << "its first good read is a return, re-asserting safe state once";
    EXPECT_TRUE(latched()) << "a return does not re-arm; only MANUAL -> AUTO does";
}

// #801: a restart can finish before the poll loop has seen its provider gone,
// leaving the device's state "available". Runtime::restart_provider marks the
// provider lost before the rebuild, as the poll loop would have, so the drop
// still latches.
TEST_F(StateCacheLossTest, RestartFasterThanThePollLoopStillLatchesADroppedDevice) {
    state_cache->poll_once(*provider_registry);  // a good read; no poll sees the provider die
    ASSERT_TRUE(state_cache->get_device_state("sim0/dev1")->provider_available);

    state_cache->mark_provider_lost("sim0");
    ASSERT_FALSE(state_cache->get_device_state("sim0/dev1")->provider_available);
    ASSERT_FALSE(latched()) << "provider loss alone does not latch (#301)";

    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    EXPECT_TRUE(latched());
}

// #801: the loss recorded for a dropped device is a transport loss, so a device
// that returns still dark is the same outage and reports no second loss
// (#764).
TEST_F(StateCacheLossTest, DeviceDroppedThenReturnedStillDarkReportsNoSecondLoss) {
    bool available = true;
    EXPECT_CALL(*mock_provider, is_available()).WillRepeatedly(Invoke([&available] { return available; }));
    int engaged = 0;
    state_cache->set_latch_engaged_sink([&engaged](const std::string &) { ++engaged; });

    state_cache->poll_once(*provider_registry);
    available = false;
    state_cache->poll_once(*provider_registry);
    available = true;
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    ASSERT_EQ(engaged, 1);

    RegisterMockDevice();
    state_cache->rebuild_poll_configs("sim0");
    const auto kept = state_cache->device_loss_book().reach("sim0/dev1");
    ASSERT_TRUE(kept.has_value());
    EXPECT_TRUE(kept->loss_reported && kept->loss_transport) << "the restart's transport loss is kept";
    fail_one_poll();

    EXPECT_EQ(engaged, 1) << "the same outage latched a second time";
    EXPECT_EQ(reasserts(), 0);
}

// #801: an in-band loss that does not latch (INTERNAL: the device answered, but
// badly) that ends with a restart dropping the device worsens to a transport
// loss, as a later UNAVAILABLE read would (#764).
TEST_F(StateCacheLossTest, DeviceDroppedAfterANonTransportLossLatches) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(Invoke([](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                            anolis::deviceprovider::v1::Status_Code &status) {
            status = anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
            return false;
        }));

    std::ostringstream discarded;  // the failed read logs an ERROR line
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    state_cache->poll_once(*provider_registry);
    std::cerr.rdbuf(old);
    ASSERT_FALSE(latched()) << "INTERNAL does not latch";

    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    EXPECT_TRUE(latched());
}

// A device removed while reachable and registered again comes back as new: no
// loss is on record, so its first read is not a return.
TEST_F(StateCacheLossTest, DeviceRemovedWhileReachableReturnsAsNew) {
    state_cache->poll_once(*provider_registry);
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    RegisterMockDevice();
    state_cache->rebuild_poll_configs("sim0");
    const auto returned = state_cache->get_device_state("sim0/dev1");
    ASSERT_TRUE(returned != nullptr);
    EXPECT_TRUE(returned->provider_available);
    state_cache->poll_once(*provider_registry);

    EXPECT_FALSE(latched());
    EXPECT_EQ(reasserts(), 0);
}

// The loss kept for a device removed while lost is used once. After it returns
// and is read, a later removal while reachable leaves nothing behind, so the
// next return is not a second return.
TEST_F(StateCacheLossTest, AKeptLossIsUsedOnce) {
    fail_one_poll();
    registry->commit_provider_devices("sim0", {}, true);
    state_cache->rebuild_poll_configs("sim0");
    RegisterMockDevice();
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);
    ASSERT_EQ(reasserts(), 1);

    registry->commit_provider_devices("sim0", {}, true);  // removed again, reachable this time
    state_cache->rebuild_poll_configs("sim0");
    RegisterMockDevice();
    state_cache->rebuild_poll_configs("sim0");
    state_cache->poll_once(*provider_registry);
    EXPECT_EQ(reasserts(), 1) << "a stale kept loss made a second return";
}

// #1164: a transport loss, a return, and a loss the device answered. Until
// #1165 these reached the latch as edges delivered outside the cache's lock,
// and in three of the orders two threads could deliver them in, nothing asked
// for a re-assert and a re-arm then released the device. Now the book is told
// them in the order they were decided: the return re-asserts the device's
// safe state, and only then can a re-arm release it.
TEST_F(StateCacheLossTest, ADeviceThatCameBackIsReassertedWhenALossItAnsweredFollows) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(good_read())
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL));
    std::ostringstream discarded;  // the failed reads log ERROR lines
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    for (int i = 0; i < 3; ++i) {
        state_cache->poll_device_now("sim0/dev1", *provider_registry);
    }
    std::cerr.rdbuf(old);

    EXPECT_TRUE(latched());
    EXPECT_EQ(reasserts(), 1) << "the device came back and its safe state was not re-asserted";
    EXPECT_EQ(state_cache->device_loss_book().rearm(), std::vector<std::string>{"sim0/dev1"})
        << "its newest loss was answered, so a re-arm releases it";
}

// The same reads with the answered loss decided before the return: it falls in
// the outage the transport loss opened, and the return re-asserts.
TEST_F(StateCacheLossTest, ADeviceThatCameBackIsReassertedWhenALossItAnsweredCameFirst) {
    EXPECT_CALL(*mock_provider, read_signals("dev1", _, _, _))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE))
        .WillOnce(failed_read(anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL))
        .WillOnce(good_read());
    std::ostringstream discarded;
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    for (int i = 0; i < 3; ++i) {
        state_cache->poll_device_now("sim0/dev1", *provider_registry);
    }
    std::cerr.rdbuf(old);

    EXPECT_TRUE(latched());
    EXPECT_EQ(reasserts(), 1);
    EXPECT_EQ(state_cache->device_loss_book().rearm(), std::vector<std::string>{"sim0/dev1"});
}

// Two threads read the same device at once, one failing and one succeeding.
// The book sees one sequence, the order the cache decided the reads in: a
// transport loss latched the device, and if its newest read was good, that
// read was a return of a latched device, so its re-assert is due. With
// out-of-order edges a late loss could leave such a device with nothing due
// (#1164).
TEST_F(StateCacheLossTest, ReadsOnTwoThreadsReachTheBookInOneSequence) {
    constexpr int kIterations = 5000;
    std::ostringstream discarded;  // one ERROR line per failed read
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    std::thread failing([this] {
        t_fail_reads = true;
        for (int i = 0; i < kIterations; ++i) {
            state_cache->poll_device_now("sim0/dev1", *provider_registry);
        }
    });
    std::thread succeeding([this] {
        for (int i = 0; i < kIterations; ++i) {
            state_cache->poll_device_now("sim0/dev1", *provider_registry);
        }
    });
    failing.join();
    succeeding.join();
    std::cerr.rdbuf(old);

    const auto reach = state_cache->device_loss_book().reach("sim0/dev1");
    ASSERT_TRUE(reach.has_value());
    EXPECT_TRUE(latched());
    EXPECT_EQ(reach->available, !reach->loss_reported) << "available exactly when no loss is open";
    if (reach->available) {
        EXPECT_GT(reasserts(), 0) << "back and latched, with no re-assert asked for";
    }
}

// One provider busy past the poll interval must not hold up another's polls
// (#831). With one polling thread for every provider, a provider waiting out a
// slow call stretched the gap between two reads of every other provider to the
// whole slow poll, long enough on a rig to trip a board's command watchdog.
TEST(StateCachePollingTest, SlowProviderDoesNotDelayAnotherProvidersPolls) {
    using Clock = std::chrono::steady_clock;
    constexpr int kIntervalMs = 100;
    constexpr auto kSlowRead = std::chrono::milliseconds(600);

    registry::DeviceRegistry registry;
    registry::ProviderRegistry providers{registry};
    auto add_provider = [&](const std::string &provider_id, const std::string &device_id) {
        auto provider = std::make_shared<NiceMock<MockProviderHandle>>();
        provider->_id = provider_id;
        ON_CALL(*provider, is_available()).WillByDefault(Return(true));
        ON_CALL(*provider, list_devices(_)).WillByDefault(Invoke([device_id](std::vector<Device> &devices) {
            Device device;
            device.set_device_id(device_id);
            devices.push_back(device);
            return true;
        }));
        ON_CALL(*provider, describe_device(device_id, _))
            .WillByDefault(Invoke([device_id](const std::string &, DescribeDeviceResponse &response) {
                response.mutable_device()->set_device_id(device_id);
                auto *signal = response.mutable_capabilities()->add_signals();
                signal->set_signal_id("v");
                signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                signal->set_poll_hint_hz(1.0);
                return true;
            }));
        providers.add_provider(provider_id, provider);
        registry.discover_provider(provider_id, *provider);
        return provider;
    };
    auto slow = add_provider("slow0", "a");
    auto fast = add_provider("fast0", "b");

    ON_CALL(*slow, read_signals(_, _, _, _))
        .WillByDefault(Invoke([kSlowRead](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                          anolis::deviceprovider::v1::Status_Code &) {
            std::this_thread::sleep_for(kSlowRead);
            return true;
        }));
    std::mutex reads_mutex;
    std::vector<Clock::time_point> fast_reads;
    ON_CALL(*fast, read_signals(_, _, _, _))
        .WillByDefault(Invoke([&](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                  anolis::deviceprovider::v1::Status_Code &) {
            std::lock_guard<std::mutex> lock(reads_mutex);
            fast_reads.push_back(Clock::now());
            return true;
        }));

    state::StateCache cache(registry, kIntervalMs);
    ASSERT_TRUE(cache.initialize());
    std::ostringstream discarded;  // "took longer than interval" for slow0
    std::streambuf *old = std::cerr.rdbuf(discarded.rdbuf());
    cache.start_polling(providers);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    cache.stop_polling();
    std::cerr.rdbuf(old);

    std::lock_guard<std::mutex> lock(reads_mutex);
    ASSERT_GE(fast_reads.size(), 2U);
    EXPECT_GE(fast_reads.size(), 5U);
    auto widest = Clock::duration::zero();
    for (size_t i = 1; i < fast_reads.size(); ++i) {
        widest = std::max(widest, fast_reads[i] - fast_reads[i - 1]);
    }
    // Three intervals of slack for a loaded CI host; the slow read is six.
    EXPECT_LT(widest, std::chrono::milliseconds(3 * kIntervalMs))
        << "widest gap between fast0's reads: " << std::chrono::duration_cast<std::chrono::milliseconds>(widest).count()
        << " ms over " << fast_reads.size() << " reads";
}

// Stopping does not wait for the rest of the interval (#1168): with a long one,
// the runtime could outlast its service's stop timeout.
class StateCacheStopTest : public ::testing::Test {
protected:
    using Clock = std::chrono::steady_clock;
    static constexpr int kIntervalMs = 20000;

    void SetUp() override {
        provider_->_id = "rig0";
        ON_CALL(*provider_, is_available()).WillByDefault(Return(true));
        ON_CALL(*provider_, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
            Device device;
            device.set_device_id("d");
            devices.push_back(device);
            return true;
        }));
        ON_CALL(*provider_, describe_device("d", _))
            .WillByDefault(Invoke([](const std::string &, DescribeDeviceResponse &response) {
                response.mutable_device()->set_device_id("d");
                auto *signal = response.mutable_capabilities()->add_signals();
                signal->set_signal_id("v");
                signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                signal->set_poll_hint_hz(1.0);
                return true;
            }));
        ON_CALL(*provider_, read_signals(_, _, _, _))
            .WillByDefault(Invoke([this](const std::string &, const std::vector<std::string> &, ReadSignalsResponse &,
                                         anolis::deviceprovider::v1::Status_Code &) {
                ++reads_;
                return true;
            }));
        providers_.add_provider("rig0", provider_);
        registry_.discover_provider("rig0", *provider_);
        cache_ = std::make_unique<state::StateCache>(registry_, kIntervalMs);
        ASSERT_TRUE(cache_->initialize());
    }

    // Starts polling and waits for the first read.
    void start_and_poll_once() {
        const int before = reads_;
        cache_->start_polling(providers_);
        const auto give_up = Clock::now() + std::chrono::seconds(10);
        while (reads_ == before && Clock::now() < give_up) {
            std::this_thread::yield();
        }
        ASSERT_EQ(reads_, before + 1);
    }

    std::chrono::milliseconds stop_takes() {
        const auto stop = Clock::now();
        cache_->stop_polling();
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop);
    }

    registry::DeviceRegistry registry_;
    registry::ProviderRegistry providers_{registry_};
    std::shared_ptr<NiceMock<MockProviderHandle>> provider_ = std::make_shared<NiceMock<MockProviderHandle>>();
    std::atomic<int> reads_{0};
    std::unique_ptr<state::StateCache> cache_;
};

TEST_F(StateCacheStopTest, StopDoesNotWaitOutTheInterval) {
    start_and_poll_once();
    // Long enough for the thread to be waiting for its next poll.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    EXPECT_LT(stop_takes(), std::chrono::milliseconds(kIntervalMs / 4));
    // The wait lasted until the stop, which starts no further poll.
    EXPECT_EQ(reads_, 1);
}

// A stop that comes just as the thread begins to wait is not missed.
TEST_F(StateCacheStopTest, AStopAsTheWaitBeginsIsNotMissed) {
    for (int round = 0; round < 1000; ++round) {
        start_and_poll_once();
        ASSERT_LT(stop_takes(), std::chrono::milliseconds(kIntervalMs / 4)) << "round " << round;
    }
}

// A device whose successful reads are further apart than its provider's gap
// limit is named, with the gap, so the trip it risks is not a surprise (#831).
// One under its limit, with no limit set, or whose reads fail in between (a
// dark bus, not a slow poll) is not.
TEST(StateCachePollingTest, WarnsWhenAProviderGoesPastItsPollGapLimit) {
    constexpr int kIntervalMs = 50;

    registry::DeviceRegistry registry;
    registry::ProviderRegistry providers{registry};
    std::vector<std::shared_ptr<NiceMock<MockProviderHandle>>> keep;
    auto add_provider = [&](const std::string &provider_id, std::chrono::milliseconds read_time) {
        auto provider = std::make_shared<NiceMock<MockProviderHandle>>();
        provider->_id = provider_id;
        ON_CALL(*provider, is_available()).WillByDefault(Return(true));
        ON_CALL(*provider, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
            Device device;
            device.set_device_id("d");
            devices.push_back(device);
            return true;
        }));
        ON_CALL(*provider, describe_device("d", _))
            .WillByDefault(Invoke([](const std::string &, DescribeDeviceResponse &response) {
                response.mutable_device()->set_device_id("d");
                auto *signal = response.mutable_capabilities()->add_signals();
                signal->set_signal_id("v");
                signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                signal->set_poll_hint_hz(1.0);
                return true;
            }));
        auto reads = std::make_shared<int>(0);
        ON_CALL(*provider, read_signals(_, _, _, _))
            .WillByDefault(Invoke([read_time, reads, provider_id](const std::string &, const std::vector<std::string> &,
                                                                  ReadSignalsResponse &,
                                                                  anolis::deviceprovider::v1::Status_Code &) {
                std::this_thread::sleep_for(read_time);
                // flaky0 fails every other read.
                return provider_id != "flaky0" || (++*reads % 2) == 0;
            }));
        providers.add_provider(provider_id, provider);
        registry.discover_provider(provider_id, *provider);
        keep.push_back(provider);
    };
    add_provider("late0", std::chrono::milliseconds(250));
    add_provider("ontime0", std::chrono::milliseconds(0));
    add_provider("unlimited0", std::chrono::milliseconds(250));
    add_provider("flaky0", std::chrono::milliseconds(100));

    state::StateCache cache(registry, kIntervalMs);
    ASSERT_TRUE(cache.initialize());
    cache.set_poll_gap_limits({{"late0", std::chrono::milliseconds(150)},
                               {"ontime0", std::chrono::milliseconds(150)},
                               {"flaky0", std::chrono::milliseconds(150)}});
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    cache.start_polling(providers);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    cache.stop_polling();
    std::cerr.rdbuf(old);

    const std::string log = captured.str();
    EXPECT_NE(log.find("late0/d went "), std::string::npos) << log;
    EXPECT_NE(log.find(" ms between successful reads, over 150 ms"), std::string::npos) << log;
    EXPECT_EQ(log.find("ontime0/d went "), std::string::npos) << log;
    EXPECT_EQ(log.find("unlimited0/d went "), std::string::npos) << log;
    EXPECT_EQ(log.find("flaky0/d went "), std::string::npos) << log;
    // Rate-limited: one warning for late0 in a second of polls.
    size_t warnings = 0;
    for (size_t at = log.find("late0/d went "); at != std::string::npos; at = log.find("late0/d went ", at + 1)) {
        ++warnings;
    }
    EXPECT_EQ(warnings, 1U) << log;
}

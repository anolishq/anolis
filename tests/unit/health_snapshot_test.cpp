#include "health/health_snapshot.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "mocks/mock_provider_handle.hpp"
#include "provider/provider_registry.hpp"
#include "registry/device_registry.hpp"
#include "state/state_cache.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

// ---------------------------------------------------------------------------
// resolve_staleness_bounds — the cadence-derived formula (#220 phase 1).
// These are pure and carry the "no regression for fast buses" guarantee.
// ---------------------------------------------------------------------------

TEST(StalenessBounds, DefaultOneDeviceReproducesLegacyLadder) {
    // The historical hardcoded ladder was 2000/5000. At one device @ 500ms the
    // derived bound must reproduce it exactly so fast buses see no change.
    auto b = health::resolve_staleness_bounds({500, 0, 0}, 1);
    EXPECT_EQ(b.warn_ms, 2000);
    EXPECT_EQ(b.stale_ms, 5000);
}

TEST(StalenessBounds, ScalesWithDeviceCount) {
    // Serialized EZO bus at N=2 @ 500ms: cycle_budget = 1000 ->
    // warn = max(3*1000, 2000) = 3000, stale = max(8*1000, 5000) = 8000.
    auto b = health::resolve_staleness_bounds({500, 0, 0}, 2);
    EXPECT_EQ(b.warn_ms, 3000);
    EXPECT_EQ(b.stale_ms, 8000);
}

TEST(StalenessBounds, FloorsApplyForFastSmallBuses) {
    // 100ms poll, 1 device: derived 300/800 -> clamped up to the 2000/5000 floor.
    auto b = health::resolve_staleness_bounds({100, 0, 0}, 1);
    EXPECT_EQ(b.warn_ms, 2000);
    EXPECT_EQ(b.stale_ms, 5000);
}

TEST(StalenessBounds, ExplicitOverridesWin) {
    auto b = health::resolve_staleness_bounds({500, 1500, 9000}, 4);
    EXPECT_EQ(b.warn_ms, 1500);
    EXPECT_EQ(b.stale_ms, 9000);
}

TEST(StalenessBounds, OverrideWarnPastStaleIsClamped) {
    // Explicit warn override greater than the (derived) stale bound must never
    // sit past stale: warn is clamped down to stale.
    auto b = health::resolve_staleness_bounds({500, 9000, 0}, 1);
    EXPECT_EQ(b.stale_ms, 5000);
    EXPECT_EQ(b.warn_ms, 5000);
}

TEST(StalenessBounds, ZeroDeviceCountTreatedAsOne) {
    auto b = health::resolve_staleness_bounds({500, 0, 0}, 0);
    EXPECT_EQ(b.warn_ms, 2000);
    EXPECT_EQ(b.stale_ms, 5000);
}

// ---------------------------------------------------------------------------
// collect_providers_health — end-to-end liveness ladder with a controlled now.
// ---------------------------------------------------------------------------

class HealthSnapshotCollectorTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        provider_registry = std::make_unique<provider::ProviderRegistry>();
        mock_provider = std::make_shared<NiceMock<MockProviderHandle>>();
        ON_CALL(*mock_provider, provider_id()).WillByDefault(ReturnRef(mock_provider->_id));
        ON_CALL(*mock_provider, is_available()).WillByDefault(Return(true));
        // No provider-reported ADPP health in these liveness tests.
        ON_CALL(*mock_provider, get_health(_)).WillByDefault(Return(false));
        provider_registry->add_provider("sim0", mock_provider);
    }

    // Register `count` devices, each with a single default double signal "temp"
    // carrying the given provider-declared stale_after_ms (0 = unset).
    void RegisterDevices(int count, uint32_t stale_after_ms = 0) {
        ON_CALL(*mock_provider, list_devices(_)).WillByDefault(Invoke([count](std::vector<Device> &devices) {
            for (int i = 0; i < count; ++i) {
                Device dev;
                dev.set_device_id("dev" + std::to_string(i));
                dev.set_label("Device " + std::to_string(i));
                devices.push_back(dev);
            }
            return true;
        }));
        ON_CALL(*mock_provider, describe_device(_, _))
            .WillByDefault(Invoke([stale_after_ms](const std::string &id, DescribeDeviceResponse &response) {
                auto *device = response.mutable_device();
                device->set_device_id(id);
                device->set_label(id);
                auto *caps = response.mutable_capabilities();
                auto *sig = caps->add_signals();
                sig->set_signal_id("temp");
                sig->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
                sig->set_poll_hint_hz(1.0);  // default => polled
                sig->set_stale_after_ms(stale_after_ms);
                return true;
            }));
        registry->discover_provider("sim0", *mock_provider);
    }

    // Poll once with the "temp" signal set to `quality`. When `sample_epoch_ms`
    // is set, the provider stamps that explicit timestamp so the signal age can
    // differ from the poll age (the cached-sample false-green case). Returns the
    // stamped poll time of dev0.
    std::chrono::system_clock::time_point PollWithQuality(anolis::deviceprovider::v1::SignalValue_Quality quality,
                                                          std::optional<int64_t> sample_epoch_ms = std::nullopt) {
        ON_CALL(*mock_provider, read_signals(_, _, _, _))
            .WillByDefault(Invoke([quality, sample_epoch_ms](const std::string &, const std::vector<std::string> &,
                                                             ReadSignalsResponse &response,
                                                             anolis::deviceprovider::v1::Status_Code &) {
                auto *v = response.add_values();
                v->set_signal_id("temp");
                v->set_quality(quality);
                v->mutable_value()->set_double_value(21.0);
                if (sample_epoch_ms) {
                    v->mutable_timestamp()->set_seconds(*sample_epoch_ms / 1000);
                    v->mutable_timestamp()->set_nanos(static_cast<int32_t>((*sample_epoch_ms % 1000) * 1000000));
                }
                return true;
            }));
        state_cache = std::make_unique<state::StateCache>(*registry, 500);
        EXPECT_TRUE(state_cache->initialize());
        state_cache->poll_once(*provider_registry);
        auto st = state_cache->get_device_state("sim0/dev0");
        EXPECT_TRUE(st != nullptr);
        return st->last_poll_time;
    }

    // Poll once so every device has a fresh last_poll_time, and return the
    // stamped poll time of dev0 so tests can offset `now` deterministically.
    std::chrono::system_clock::time_point PollAndGetPollTime() {
        ON_CALL(*mock_provider, read_signals(_, _, _, _))
            .WillByDefault(Invoke([](const std::string &, const std::vector<std::string> &,
                                     ReadSignalsResponse &response, anolis::deviceprovider::v1::Status_Code &) {
                auto *v = response.add_values();
                v->set_signal_id("temp");
                v->set_quality(anolis::deviceprovider::v1::SignalValue_Quality_QUALITY_OK);
                v->mutable_value()->set_double_value(21.0);
                return true;
            }));
        state_cache = std::make_unique<state::StateCache>(*registry, 500);
        EXPECT_TRUE(state_cache->initialize());
        state_cache->poll_once(*provider_registry);
        auto st = state_cache->get_device_state("sim0/dev0");
        EXPECT_TRUE(st != nullptr);
        return st->last_poll_time;
    }

    std::string HealthOf(const std::vector<health::ProviderHealthSnapshot> &snap, const std::string &device_id) {
        for (const auto &ps : snap) {
            for (const auto &ds : ps.devices) {
                if (ds.device_id == device_id) {
                    return ds.health;
                }
            }
        }
        return "<missing>";
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<provider::ProviderRegistry> provider_registry;
    std::shared_ptr<NiceMock<MockProviderHandle>> mock_provider;
    std::unique_ptr<state::StateCache> state_cache;
};

TEST_F(HealthSnapshotCollectorTest, SerializedBusNoLongerFlapsStale) {
    // Two devices @ 500ms => warn=3000. A 2.5s-old poll used to be WARNING (and
    // heading to STALE) under the fixed 2s/5s ladder; it must now read OK.
    RegisterDevices(2);
    auto poll_time = PollAndGetPollTime();
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(2500));
    EXPECT_EQ(HealthOf(snap, "dev0"), "OK");
}

TEST_F(HealthSnapshotCollectorTest, LivenessTiersTrackDerivedBounds) {
    // Two devices @ 500ms => warn=3000, stale=8000.
    RegisterDevices(2);
    auto poll_time = PollAndGetPollTime();

    auto at = [&](int age_ms) {
        auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                     poll_time + std::chrono::milliseconds(age_ms));
        return HealthOf(snap, "dev0");
    };

    EXPECT_EQ(at(1000), "OK");       // < warn
    EXPECT_EQ(at(4000), "WARNING");  // warn <= age < stale
    EXPECT_EQ(at(9000), "STALE");    // >= stale
}

TEST_F(HealthSnapshotCollectorTest, ExplicitOverrideDrivesTiers) {
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr,
                                                 {500, 1000, 2000}, poll_time + std::chrono::milliseconds(1500));
    EXPECT_EQ(HealthOf(snap, "dev0"), "WARNING");  // 1000 <= 1500 < 2000
}

TEST_F(HealthSnapshotCollectorTest, ProviderUnavailableReportsUnavailable) {
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    ON_CALL(*mock_provider, is_available()).WillByDefault(Return(false));
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    EXPECT_EQ(HealthOf(snap, "dev0"), "UNAVAILABLE");
}

// #411: GetHealth can wait behind a stuck call until the provider times out.
// A provider that goes unavailable during that wait must not be reported with
// the availability it had when the request arrived.
TEST_F(HealthSnapshotCollectorTest, ProviderLostDuringGetHealthReportsUnavailable) {
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    bool available = true;
    ON_CALL(*mock_provider, is_available()).WillByDefault(Invoke([&available] { return available; }));
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([&available](GetHealthResponse &) {
        available = false;
        return false;
    }));
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_EQ(snap[0].state, "UNAVAILABLE");
    EXPECT_EQ(snap[0].lifecycle_state, "DOWN");
    EXPECT_EQ(HealthOf(snap, "dev0"), "UNAVAILABLE");
}

// #411: a report that arrives from a provider lost during the call is dropped,
// as for any unavailable provider, so it cannot mark the provider degraded.
TEST_F(HealthSnapshotCollectorTest, ReportFromProviderLostDuringGetHealthIsDropped) {
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    bool available = true;
    ON_CALL(*mock_provider, is_available()).WillByDefault(Invoke([&available] { return available; }));
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([&available](GetHealthResponse &response) {
        response.mutable_provider()->set_state(anolis::deviceprovider::v1::ProviderHealth::STATE_FAULT);
        available = false;
        return true;
    }));
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_EQ(snap[0].state, "UNAVAILABLE");
    EXPECT_FALSE(snap[0].reported.has_value());
    EXPECT_FALSE(snap[0].degraded);
}

// #185: a provider is degraded when it reports itself DEGRADED or FAULT, or
// when its report has an unreachable or faulted device; every such entry
// counts, a duplicate included, and a stale one does not (#1101).
TEST_F(HealthSnapshotCollectorTest, TheReportDecidesDegradedAndTheFailedCount) {
    namespace adpp = anolis::deviceprovider::v1;
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    const auto collect = [&] {
        return health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                poll_time + std::chrono::milliseconds(100));
    };

    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([](GetHealthResponse &response) {
        response.mutable_provider()->set_state(adpp::ProviderHealth::STATE_DEGRADED);
        return true;
    }));
    auto snap = collect();
    ASSERT_EQ(snap.size(), 1u);
    ASSERT_TRUE(snap[0].reported.has_value());
    EXPECT_EQ(snap[0].reported->state, "STATE_DEGRADED");
    EXPECT_EQ(snap[0].failed_device_count, 0);
    EXPECT_TRUE(snap[0].degraded);

    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([](GetHealthResponse &response) {
        response.mutable_provider()->set_state(adpp::ProviderHealth::STATE_FAULT);
        return true;
    }));
    snap = collect();
    ASSERT_EQ(snap.size(), 1u);
    ASSERT_TRUE(snap[0].reported.has_value());
    EXPECT_EQ(snap[0].reported->state, "STATE_FAULT");
    EXPECT_EQ(snap[0].failed_device_count, 0);
    EXPECT_TRUE(snap[0].degraded);

    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([](GetHealthResponse &response) {
        response.mutable_provider()->set_state(adpp::ProviderHealth::STATE_OK);
        for (const auto &[id, state] : std::vector<std::pair<std::string, adpp::DeviceHealth::State>>{
                 {"lost0", adpp::DeviceHealth::STATE_UNREACHABLE},
                 {"broken0", adpp::DeviceHealth::STATE_FAULT},
                 {"broken0", adpp::DeviceHealth::STATE_FAULT},
                 {"late0", adpp::DeviceHealth::STATE_STALE}}) {
            auto *device = response.add_devices();
            device->set_device_id(id);
            device->set_state(state);
        }
        return true;
    }));
    snap = collect();
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_EQ(snap[0].failed_device_count, 3);
    EXPECT_TRUE(snap[0].degraded);

    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([](GetHealthResponse &response) {
        response.mutable_provider()->set_state(adpp::ProviderHealth::STATE_OK);
        response.add_devices()->set_device_id("dev0");
        return true;
    }));
    snap = collect();
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_FALSE(snap[0].degraded);
}

// #411: ages are measured when GetHealth returns, not when the request arrived.
TEST_F(HealthSnapshotCollectorTest, StalenessIsMeasuredAfterGetHealthReturns) {
    RegisterDevices(1);
    PollAndGetPollTime();
    constexpr auto kWait = std::chrono::milliseconds(200);
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([kWait](GetHealthResponse &) {
        std::this_thread::sleep_for(kWait);
        return false;
    }));
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0});
    ASSERT_EQ(snap.size(), 1u);
    ASSERT_EQ(snap[0].devices.size(), 1u);
    EXPECT_GE(snap[0].devices[0].staleness_ms, static_cast<uint64_t>(kWait.count()));
}

// #411: behind a call that holds the provider session, the snapshot waits at
// most kGetHealthSessionWait, leaves the provider's report out, and still
// builds the provider and device rows from availability and the state cache.
TEST_F(HealthSnapshotCollectorTest, BusySessionLeavesTheReportOutAndKeepsTheRows) {
    RegisterDevices(1);
    auto poll_time = PollAndGetPollTime();
    mock_provider->session_busy = true;
    EXPECT_CALL(*mock_provider, get_health(_)).Times(0);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    ASSERT_EQ(mock_provider->last_try_wait, health::kGetHealthSessionWait);
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_EQ(snap[0].state, "AVAILABLE");
    EXPECT_FALSE(snap[0].reported.has_value());
    EXPECT_EQ(HealthOf(snap, "dev0"), "OK");
}

// The startup watchdog preflight is not on a polled path and keeps the
// unbounded GetHealth, so a busy session cannot hide a disarmed watchdog.
TEST_F(HealthSnapshotCollectorTest, WatchdogPreflightWaitsForTheSession) {
    RegisterDevices(1);
    mock_provider->session_busy = true;
    EXPECT_CALL(*mock_provider, get_health(_)).Times(1).WillOnce(Return(false));
    EXPECT_TRUE(health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry).disarmed.empty());
    EXPECT_FALSE(mock_provider->last_try_wait.has_value());
}

// ---------------------------------------------------------------------------
// Phase 2 (#220): per-signal freshness/quality folded into device health.
// ---------------------------------------------------------------------------

namespace {
namespace adpp = anolis::deviceprovider::v1;

const health::DeviceHealthSnapshot *find_dev(const std::vector<health::ProviderHealthSnapshot> &snap,
                                             const std::string &device_id) {
    for (const auto &ps : snap) {
        for (const auto &ds : ps.devices) {
            if (ds.device_id == device_id) {
                return &ds;
            }
        }
    }
    return nullptr;
}
}  // namespace

TEST(SignalFreshness, EffectiveStaleAfterMs) {
    // The liveness stale bound is the floor; declared only extends trust beyond
    // it. This is what keeps the per-signal age check from re-introducing the
    // false-STALE storm (a serialized bus never age-flags before liveness).
    EXPECT_EQ(health::effective_signal_stale_after_ms(0, 5000), 5000);       // unset => liveness bound
    EXPECT_EQ(health::effective_signal_stale_after_ms(900, 8000), 8000);     // declared tighter is subsumed
    EXPECT_EQ(health::effective_signal_stale_after_ms(30000, 5000), 30000);  // declared looser extends trust
}

TEST_F(HealthSnapshotCollectorTest, RegistryIngestsSignalStaleAfterMs) {
    RegisterDevices(1, /*stale_after_ms=*/900);
    const auto devices = registry->get_devices_for_provider("sim0");
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices[0].capabilities.signals_by_id.at("temp").stale_after_ms, 900u);
}

TEST_F(HealthSnapshotCollectorTest, FreshFaultSignalDrivesFault) {
    // Poll is fresh, but the cached sample is QUALITY_FAULT: the false-green case.
    RegisterDevices(1);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_FAULT);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    const auto *d = find_dev(snap, "dev0");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->health, "FAULT");
    EXPECT_EQ(d->fault_signal_count, 1u);
    EXPECT_EQ(d->stale_signal_count, 0u);
}

// #325: a signal the machine leaves unused (an empty input channel reads FAULT on
// a correctly built rig) is left out of the rollup, so its device stays OK.
TEST_F(HealthSnapshotCollectorTest, ExcludedFaultSignalLeavesDeviceOk) {
    RegisterDevices(2);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_FAULT);
    health::StalenessPolicy policy{500, 0, 0};
    policy.excluded_signals["sim0/dev0"] = {"temp"};
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, policy,
                                                 poll_time + std::chrono::milliseconds(100));

    const auto *excluded = find_dev(snap, "dev0");
    ASSERT_NE(excluded, nullptr);
    EXPECT_EQ(excluded->health, "OK");
    EXPECT_EQ(excluded->fault_signal_count, 0u);

    // The exclusion is per device: the same signal on dev1 still counts.
    const auto *other = find_dev(snap, "dev1");
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->health, "FAULT");

    // Still read and served: the cache keeps the excluded signal.
    const auto state = state_cache->get_device_state("sim0/dev0");
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->signals.count("temp"), 1u);
}

// #325: an exclusion that matches nothing is reported, so a typo is visible
// instead of silently leaving the device FAULT.
TEST_F(HealthSnapshotCollectorTest, UnmatchedExclusionsAreReported) {
    RegisterDevices(1);  // sim0/dev0 with signal "temp"
    const std::map<std::string, std::set<std::string>> excluded = {
        {"sim0/dev0", {"temp", "tmep"}},
        {"sim0/dev-0", {"temp"}},
    };

    const auto lines = health::unmatched_excluded_signals(excluded, *registry);

    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[0].find("'sim0/dev-0'"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("no registered device"), std::string::npos) << lines[0];
    EXPECT_NE(lines[1].find("'tmep'"), std::string::npos) << lines[1];
    EXPECT_NE(lines[1].find("sim0/dev0"), std::string::npos) << lines[1];

    // A fully matched list reports nothing.
    EXPECT_TRUE(health::unmatched_excluded_signals({{"sim0/dev0", {"temp"}}}, *registry).empty());
}

TEST_F(HealthSnapshotCollectorTest, DegradedQualityDrivesStale) {
    RegisterDevices(1);
    for (auto q : {adpp::SignalValue_Quality_QUALITY_STALE, adpp::SignalValue_Quality_QUALITY_UNKNOWN}) {
        auto poll_time = PollWithQuality(q);
        auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                     poll_time + std::chrono::milliseconds(100));
        const auto *d = find_dev(snap, "dev0");
        ASSERT_NE(d, nullptr);
        EXPECT_EQ(d->health, "STALE");
        EXPECT_EQ(d->stale_signal_count, 1u);
        EXPECT_EQ(d->fault_signal_count, 0u);
    }
}

TEST_F(HealthSnapshotCollectorTest, UnspecifiedQualityIsNeutral) {
    // A fresh sample with unset quality (legacy provider) stays OK.
    RegisterDevices(1);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_UNSPECIFIED);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    const auto *d = find_dev(snap, "dev0");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->health, "OK");
    EXPECT_EQ(d->stale_signal_count, 0u);
    EXPECT_EQ(d->fault_signal_count, 0u);
}

TEST_F(HealthSnapshotCollectorTest, NormalAgeDoesNotAgeFlagBeforeLiveness) {
    // A signal aged like its poll (no stuck sample) must NOT be age-flagged
    // STALE before the liveness bound, even with a tight declared stale_after_ms
    // (ezo-like 900ms) — this is the anti-storm guarantee. QUALITY stays OK.
    RegisterDevices(2, /*stale_after_ms=*/900);  // N=2 => liveness warn=3000
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_OK);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(1600));
    const auto *d = find_dev(snap, "dev0");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->health, "OK");  // 1600 > declared 900 but < liveness warn 3000
    EXPECT_EQ(d->stale_signal_count, 0u);
}

TEST_F(HealthSnapshotCollectorTest, FreshPollServingOldSampleIsStale) {
    // Poll age ~0 (fresh) but the provider stamped a decade-old sample timestamp:
    // signal age >> any threshold => STALE even though liveness is OK.
    RegisterDevices(1, /*stale_after_ms=*/60000);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_OK, /*sample_epoch_ms=*/1600000000000);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(50));
    const auto *d = find_dev(snap, "dev0");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->health, "STALE");
    EXPECT_EQ(d->stale_signal_count, 1u);
}

TEST_F(HealthSnapshotCollectorTest, FaultBeatsLivenessStale) {
    // Liveness would be STALE (age past stale=5000 at N=1) AND the signal is
    // FAULT: FAULT wins.
    RegisterDevices(1);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_FAULT);
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(9000));
    EXPECT_EQ(HealthOf(snap, "dev0"), "FAULT");
}

TEST_F(HealthSnapshotCollectorTest, UnavailableBeatsFaultButCountsPopulated) {
    RegisterDevices(1);
    auto poll_time = PollWithQuality(adpp::SignalValue_Quality_QUALITY_FAULT);
    ON_CALL(*mock_provider, is_available()).WillByDefault(Return(false));
    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0},
                                                 poll_time + std::chrono::milliseconds(100));
    const auto *d = find_dev(snap, "dev0");
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->health, "UNAVAILABLE");   // availability wins the string
    EXPECT_EQ(d->fault_signal_count, 1u);  // ...but the count is still truthful
}

// --- bread#126: the runtime stops discarding the device descriptor ---

TEST_F(HealthSnapshotCollectorTest, DescriptorIdentitySurvivesIntoTheSnapshot) {
    // The runtime used to read exactly two tags (hw.bus_path, hw.i2c_address,
    // for ownership validation) and drop everything else, so a provider that
    // published its device's firmware revision had it discarded on arrival —
    // and a bench result could not be attributed to a firmware build.
    ON_CALL(*mock_provider, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
        Device dev;
        dev.set_device_id("dev0");
        devices.push_back(dev);
        return true;
    }));
    ON_CALL(*mock_provider, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
            auto *device = response.mutable_device();
            device->set_device_id(id);
            device->set_label(id);
            device->set_type_version("1");
            device->mutable_tags()->insert({"module_version", "1.0.0"});
            device->mutable_tags()->insert({"crumbs_version", "1205"});
            auto *sig = response.mutable_capabilities()->add_signals();
            sig->set_signal_id("temp");
            sig->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            sig->set_poll_hint_hz(1.0);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);
    PollAndGetPollTime();  // also builds the state cache the collector needs

    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0});

    const health::DeviceHealthSnapshot *found = nullptr;
    for (const auto &ps : snap) {
        for (const auto &ds : ps.devices) {
            if (ds.device_id == "dev0") {
                found = &ds;
            }
        }
    }
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->type_version, "1");
    ASSERT_TRUE(found->descriptor_tags.contains("module_version"));
    EXPECT_EQ(found->descriptor_tags.at("module_version"), "1.0.0");
    EXPECT_EQ(found->descriptor_tags.at("crumbs_version"), "1205");
}

// Over the cap, the tags kept are the first 32 by key (#1098). They were the
// first 32 in protobuf's map order, which is unspecified.
TEST_F(HealthSnapshotCollectorTest, OverTheTagCapTheFirstTagsByKeyAreKept) {
    ON_CALL(*mock_provider, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
        Device dev;
        dev.set_device_id("dev0");
        devices.push_back(dev);
        return true;
    }));
    ON_CALL(*mock_provider, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
            auto *device = response.mutable_device();
            device->set_device_id(id);
            for (int i = 39; i >= 0; --i) {
                device->mutable_tags()->insert({std::format("tag{:02}", i), "v"});
            }
            auto *sig = response.mutable_capabilities()->add_signals();
            sig->set_signal_id("temp");
            sig->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            sig->set_poll_hint_hz(1.0);
            return true;
        }));
    registry->discover_provider("sim0", *mock_provider);
    PollAndGetPollTime();

    auto snap = health::collect_providers_health(*provider_registry, *registry, *state_cache, nullptr, {500, 0, 0});

    std::vector<std::string> kept;
    for (const auto &ps : snap) {
        for (const auto &ds : ps.devices) {
            if (ds.device_id == "dev0") {
                for (const auto &[key, value] : ds.descriptor_tags) {
                    kept.push_back(key);
                }
            }
        }
    }
    std::vector<std::string> expected;
    for (int i = 0; i < 32; ++i) {
        expected.push_back(std::format("tag{:02}", i));
    }
    EXPECT_EQ(kept, expected);
}

// ---------------------------------------------------------------------------
// actuating_devices_with_watchdog_disarmed — startup preflight (#297).
// Keys on the SDK-reserved `watchdog_armed` health metric only.
// ---------------------------------------------------------------------------

class WatchdogPreflightTest : public Test {
protected:
    void SetUp() override {
        registry = std::make_unique<registry::DeviceRegistry>();
        provider_registry = std::make_unique<provider::ProviderRegistry>();
        mock_provider = std::make_shared<NiceMock<MockProviderHandle>>();
        mock_provider->_id = "sim0";
        ON_CALL(*mock_provider, provider_id()).WillByDefault(ReturnRef(mock_provider->_id));
        ON_CALL(*mock_provider, is_available()).WillByDefault(Return(true));
        provider_registry->add_provider("sim0", mock_provider);

        // drive: ACTUATE function. sensor: READ only. Both report the key.
        ON_CALL(*mock_provider, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
            for (const char *id : {"drive", "sensor"}) {
                Device dev;
                dev.set_device_id(id);
                devices.push_back(dev);
            }
            return true;
        }));
        ON_CALL(*mock_provider, describe_device(_, _))
            .WillByDefault(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
                response.mutable_device()->set_device_id(id);
                auto *fn = response.mutable_capabilities()->add_functions();
                fn->set_name(id == "drive" ? "set_output" : "identify");
                fn->set_function_id(1);
                fn->mutable_policy()->set_category(
                    id == "drive" ? anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE
                                  : anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_READ);
                return true;
            }));
        registry->discover_provider("sim0", *mock_provider);
    }

    // Each provider-reported device health gets the given watchdog_armed value
    // and watchdog_status_age_ms; nullopt omits the key.
    void ReportWatchdogArmed(std::optional<std::string> armed, std::optional<std::string> age_ms = std::nullopt) {
        ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([armed, age_ms](GetHealthResponse &response) {
            for (const char *id : {"drive", "sensor"}) {
                auto *dh = response.add_devices();
                dh->set_device_id(id);
                dh->set_state(anolis::deviceprovider::v1::DeviceHealth::STATE_OK);
                if (armed.has_value()) {
                    (*dh->mutable_metrics())["watchdog_armed"] = *armed;
                }
                if (age_ms.has_value()) {
                    (*dh->mutable_metrics())["watchdog_status_age_ms"] = *age_ms;
                }
            }
            return true;
        }));
    }

    std::unique_ptr<registry::DeviceRegistry> registry;
    std::unique_ptr<provider::ProviderRegistry> provider_registry;
    std::shared_ptr<NiceMock<MockProviderHandle>> mock_provider;
};

TEST_F(WatchdogPreflightTest, ReportsActuatingDeviceWithWatchdogDisarmed) {
    ReportWatchdogArmed("false");
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    ASSERT_EQ(result.disarmed.size(), 1u);  // the READ-only device is not an actuator
    EXPECT_EQ(result.disarmed[0], "sim0/drive");
    EXPECT_TRUE(result.too_old.empty());
}

TEST_F(WatchdogPreflightTest, AbsentKeyIsSilent) {
    ReportWatchdogArmed(std::nullopt);
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    EXPECT_TRUE(result.too_old.empty());
}

TEST_F(WatchdogPreflightTest, ArmedWatchdogIsSilent) {
    ReportWatchdogArmed("true");
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    EXPECT_TRUE(result.too_old.empty());
}

TEST_F(WatchdogPreflightTest, NoReportedHealthIsSilent) {
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Return(false));
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    EXPECT_TRUE(result.too_old.empty());
}

// A cached reading (anolis-provider-sdk docs/metrics.md, #732) is checked only
// while it is recent. An older one is unknown, like an absent key, and named
// so the operator knows the check did not run: a stale "true" must not read as
// armed, and a stale "false" is not news about the watchdog now.
TEST_F(WatchdogPreflightTest, ReadingAtTheAgeBoundIsChecked) {
    ReportWatchdogArmed("false", std::to_string(health::kWatchdogReadingMaxAgeMs));
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_EQ(result.disarmed, std::vector<std::string>{"sim0/drive"});
    EXPECT_TRUE(result.too_old.empty());
}

TEST_F(WatchdogPreflightTest, DisarmedReadingOverTheAgeBoundIsUnchecked) {
    ReportWatchdogArmed("false", std::to_string(health::kWatchdogReadingMaxAgeMs + 1));
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    ASSERT_EQ(result.too_old.size(), 1u);  // the READ-only device is not named
    EXPECT_EQ(result.too_old[0],
              "sim0/drive (watchdog_status_age_ms=" + std::to_string(health::kWatchdogReadingMaxAgeMs + 1) + ")");
}

TEST_F(WatchdogPreflightTest, ArmedReadingOverTheAgeBoundIsUnchecked) {
    ReportWatchdogArmed("true", "600000");
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    EXPECT_EQ(result.too_old, std::vector<std::string>{"sim0/drive (watchdog_status_age_ms=600000)"});
}

TEST_F(WatchdogPreflightTest, UnparseableAgeIsUnchecked) {
    ReportWatchdogArmed("false", "soon");
    const auto result = health::actuating_devices_with_watchdog_disarmed(*provider_registry, *registry);
    EXPECT_TRUE(result.disarmed.empty());
    EXPECT_EQ(result.too_old, std::vector<std::string>{"sim0/drive (watchdog_status_age_ms=soon)"});
}

// ---------------------------------------------------------------------------
// watchdog_timeouts_under_poll_margin — startup preflight (#599). Polling
// feeds the firmware watchdog, so a timeout under twice polling.interval_ms
// trips in ordinary running (2000 ms at 2500 ms on the reference rig).
// ---------------------------------------------------------------------------

class WatchdogMarginTest : public WatchdogPreflightTest {
protected:
    // Reports each device's watchdog_timeout_ms as given; a device left out
    // reports no key, and "ghost" is a device the registry does not know.
    void ReportWatchdogTimeouts(std::map<std::string, std::string> timeouts) {
        ON_CALL(*mock_provider, get_health(_)).WillByDefault(Invoke([timeouts](GetHealthResponse &response) {
            for (const auto &[id, timeout] : timeouts) {
                auto *dh = response.add_devices();
                dh->set_device_id(id);
                dh->set_state(anolis::deviceprovider::v1::DeviceHealth::STATE_OK);
                (*dh->mutable_metrics())["watchdog_timeout_ms"] = timeout;
            }
            return true;
        }));
    }
};

TEST_F(WatchdogMarginTest, WarnsForATimeoutUnderTwiceThePollingInterval) {
    ReportWatchdogTimeouts({{"drive", "2000"}, {"sensor", "5000"}});
    const auto lines = health::watchdog_timeouts_under_poll_margin(*provider_registry, *registry, 2500);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0],
              "preflight: sim0/drive reports watchdog_timeout_ms=2000, under twice polling.interval_ms=2500, so a "
              "late poll can trip its watchdog and leave every SET refused; raise the device's watchdog timeout to at "
              "least 5000 ms, or lower polling.interval_ms to at most 1000 ms");
}

TEST_F(WatchdogMarginTest, TwiceTheIntervalIsEnough) {
    ReportWatchdogTimeouts({{"drive", "5000"}, {"sensor", "4999"}});
    const auto lines = health::watchdog_timeouts_under_poll_margin(*provider_registry, *registry, 2500);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("sim0/sensor reports watchdog_timeout_ms=4999"), std::string::npos) << lines[0];
}

TEST_F(WatchdogMarginTest, NoClaimIsSilent) {
    // Zero is a watchdog that never arms, and a value that does not parse is
    // not a timeout; neither, nor an unknown device, nor an absent key warns.
    ReportWatchdogTimeouts({{"drive", "0"}, {"sensor", "soon"}, {"ghost", "100"}});
    EXPECT_TRUE(health::watchdog_timeouts_under_poll_margin(*provider_registry, *registry, 2500).empty());
    ReportWatchdogArmed("true");
    EXPECT_TRUE(health::watchdog_timeouts_under_poll_margin(*provider_registry, *registry, 2500).empty());
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Return(false));
    EXPECT_TRUE(health::watchdog_timeouts_under_poll_margin(*provider_registry, *registry, 2500).empty());
}

// shortest_watchdog_timeouts (#831): the shortest timeout per provider, read
// as the margin check reads it, for the poll gap limit.
TEST_F(WatchdogMarginTest, ShortestTimeoutPerProvider) {
    ReportWatchdogTimeouts({{"drive", "10000"}, {"sensor", "5000"}});
    EXPECT_EQ(health::shortest_watchdog_timeouts(*provider_registry, *registry),
              (std::map<std::string, int64_t>{{"sim0", 5000}}));
}

TEST_F(WatchdogMarginTest, ShortestTimeoutIgnoresNoClaim) {
    ReportWatchdogTimeouts({{"drive", "0"}, {"sensor", "soon"}, {"ghost", "100"}});
    EXPECT_TRUE(health::shortest_watchdog_timeouts(*provider_registry, *registry).empty());
    ReportWatchdogTimeouts({{"drive", "0"}, {"sensor", "7000"}, {"ghost", "100"}});
    EXPECT_EQ(health::shortest_watchdog_timeouts(*provider_registry, *registry),
              (std::map<std::string, int64_t>{{"sim0", 7000}}));
    ON_CALL(*mock_provider, get_health(_)).WillByDefault(Return(false));
    EXPECT_TRUE(health::shortest_watchdog_timeouts(*provider_registry, *registry).empty());
}

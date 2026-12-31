#include "automation/bt_runtime.hpp"

#include <behaviortree_cpp/basic_types.h>
#include <behaviortree_cpp/bt_factory.h>
#include <behaviortree_cpp/xml_parsing.h>
#include <gtest/gtest.h>
#include <tinyxml2.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "automation/bt_nodes.hpp"
#include "automation/parameter_manager.hpp"
#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "events/event_emitter.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/provider_registry.hpp"
#include "runs/run_journal.hpp"
#include "state/state_cache.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

std::filesystem::path write_tree_file(const std::string& file_stem, const std::string& xml) {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    auto path = std::filesystem::temp_directory_path() / (file_stem + "-" + std::to_string(nonce) + ".xml");
    // Binary mode: load() reads the file as bytes, so avoid the platform newline
    // translation that would make the on-disk bytes differ from `xml` on Windows.
    std::ofstream out(path, std::ios::binary);
    out << xml;
    out.close();
    return path;
}

}  // namespace

TEST(BTRuntimeTest, TickFailsWithoutLoadedTree) {
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    anolis::automation::ModeManager mode_manager(anolis::automation::RuntimeMode::MANUAL);

    anolis::automation::BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    EXPECT_EQ(BT::NodeStatus::FAILURE, runtime.tick());
}

TEST(BTRuntimeTest, DirectTickUsesTypedServiceContext) {
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    anolis::automation::ModeManager mode_manager(anolis::automation::RuntimeMode::MANUAL);
    anolis::automation::ParameterManager parameter_manager;

    ASSERT_TRUE(parameter_manager.define("temp_setpoint", anolis::automation::ParameterType::DOUBLE, 25.0));

    anolis::automation::BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager,
                                          &parameter_manager);

    const std::string xml = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <GetParameter param="temp_setpoint" value="{target_temp}"/>
  </BehaviorTree>
</root>
)";

    const auto tree_path = write_tree_file("anolis-bt-runtime-test", xml);
    ASSERT_TRUE(runtime.load_tree(tree_path.string()));

    EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick());
    EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick());

    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// The route #807 reproduced: BTRuntime loads a tree whose GetParameter sits
// in a SubTree without _autoremap, and its tick reads the parameter.
TEST(BTRuntimeTest, AnAnolisNodeInASubTreeGetsItsServices) {
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    anolis::automation::ModeManager mode_manager(anolis::automation::RuntimeMode::MANUAL);
    anolis::automation::ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", anolis::automation::ParameterType::DOUBLE, 25.0));
    anolis::automation::BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager,
                                          &parameter_manager);

    const std::string xml = R"(<?xml version="1.0"?>
<root BTCPP_format="4" main_tree_to_execute="MainTree">
  <BehaviorTree ID="MainTree"><SubTree ID="Inner"/></BehaviorTree>
  <BehaviorTree ID="Inner"><GetParameter param="temp_setpoint" value="{target_temp}"/></BehaviorTree>
</root>
)";
    const auto tree_path = write_tree_file("anolis-bt-subtree-services", xml);
    ASSERT_TRUE(runtime.load_tree(tree_path.string()));
    EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick());

    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

constexpr char kSimpleTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <GetParameter param="temp_setpoint" value="{target_temp}"/>
  </BehaviorTree>
</root>
)";

}  // namespace

// The neutral status()/definition() views are coherent and report a real digest.
TEST(BTRuntimeTest, NeutralStatusAndDefinitionView) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);

    EXPECT_EQ(runtime.engine_kind(), "behavior_tree");
    EXPECT_EQ(runtime.status().status, AutomationStatus::Idle);
    EXPECT_FALSE(runtime.definition().has_value());

    const auto tree_path = write_tree_file("anolis-bt-status-test", kSimpleTreeXml);
    const auto outcome = runtime.load(AutomationDefinitionRef{tree_path.string()});
    ASSERT_TRUE(outcome.ok) << outcome.error;
    EXPECT_EQ(outcome.version.engine_kind, "behavior_tree");
    EXPECT_FALSE(outcome.version.digest.empty());
    EXPECT_EQ(outcome.version.digest_scope, "top_level_file");

    const auto def = runtime.definition();
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->digest, outcome.version.digest);
    EXPECT_EQ(def->bytes, std::string(kSimpleTreeXml));  // exact loaded bytes, not a disk reread

    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// A failed load preserves the previously-active definition and version.
TEST(BTRuntimeTest, FailedLoadPreservesPreviousDefinition) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);

    const auto good = write_tree_file("anolis-bt-good", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{good.string()}).ok);
    const auto good_digest = runtime.definition()->digest;

    // Missing file: load fails, previous definition stays active.
    auto missing = runtime.load(AutomationDefinitionRef{"/nonexistent/path/to/tree.xml"});
    EXPECT_FALSE(missing.ok);
    EXPECT_FALSE(missing.error.empty());
    ASSERT_TRUE(runtime.definition().has_value());
    EXPECT_EQ(runtime.definition()->digest, good_digest);

    // Invalid XML: parse fails, previous definition still preserved.
    const auto bad = write_tree_file("anolis-bt-bad", "<not-a-valid-bt-tree>");
    EXPECT_FALSE(runtime.load(AutomationDefinitionRef{bad.string()}).ok);
    ASSERT_TRUE(runtime.definition().has_value());
    EXPECT_EQ(runtime.definition()->digest, good_digest);

    std::error_code ec;
    std::filesystem::remove(good, ec);
    std::filesystem::remove(bad, ec);
}

// A tree that remaps a port onto the service-context key builds, but the
// runtime's blackboard write then throws. load() must report that as a failed
// load and keep the previous definition, not throw after committing (#281).
TEST(BTRuntimeTest, ServiceContextKeyCollisionFailsLoadAndPreservesPrevious) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);

    const auto good = write_tree_file("anolis-bt-good", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{good.string()}).ok);
    const auto good_digest = runtime.definition()->digest;

    const std::string poisoned_xml = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <GetParameter param="x" value="{anolis.bt_service_context}"/>
  </BehaviorTree>
</root>
)";
    const auto poisoned = write_tree_file("anolis-bt-poisoned", poisoned_xml);

    LoadOutcome outcome;
    EXPECT_NO_THROW(outcome = runtime.load(AutomationDefinitionRef{poisoned.string()}));
    EXPECT_FALSE(outcome.ok);
    EXPECT_FALSE(outcome.error.empty());
    ASSERT_TRUE(runtime.definition().has_value());
    EXPECT_EQ(runtime.definition()->digest, good_digest);
    EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick());

    std::error_code ec;
    std::filesystem::remove(good, ec);
    std::filesystem::remove(poisoned, ec);
}

// Concurrent neutral reads while the lifecycle churns (stop -> load -> start).
// Exercises def_mutex_; run under TSAN to catch races on the active-definition
// pointers (the latent lock-free race this seam fixes).
TEST(BTRuntimeTest, ConcurrentStatusReadsDuringReloadAreRaceFree) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);

    const auto tree_path = write_tree_file("anolis-bt-reload", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::atomic<bool> stop_readers{false};
    std::vector<std::thread> readers;
    readers.reserve(3);
    for (int i = 0; i < 3; ++i) {
        readers.emplace_back([&] {
            while (!stop_readers.load()) {
                (void)runtime.status();
                (void)runtime.get_health();
                (void)runtime.definition();
            }
        });
    }

    for (int i = 0; i < 50; ++i) {
        runtime.stop();
        ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
        std::string err;
        EXPECT_TRUE(runtime.start(err)) << err;
    }

    stop_readers.store(true);
    for (auto& t : readers) {
        t.join();
    }
    runtime.stop();

    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// A tree that BUILDS but throws on its first tick. SetBlackboard writes a
// std::string into the key populate_blackboard() fills with the service context,
// so the type collision happens at tick, not at load. This matters: the nodes in
// this codebase guard their INPUTS, but every setOutput is unguarded and
// checkPreConditions has no try/catch at all, so a tick exception is reachable
// from ordinary tree edits -- not just from BT.CPP internals.
constexpr char kThrowingTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <SetBlackboard output_key="anolis.bt_service_context" value="not-a-service-context"/>
  </BehaviorTree>
</root>
)";

// #279: a tick exception must HALT autonomous actuation, not merely report it.
// Without the fix the loop simply ticks again and the runtime stays in AUTO with
// outputs latched at whatever the tree last commanded -- and the DCMT firmware
// command watchdog does not catch it, because it is fed by the state poller on a
// separate thread that this exception does not touch.
TEST(BTRuntimeTest, TickExceptionDrivesFaultAndStopsTicking) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-throwing", kThrowingTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok)
        << "the throwing tree must LOAD cleanly, or it proves nothing -- load errors are already handled";

    // The tick loop only ticks in AUTO, so the exception path is only reachable there.
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    // Wait for the fault rather than sleeping a fixed period.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (mode_manager.current_mode() != RuntimeMode::FAULT && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    EXPECT_EQ(RuntimeMode::FAULT, mode_manager.current_mode())
        << "a throwing tick left the runtime in " << mode_to_string(mode_manager.current_mode())
        << "; autonomous actuation was not halted";

    // Confirm the tick really threw, so a pass cannot come from the loop never
    // having run.
    EXPECT_GT(runtime.get_health().error_count, 0);

    // The property #279 is actually about: the loop must stop ticking, not just
    // change mode. Sample across several tick periods (10 Hz default).
    const auto ticks_at_fault = runtime.get_health().total_ticks;
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    EXPECT_EQ(ticks_at_fault, runtime.get_health().total_ticks)
        << "the tick loop kept running after FAULT; the exception would repeat indefinitely";

    // A failure outranks the mode gate (#270): FAULT is not AUTO, but the
    // engine's own failure is the cause and must stay visible.
    EXPECT_EQ(AutomationStatus::Failed, runtime.status().status);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

// Waits until `done` holds or five seconds pass, rather than sleeping a fixed period.
template <typename Pred>
bool wait_for(Pred done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

// Throws on tick while the "explode" parameter is true. Otherwise it returns an
// ordinary FAILURE while "pass" is false and SUCCESS once it is true, so one
// loaded tree can fail a run and then run normally in the next. The control
// nodes are reactive so every tick re-reads both parameters.
constexpr char kConditionalThrowTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <ReactiveSequence>
      <GetParameterBool param="explode" value="{explode}"/>
      <GetParameterBool param="pass" value="{pass}"/>
      <ReactiveFallback>
        <CheckBool value="{explode}" expected="false"/>
        <SetBlackboard output_key="anolis.bt_service_context" value="not-a-service-context"/>
      </ReactiveFallback>
      <CheckBool value="{pass}"/>
    </ReactiveSequence>
  </BehaviorTree>
</root>
)";

}  // namespace

// #378: a failure belongs to the run it happened in. Loading a good tree after
// recovering from FAULT starts a new run, so the status must not stay failed.
TEST(BTRuntimeTest, LoadAfterFailureClearsFailedStatus) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto bad_path = write_tree_file("anolis-bt-recover-bad", kThrowingTreeXml);
    const auto good_path = write_tree_file("anolis-bt-recover-good", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{bad_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));
    ASSERT_EQ(AutomationStatus::Failed, runtime.status().status);

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{good_path.string()}).ok);
    EXPECT_EQ(AutomationStatus::Idle, runtime.status().status) << "MANUAL, after loading a good tree";

    const auto ticks_before = runtime.get_health().total_ticks;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks > ticks_before; }));
    EXPECT_EQ(AutomationStatus::Running, runtime.status().status) << "AUTO, after loading a good tree";
    EXPECT_EQ(0U, runtime.get_health().error_count);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(bad_path, ec);
    std::filesystem::remove(good_path, ec);
}

// #378: entering AUTO starts a new run even without a new definition. Once
// the condition that made the tree throw has cleared, an ordinary FAILURE in
// the new run is "blocked", not the previous run's "failed".
TEST(BTRuntimeTest, EnteringAutoAfterFailureClearsFailedStatus) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, true));
    ASSERT_TRUE(parameter_manager.define("pass", ParameterType::BOOL, false));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-reenter", kConditionalThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));
    ASSERT_EQ(AutomationStatus::Failed, runtime.status().status);

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    EXPECT_EQ(AutomationStatus::Failed, runtime.status().status) << "MANUAL keeps the failure visible";
    ASSERT_TRUE(parameter_manager.set("explode", false, err)) << err;

    // Past the >10-tick stall threshold, every tick an ordinary FAILURE.
    const auto ticks_before = runtime.get_health().total_ticks;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks > ticks_before + 11; }));
    EXPECT_EQ(RuntimeMode::AUTO, mode_manager.current_mode());
    EXPECT_EQ(AutomationStatus::Blocked, runtime.status().status) << "AUTO, ordinary FAILURE in the new run";
    EXPECT_EQ(0U, runtime.get_health().error_count);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// #752: the same when the operator is back in AUTO before the tick thread has
// finished with the exception. The recovery runs in the FAULT's own
// after-callback, so it always falls in that window.
TEST(BTRuntimeTest, AutoReenteredWhileTheFaultIsHandledStartsANewRun) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, true));
    ASSERT_TRUE(parameter_manager.define("pass", ParameterType::BOOL, false));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-reenter-race", kConditionalThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::atomic<bool> recovered{false};
    mode_manager.on_mode_change([&](RuntimeMode, RuntimeMode next) {
        if (next != RuntimeMode::FAULT) {
            return;
        }
        std::string ignored;
        recovered = parameter_manager.set("explode", false, ignored) &&
                    mode_manager.set_mode(RuntimeMode::MANUAL, ignored) &&
                    mode_manager.set_mode(RuntimeMode::AUTO, ignored);
    });

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return recovered.load(); })) << "control: the recovery must have committed";
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks > 11; }));

    EXPECT_EQ(RuntimeMode::AUTO, mode_manager.current_mode());
    EXPECT_EQ(0U, runtime.get_health().error_count) << "the new run carries the last one's error";
    EXPECT_EQ(AutomationStatus::Blocked, runtime.status().status) << "AUTO, ordinary FAILURE in the new run";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// #752 without an exception: AUTO is left and entered again between two looks
// the tick loop takes at the mode, which at two ticks a second are half a second
// apart. Every tick of this tree fails, so a run's ticks without progress are
// all the ticks it has had.
TEST(BTRuntimeTest, AutoLeftAndReenteredWithinOneTickStartsANewRun) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, false));
    ASSERT_TRUE(parameter_manager.define("pass", ParameterType::BOOL, false));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-reenter-quick", kConditionalThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(2)) << "two ticks a second";
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().ticks_since_progress >= 2; })) << "control: a run going on";

    const auto ticks_before = runtime.get_health().total_ticks;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks > ticks_before + 1; }));
    const auto health = runtime.get_health();
    EXPECT_LE(health.ticks_since_progress, health.total_ticks - ticks_before) << "counted on from the last run";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// #987: the loop says that it turns whether or not it ticks, so a tree that
// calls no device, or a mode without ticks, does not look stalled.
TEST(BTRuntimeTest, TheTickLoopSaysThatItTurnsWithoutTicking) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto progress = std::make_shared<anolis::provider::LoopProgress>();
    runtime.set_progress(progress);
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, false));
    ASSERT_TRUE(parameter_manager.define("pass", ParameterType::BOOL, false));
    const auto tree_path = write_tree_file("anolis-bt-turns", kConditionalThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    ASSERT_TRUE(runtime.start(50));
    // Known once it has turned twice.
    EXPECT_TRUE(wait_for([&] { return progress->longest_interval() > std::chrono::milliseconds(0); }));
    EXPECT_EQ(runtime.get_health().total_ticks, 0u) << "control: it turned without ticking";
    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// #270: the tick thread runs in every mode but only ticks in AUTO, so outside
// AUTO the tree is loaded but not advancing -- Idle, not Running.
TEST(BTRuntimeTest, ExecutionStatusIsIdleOutsideAuto) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-mode-gate", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(runtime.start(err)) << err;
    EXPECT_EQ(AutomationStatus::Idle, runtime.status().status) << "MANUAL";

    // In AUTO the same tree advances, so the gate is what makes the difference.
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (runtime.get_health().total_ticks == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_GT(runtime.get_health().total_ticks, 0);
    EXPECT_EQ(AutomationStatus::Running, runtime.status().status) << "AUTO";

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    EXPECT_EQ(AutomationStatus::Idle, runtime.status().status) << "MANUAL";
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::IDLE, err)) << err;
    EXPECT_EQ(AutomationStatus::Idle, runtime.status().status) << "IDLE";
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::FAULT, err)) << err;
    EXPECT_EQ(AutomationStatus::Idle, runtime.status().status) << "FAULT";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

// Like kConditionalThrowTreeXml, but with plain (non-reactive) control nodes,
// which resume at the child that was RUNNING. A tick that throws in the
// Fallback must not leave the Sequence parked on it (#387).
constexpr char kPlainSequenceThrowTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <Sequence>
      <GetParameterBool param="explode" value="{explode}"/>
      <Fallback>
        <CheckBool value="{explode}" expected="false"/>
        <SetBlackboard output_key="anolis.bt_service_context" value="not-a-service-context"/>
      </Fallback>
    </Sequence>
  </BehaviorTree>
</root>
)";

}  // namespace

// #387: a tick exception halts the tree, so the next AUTO entry ticks from the
// root. Without the halt the Sequence resumes at the Fallback, skips the
// re-read of "explode", and throws again although the cause has cleared.
TEST(BTRuntimeTest, AutoReentryAfterTickExceptionTicksFromRoot) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, true));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-plain-reenter", kPlainSequenceThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(parameter_manager.set("explode", false, err)) << err;

    const auto ticks_before = runtime.get_health().total_ticks;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] {
        return runtime.get_health().total_ticks > ticks_before + 2 || mode_manager.current_mode() != RuntimeMode::AUTO;
    }));
    EXPECT_EQ(RuntimeMode::AUTO, mode_manager.current_mode())
        << "re-entering AUTO rethrew: " << runtime.status().last_error;
    EXPECT_EQ(0U, runtime.get_health().error_count);
    EXPECT_EQ(AutomationStatus::Running, runtime.status().status);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// #387: entering AUTO starts a new run, so the previous run's stall count and
// last error do not carry into it. The first run stalls (every tick an
// ordinary FAILURE) and then throws; the second only fails ordinarily.
TEST(BTRuntimeTest, EnteringAutoClearsStallCountAndLastError) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("explode", ParameterType::BOOL, false));
    ASSERT_TRUE(parameter_manager.define("pass", ParameterType::BOOL, false));

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-bt-run-reset", kConditionalThrowTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);

    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return runtime.status().status == AutomationStatus::Blocked; }));
    ASSERT_TRUE(parameter_manager.set("explode", true, err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));
    ASSERT_GT(runtime.get_health().ticks_since_progress, 10U);
    ASSERT_FALSE(runtime.status().last_error.empty());

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(parameter_manager.set("explode", false, err)) << err;

    const auto ticks_before = runtime.get_health().total_ticks;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks > ticks_before; }));

    // One snapshot: every tick of the new run is a FAILURE, so the stall count
    // equals the ticks this run has made, and nothing from the first.
    const auto health = runtime.get_health();
    EXPECT_EQ(health.total_ticks - ticks_before, health.ticks_since_progress);
    EXPECT_EQ("", health.last_error);
    EXPECT_EQ("", runtime.status().last_error);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

#ifndef _WIN32
namespace {

// Holds the RunJournal's mutex while it lives, so a test can tell which threads
// wait on a journal write. list_events reads its events file under that mutex,
// and opening a FIFO for reading blocks until a writer opens the other end.
class JournalLock {
public:
    JournalLock(anolis::runs::RunJournal& journal, const std::filesystem::path& data_dir)
        : fifo_(data_dir / "runs" / "lock.events.jsonl") {
        if (::mkfifo(fifo_.c_str(), 0600) != 0) {
            return;
        }
        reader_ = std::thread([&journal] { (void)journal.list_events("lock", 1, 0); });
        // Returns once the reader has opened its end, which it does with the
        // journal mutex held.
        writer_.open(fifo_);
    }
    ~JournalLock() { release(); }
    JournalLock(const JournalLock&) = delete;
    JournalLock& operator=(const JournalLock&) = delete;

    bool held() const { return writer_.is_open(); }
    void release() {
        if (writer_.is_open()) {
            writer_.close();
        }
        if (reader_.joinable()) {
            reader_.join();
        }
    }

private:
    std::filesystem::path fifo_;
    std::thread reader_;
    std::ofstream writer_;
};

std::filesystem::path unique_data_dir() {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("anolis-bt-journal-" + std::to_string(nonce));
    std::filesystem::create_directories(dir);
    return dir;
}

}  // namespace
#endif

// #282: a tick exception's FAULT transition is journaled behind the fault that
// caused it, and the tick thread does not wait on the journal to make it.
TEST(BTRuntimeTest, TickFaultJournalsCauseBeforeModeChange) {
#ifdef _WIN32
    GTEST_SKIP() << "holds the journal mutex with a POSIX FIFO";
#else
    using namespace anolis::automation;
    using anolis::runs::RunEventCategory;
    const auto dir = unique_data_dir();
    anolis::runs::RunJournal journal(dir, "rt1", 100);
    std::string err;
    ASSERT_TRUE(journal.initialize(err)) << err;
    const auto opened = journal.open(anolis::runs::RunOpenSpec{}, std::nullopt);
    ASSERT_TRUE(opened.ok) << opened.error;

    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);

    // Wired as Runtime wires them.
    runtime.set_fault_sink([&journal](const std::string& locus, const std::string& message, int64_t occurred_at) {
        journal.enqueue_fault(locus, message, static_cast<uint64_t>(occurred_at));
    });
    mode_manager.on_commit([&](RuntimeMode prev, RuntimeMode next) {
        journal.record_mode_change(mode_to_string(prev), mode_to_string(next));
    });
    mode_manager.on_mode_change([&](RuntimeMode, RuntimeMode) {
        if (!runtime.on_tick_thread()) {
            journal.write_queued();
        }
    });
    std::atomic<bool> fault_dispatched{false};
    mode_manager.on_mode_change([&](RuntimeMode, RuntimeMode next) {
        if (next == RuntimeMode::FAULT) {
            fault_dispatched = true;
        }
    });

    const auto tree_path = write_tree_file("anolis-bt-journal-order", kThrowingTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;

    {
        JournalLock lock(journal, dir);
        ASSERT_TRUE(lock.held());
        ASSERT_TRUE(runtime.start(err)) << err;
        EXPECT_TRUE(wait_for([&] { return fault_dispatched.load(); }))
            << "the tick thread waited on the journal while dispatching its FAULT transition";
    }

    std::optional<uint64_t> fault_seq;
    std::optional<uint64_t> mode_seq;
    ASSERT_TRUE(wait_for([&] {
        for (const auto& ev : journal.list_events(opened.run.run_id, 100, 0)) {
            if (ev.category == RunEventCategory::AutomationFault) {
                fault_seq = ev.sequence;
            } else if (ev.category == RunEventCategory::ModeChange && ev.payload.value("new_mode", "") == "FAULT") {
                mode_seq = ev.sequence;
            }
        }
        return fault_seq.has_value() && mode_seq.has_value();
    })) << "the fault or the FAULT mode change never reached the journal";
    EXPECT_LT(*fault_seq, *mode_seq) << "the FAULT transition sorts before the fault that caused it";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
    std::filesystem::remove_all(dir, ec);
#endif
}

// #282: a mode change from any other thread (an HTTP request's) stays
// synchronous: set_mode returns only after the event is in the journal.
TEST(BTRuntimeTest, NonTickModeChangeJournalsSynchronously) {
#ifdef _WIN32
    GTEST_SKIP() << "holds the journal mutex with a POSIX FIFO";
#else
    using namespace anolis::automation;
    using anolis::runs::RunEventCategory;
    const auto dir = unique_data_dir();
    anolis::runs::RunJournal journal(dir, "rt1", 100);
    std::string err;
    ASSERT_TRUE(journal.initialize(err)) << err;
    const auto opened = journal.open(anolis::runs::RunOpenSpec{}, std::nullopt);
    ASSERT_TRUE(opened.ok) << opened.error;

    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    ASSERT_TRUE(parameter_manager.define("temp_setpoint", ParameterType::DOUBLE, 25.0));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    mode_manager.on_commit([&](RuntimeMode prev, RuntimeMode next) {
        journal.record_mode_change(mode_to_string(prev), mode_to_string(next));
    });
    mode_manager.on_mode_change([&](RuntimeMode, RuntimeMode) {
        if (!runtime.on_tick_thread()) {
            journal.write_queued();
        }
    });

    // A running tick thread, so the check is against that thread, not against
    // whether the engine runs.
    const auto tree_path = write_tree_file("anolis-bt-journal-sync", kSimpleTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    ASSERT_TRUE(runtime.start(err)) << err;

    std::atomic<bool> returned{false};
    std::thread request;
    {
        JournalLock lock(journal, dir);
        ASSERT_TRUE(lock.held());
        request = std::thread([&] {
            std::string set_err;
            (void)mode_manager.set_mode(RuntimeMode::IDLE, set_err);
            returned = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_FALSE(returned.load()) << "set_mode returned before its mode change was journaled";
    }
    request.join();

    // No polling: the write happened before set_mode returned.
    bool found = false;
    for (const auto& ev : journal.list_events(opened.run.run_id, 100, 0)) {
        if (ev.category == RunEventCategory::ModeChange && ev.payload.value("new_mode", "") == "IDLE") {
            found = true;
        }
    }
    EXPECT_TRUE(found) << "the MANUAL -> IDLE mode change was not in the journal when set_mode returned";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
    std::filesystem::remove_all(dir, ec);
#endif
}

// Pins the C++ AutomationStatus -> wire-string mapping. The wire side
// (execution_status enum in runtime-http.openapi.v0.yaml) is validated against a
// live response by the runtime-http conformance check; this guards the C++ half
// so the two cannot drift silently.
TEST(AutomationStatusEnumTest, ToStringIsTotalAndMatchesWireEnum) {
    using anolis::automation::AutomationStatus;
    using anolis::automation::to_string;
    EXPECT_STREQ(to_string(AutomationStatus::Idle), "idle");
    EXPECT_STREQ(to_string(AutomationStatus::Running), "running");
    EXPECT_STREQ(to_string(AutomationStatus::Blocked), "blocked");
    EXPECT_STREQ(to_string(AutomationStatus::Failed), "failed");
    EXPECT_STREQ(to_string(AutomationStatus::Completed), "completed");
    EXPECT_STREQ(to_string(AutomationStatus::Unknown), "unknown");

    // The exact wire enum set (must equal execution_status in the OpenAPI contract).
    const std::set<std::string> wire_enum{"idle", "running", "blocked", "failed", "completed", "unknown"};
    std::set<std::string> mapped;
    for (auto s : {AutomationStatus::Idle, AutomationStatus::Running, AutomationStatus::Blocked,
                   AutomationStatus::Failed, AutomationStatus::Completed, AutomationStatus::Unknown}) {
        mapped.insert(to_string(s));
    }
    EXPECT_EQ(mapped, wire_enum);
}

namespace {

std::string single_node_tree(const std::string& node) {
    return R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    )" + node +
           R"(
  </BehaviorTree>
</root>
)";
}

}  // namespace

// #596: under on_terminal: stop a root that returns SUCCESS ends the run. No
// more ticks, and the status is completed until a new run.
TEST(BTRuntimeTest, StopOnTerminalReportsCompletedAndTicksNoMore) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    runtime.set_stop_on_terminal(true);
    const auto tree_path = write_tree_file("anolis-596-completed", single_node_tree("<AlwaysSuccess/>"));
    ASSERT_TRUE(runtime.load_tree(tree_path.string()));
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    ASSERT_TRUE(wait_for([&] { return runtime.status().status == AutomationStatus::Completed; }));
    const auto ticks = runtime.get_health().total_ticks;
    EXPECT_EQ(ticks, 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    EXPECT_EQ(runtime.get_health().total_ticks, ticks) << "the tree was ticked again after it completed";
    EXPECT_EQ(runtime.status().status, AutomationStatus::Completed);

    // Re-entering AUTO starts a new run, which ticks once and completes again.
    // The tick loop samples the mode once per period (100 ms at 10 Hz), so it
    // sees a new run only if it observes MANUAL first: wait past a period.
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    EXPECT_TRUE(wait_for([&] { return runtime.get_health().total_ticks == ticks + 1; }));
    EXPECT_TRUE(wait_for([&] { return runtime.status().status == AutomationStatus::Completed; }));

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

TEST(BTRuntimeTest, StopOnTerminalReportsFailedNotBlocked) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    runtime.set_stop_on_terminal(true);
    const auto tree_path = write_tree_file("anolis-596-failed", single_node_tree("<AlwaysFailure/>"));
    ASSERT_TRUE(runtime.load_tree(tree_path.string()));
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    ASSERT_TRUE(wait_for([&] { return runtime.status().status == AutomationStatus::Failed; }));
    // Past the >10-tick stall heuristic's window at 10 Hz: still failed, one tick.
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    EXPECT_EQ(runtime.status().status, AutomationStatus::Failed);
    EXPECT_EQ(runtime.get_health().total_ticks, 1u);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// The default re-ticks a terminal root, as before.
TEST(BTRuntimeTest, RepeatOnTerminalKeepsTicking) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    const auto tree_path = write_tree_file("anolis-596-repeat", single_node_tree("<AlwaysSuccess/>"));
    ASSERT_TRUE(runtime.load_tree(tree_path.string()));
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    EXPECT_TRUE(wait_for([&] { return runtime.get_health().total_ticks >= 3; }));
    EXPECT_EQ(runtime.status().status, AutomationStatus::Running);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

// anolis#678: a call the router refuses on every tick. `ghost0/pump0` is in no
// registry, so the router refuses each tick's call: no provider ghost0.
constexpr char kRefusedCallTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <CallDevice device_handle="ghost0/pump0" function_name="dose_on"/>
  </BehaviorTree>
</root>
)";

}  // namespace

// anolis#678: an automation whose device call is refused or fails, three times
// in a row (the default limit), faults the runtime: the engine-fault path
// enters FAULT, which runs the AUTO -> FAULT hooks that drive the safe state,
// and the reason names the call and its last error. Before, the tree was
// re-ticked forever and nothing said the calls were failing.
TEST(BTRuntimeTest, RepeatedCallFailuresDriveFaultNamingTheCall) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-678-refused", kRefusedCallTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }))
        << "the refused call kept the runtime in " << mode_to_string(mode_manager.current_mode());

    const auto health = runtime.get_health();
    EXPECT_NE(health.last_error.find("ghost0/pump0 dose_on"), std::string::npos) << health.last_error;
    EXPECT_NE(health.last_error.find("3 times in a row"), std::string::npos) << health.last_error;
    EXPECT_NE(health.last_error.find("Provider not found: ghost0"), std::string::npos) << health.last_error;
    // The first two failures were ordinary FAILURE ticks; the third faulted.
    EXPECT_EQ(2u, health.total_ticks);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

// anolis#806: args read from the blackboard that are not JSON. Every tick's
// CallDevice fails before any call goes out.
constexpr char kBadArgsTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <Sequence>
      <SetBlackboard output_key="pump_args" value="not json"/>
      <CallDevice device_handle="ghost0/pump0" function_name="dose_on" args="{pump_args}"/>
    </Sequence>
  </BehaviorTree>
</root>
)";

}  // namespace

// anolis#806: an args failure is a failed call, so it is counted like one and
// three in a row fault the runtime. Before, the node failed outside the
// accounting and the runtime stayed in AUTO, logging an error every tick.
TEST(BTRuntimeTest, RepeatedArgsFailuresDriveFault) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-806-bad-args", kBadArgsTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }))
        << "bad args kept the runtime in " << mode_to_string(mode_manager.current_mode());
    const auto health = runtime.get_health();
    EXPECT_NE(health.last_error.find("ghost0/pump0 dose_on"), std::string::npos) << health.last_error;
    EXPECT_NE(health.last_error.find("JSON parse error"), std::string::npos) << health.last_error;

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// anolis#678: entering AUTO starts a new run, so the count starts again: after
// a recovery through MANUAL, it takes another three failures to fault, not one.
TEST(BTRuntimeTest, EnteringAutoRestartsTheCallFailureCount) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto tree_path = write_tree_file("anolis-678-reentry", kRefusedCallTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));
    const auto ticks_at_first_fault = runtime.get_health().total_ticks;

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));

    EXPECT_EQ(ticks_at_first_fault + 2, runtime.get_health().total_ticks)
        << "a failure carried over from the previous run counted toward this one";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// anolis#678: each failed call is an automation_call_failed event and an entry
// in status()'s call_failures, so the operator sees the failures before the
// fault, not only the fault.
TEST(BTRuntimeTest, EachFailedCallEmitsAnEventAndIsCountedInStatus) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    const auto tree_path = write_tree_file("anolis-678-events", kRefusedCallTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    ASSERT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }));

    std::vector<uint64_t> counts;
    bool fault_seen = false;
    while (auto event = sub->try_pop()) {
        if (const auto* failed = std::get_if<anolis::events::AutomationCallFailedEvent>(&*event)) {
            EXPECT_EQ("ghost0/pump0", failed->device_handle);
            EXPECT_EQ("dose_on", failed->function);
            EXPECT_EQ("Provider not found: ghost0", failed->error);
            counts.push_back(failed->consecutive_failures);
        } else if (std::holds_alternative<anolis::events::AutomationFaultEvent>(*event)) {
            fault_seen = true;
        }
    }
    EXPECT_EQ((std::vector<uint64_t>{1, 2, 3}), counts);
    EXPECT_TRUE(fault_seen);

    const auto status = runtime.status();
    ASSERT_EQ(1u, status.call_failures.size());
    EXPECT_EQ("ghost0/pump0", status.call_failures[0].device_handle);
    EXPECT_EQ("dose_on", status.call_failures[0].function);
    EXPECT_EQ(3u, status.call_failures[0].consecutive_failures);
    EXPECT_EQ("Provider not found: ghost0", status.call_failures[0].last_error);
    EXPECT_GT(status.call_failures[0].last_failure_at_epoch_ms, 0);

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

namespace {

// How a call of the node `Write<uid>` ended.
anolis::automation::DeviceCallOutcome call_outcome(uint16_t uid, const std::string& device, const std::string& function,
                                                   bool success, const std::string& error,
                                                   const std::string& args = "{}") {
    return {device, function, success, error, uid, "Write" + std::to_string(uid), args};
}

}  // namespace

// anolis#678: the count is per device call and in a row: a success resets it,
// keeping the last error, and another call's failures do not add to it.
TEST(BTRuntimeTest, ASuccessResetsTheCallFailureCount) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);

    EXPECT_EQ("", runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", false, "brake engaged")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", false, "brake engaged")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", true, "")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(2, "bread0/dcmt0", "set_pwm", false, "other")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(2, "bread0/dcmt0", "set_pwm", false, "other")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", false, "brake engaged")));
    EXPECT_EQ("", runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", false, "brake engaged")));

    auto status = runtime.status();
    ASSERT_EQ(2u, status.call_failures.size());
    EXPECT_EQ(2u, status.call_failures[0].consecutive_failures);
    EXPECT_EQ(2u, status.call_failures[1].consecutive_failures);

    EXPECT_EQ(
        "automation call bread0/dcmt1 set_pwm failed 3 times in a row (node Write1, args {}); last error: brake "
        "engaged",
        runtime.record_call_result(call_outcome(1, "bread0/dcmt1", "set_pwm", false, "brake engaged")));

    EXPECT_EQ("", runtime.record_call_result(call_outcome(2, "bread0/dcmt0", "set_pwm", true, "")));
    status = runtime.status();
    EXPECT_EQ(0u, status.call_failures[1].consecutive_failures);
    EXPECT_EQ("other", status.call_failures[1].last_error);
}

// anolis#678: the limit is settable, down to 1, which faults on the first failure.
TEST(BTRuntimeTest, CallFailureLimitOfOneFaultsOnTheFirstFailure) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    runtime.set_max_consecutive_call_failures(1);

    EXPECT_EQ("automation call ghost0/pump0 dose_on failed once (node Write1, args {}); last error: refused",
              runtime.record_call_result(call_outcome(1, "ghost0/pump0", "dose_on", false, "refused")));
}

// anolis#1177: a node's failures add up to FAULT although another node's calls
// of the same function work. Only the node's own success sets its count back.
TEST(BTRuntimeTest, FailuresAtOneNodeAddUpWhileAnotherNodesCallsWork) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    const auto works = [&](uint16_t uid) {
        return runtime.record_call_result(call_outcome(uid, "sim0/t", "set_relay", true, ""));
    };
    const auto fails = [&](uint16_t uid, const std::string& args) {
        return runtime.record_call_result(call_outcome(uid, "sim0/t", "set_relay", false, "refused", args));
    };

    // Whatever the arguments: the node is what does not do its job.
    EXPECT_EQ("", fails(3, "a"));
    EXPECT_EQ("", works(2));
    EXPECT_EQ("", fails(3, "b"));
    EXPECT_EQ("", works(2));
    ASSERT_EQ(1U, runtime.status().call_failures.size()) << "one entry for a device and function, as before";
    EXPECT_EQ(0U, runtime.status().call_failures[0].consecutive_failures);
    EXPECT_EQ(
        "automation call sim0/t set_relay failed 3 times in a row at node Write3, args c; last error: "
        "refused",
        fails(3, "c"));
    EXPECT_EQ(1U, runtime.status().call_failures[0].consecutive_failures);

    // A node that works in between never gets there.
    EXPECT_EQ("", works(3));
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ("", fails(3, "bad"));
        EXPECT_EQ("", works(3));
    }
    // Failures of different nodes in a row still count together.
    EXPECT_EQ("", fails(4, "x"));
    EXPECT_EQ("", fails(5, "x"));
    EXPECT_NE("", fails(6, "x"));
}

// anolis#1177: a tree can send any text, so what is shown of it is bounded,
// never ends inside a character and stays on one line.
TEST(BTRuntimeTest, AFaultReasonShowsLongArgumentsCut) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    runtime.set_max_consecutive_call_failures(1);

    // The 160th byte is the first half of a two-byte character, given as bytes
    // since MSVC would store the character in the system's code page.
    const std::string start(159, 'x');
    const auto reason = [&](const std::string& args) {
        return runtime.record_call_result(call_outcome(1, "d", "f", false, "no", args));
    };
    EXPECT_EQ("automation call d f failed once (node Write1, args " + start + "... (100161 bytes)); last error: no",
              reason(start + "\xc3\xa9" + std::string(100000, 'y')));
    EXPECT_EQ("automation call d f failed 2 times in a row (node Write1); last error: no", reason(""));
    EXPECT_EQ("automation call d f failed 3 times in a row (node Write1, args {  \"a\": 1 [31m}); last error: no",
              reason("{\n\t\"a\": 1\x1b[31m}"));
}

namespace {

// Loads `xml` into a fresh BTRuntime and returns the outcome (#805).
anolis::automation::LoadOutcome load_tree_xml(const std::string& stem, const std::string& xml) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    const auto path = write_tree_file(stem, xml);
    auto outcome = runtime.load(AutomationDefinitionRef{path.string()});
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return outcome;
}

std::string one_node_tree(const std::string& attribute) {
    return R"(<root BTCPP_format="4" main_tree_to_execute="Main"><BehaviorTree ID="Main">)"
           R"(<AlwaysSuccess name="guarded" )" +
           attribute + R"(/></BehaviorTree></root>)";
}

}  // namespace

// #805: BehaviorTree.CPP stores an underscore attribute it does not know and
// ignores it, so a misspelt guard on a node did nothing. The load refuses it,
// naming the node and the attribute.
TEST(BTRuntimeUnknownAttributeTest, AMisspeltPreconditionIsRefused) {
    const auto outcome = load_tree_xml("anolis-bt-skipif", one_node_tree(R"(_skipif="true")"));
    EXPECT_FALSE(outcome.ok);
    EXPECT_NE(outcome.error.find("_skipif"), std::string::npos) << outcome.error;
    EXPECT_NE(outcome.error.find("guarded"), std::string::npos) << outcome.error;
}

// A newer BehaviorTree.CPP's condition, which the linked 4.9.0 does not run.
// Linking 4.11 or later, which runs _onlyIf, turns this red on purpose.
TEST(BTRuntimeUnknownAttributeTest, AConditionTheLinkedVersionLacksIsRefused) {
    const auto outcome = load_tree_xml("anolis-bt-onlyif", one_node_tree(R"(_onlyIf="false")"));
    EXPECT_FALSE(outcome.ok);
    EXPECT_NE(outcome.error.find("_onlyIf"), std::string::npos) << outcome.error;
}

TEST(BTRuntimeUnknownAttributeTest, AnAttributeInsideASubTreeIsRefused) {
    const std::string xml = R"(<root BTCPP_format="4" main_tree_to_execute="Main">)"
                            R"(<BehaviorTree ID="Main"><SubTree ID="Inner"/></BehaviorTree>)"
                            R"(<BehaviorTree ID="Inner"><AlwaysSuccess name="deep" _sucessIf="true"/></BehaviorTree>)"
                            R"(</root>)";
    const auto outcome = load_tree_xml("anolis-bt-subtree-attr", xml);
    EXPECT_FALSE(outcome.ok);
    EXPECT_NE(outcome.error.find("_sucessIf"), std::string::npos) << outcome.error;
    EXPECT_NE(outcome.error.find("deep"), std::string::npos) << outcome.error;
}

// A tree saved by BehaviorTree.CPP with its metadata, which adds _uid and, on
// a SubTree, _fullpath, loads again: why the check allows those two.
TEST(BTRuntimeUnknownAttributeTest, ATreeSavedWithMetadataLoads) {
    BT::BehaviorTreeFactory factory;
    const auto saved = BT::WriteTreeToXML(
        factory.createTreeFromText(R"(<root BTCPP_format="4" main_tree_to_execute="Main">)"
                                   R"(<BehaviorTree ID="Main"><SubTree ID="Inner"/></BehaviorTree>)"
                                   R"(<BehaviorTree ID="Inner"><AlwaysSuccess/></BehaviorTree></root>)"),
        true, false);
    ASSERT_NE(saved.find("_uid="), std::string::npos) << saved;
    ASSERT_NE(saved.find("_fullpath="), std::string::npos) << saved;
    // The writer leaves out main_tree_to_execute, which a file with two trees
    // needs to load at all.
    std::string loadable = saved;
    const auto root_at = loadable.find("<root");
    ASSERT_NE(root_at, std::string::npos) << saved;
    loadable.insert(root_at + 5, R"( main_tree_to_execute="Main")");
    const auto outcome = load_tree_xml("anolis-bt-saved-metadata", loadable);
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

// BehaviorTree.CPP removes its own conditions before the check sees a node's
// attributes, so these load because it runs them; _description and _uid load
// because the check allows them.
TEST(BTRuntimeUnknownAttributeTest, TheAllowedAttributesLoad) {
    for (const std::string attribute :
         {R"(_skipIf="false")", R"(_failureIf="false")", R"(_successIf="false")", R"(_while="true")",
          R"(_onSuccess="x:=1")", R"(_onFailure="x:=1")", R"(_onHalted="x:=1")", R"(_post="x:=1")",
          R"(_description="what it does")", R"(_uid="7")"}) {
        const auto outcome = load_tree_xml("anolis-bt-allowed", one_node_tree(attribute));
        EXPECT_TRUE(outcome.ok) << attribute << ": " << outcome.error;
    }
    const std::string autoremap = R"(<root BTCPP_format="4" main_tree_to_execute="Main">)"
                                  R"(<BehaviorTree ID="Main"><SubTree ID="Inner" _autoremap="true"/></BehaviorTree>)"
                                  R"(<BehaviorTree ID="Inner"><AlwaysSuccess/></BehaviorTree></root>)";
    const auto outcome = load_tree_xml("anolis-bt-autoremap", autoremap);
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

namespace {

// Loads a one-node tree into a runtime that declares a double parameter
// `setpoint`, a bool parameter `flag` and an int64 parameter `count`, and
// checks it against provider ids {sim0} (#808).
anolis::automation::BTRuntime::ConfigCheck check_one_node(const std::string& node) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    EXPECT_TRUE(parameter_manager.define("setpoint", ParameterType::DOUBLE, 25.0));
    EXPECT_TRUE(parameter_manager.define("flag", ParameterType::BOOL, false));
    EXPECT_TRUE(parameter_manager.define("count", ParameterType::INT64, int64_t{3}));
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    const auto path = write_tree_file("anolis-bt-config-check", R"(<root BTCPP_format="4"><BehaviorTree ID="Main">)" +
                                                                    node + "</BehaviorTree></root>");
    const auto outcome = runtime.load(AutomationDefinitionRef{path.string()});
    EXPECT_TRUE(outcome.ok) << outcome.error;
    auto check = runtime.check_against_config({"sim0"});
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return check;
}

bool mentions(const anolis::automation::BTRuntime::ConfigCheck& check, const std::string& text) {
    for (const auto& refusal : check.refusals) {
        if (refusal.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST(BTRuntimeConfigCheckTest, AnUndeclaredParameterIsRefused) {
    const auto check = check_one_node(R"(<GetParameter param="not_declared" value="{v}"/>)");
    ASSERT_EQ(1U, check.refusals.size());
    EXPECT_TRUE(mentions(check, "not_declared"));
}

TEST(BTRuntimeConfigCheckTest, AParameterOfTheWrongTypeIsRefused) {
    EXPECT_TRUE(mentions(check_one_node(R"(<GetParameter param="flag" value="{v}"/>)"), "flag"));
    EXPECT_TRUE(mentions(check_one_node(R"(<GetParameterBool param="setpoint" value="{v}"/>)"), "setpoint"));
    EXPECT_TRUE(mentions(check_one_node(R"(<GetParameterInt64 param="setpoint" value="{v}"/>)"), "setpoint"));
}

TEST(BTRuntimeConfigCheckTest, DeclaredParametersOfTheRightTypePass) {
    EXPECT_TRUE(check_one_node(R"(<GetParameter param="setpoint" value="{v}"/>)").refusals.empty());
    EXPECT_TRUE(check_one_node(R"(<GetParameter param="count" value="{v}"/>)").refusals.empty())
        << "GetParameter reads an int64 too";
    EXPECT_TRUE(check_one_node(R"(<GetParameterInt64 param="count" value="{v}"/>)").refusals.empty());
    EXPECT_TRUE(check_one_node(R"(<GetParameterBool param="flag" value="{v}"/>)").refusals.empty());
}

TEST(BTRuntimeConfigCheckTest, ADeviceOfAnUndeclaredProviderIsRefused) {
    for (const std::string node : {R"(<CallDevice device_handle="ghost0/dev" function_name="f"/>)",
                                   R"(<ReadSignal device_handle="ghost0/dev" signal_id="s" value="{v}"/>)",
                                   R"(<CheckQuality device_handle="ghost0/dev" signal_id="s"/>)"}) {
        EXPECT_TRUE(mentions(check_one_node(node), "device_handle 'ghost0/dev' names no provider in providers[]"))
            << node;
    }
    for (const std::string handle : {"nodevice", "/dev", "sim0/"}) {
        EXPECT_TRUE(mentions(check_one_node(R"(<CallDevice device_handle=")" + handle + R"(" function_name="f"/>)"),
                             "is not provider_id/device_id"))
            << handle;
    }
    EXPECT_TRUE(check_one_node(R"(<CallDevice device_handle="sim0/dev" function_name="f"/>)").refusals.empty());
}

TEST(BTRuntimeConfigCheckTest, BlackboardPortsAreCountedNotChecked) {
    const auto check = check_one_node(R"(<Sequence><GetParameter param="{name}" value="{v}"/>)"
                                      R"(<CallDevice device_handle="{handle}" function_name="f"/></Sequence>)");
    EXPECT_TRUE(check.refusals.empty());
    EXPECT_EQ(2, check.unchecked_ports);
}

namespace {

std::string main_tree(const std::string& body, const std::string& more_trees = "") {
    return R"(<root BTCPP_format="4" main_tree_to_execute="Main"><BehaviorTree ID="Main">)" + body + "</BehaviorTree>" +
           more_trees + "</root>";
}

bool refused_naming(const anolis::automation::LoadOutcome& outcome, const std::string& node, const std::string& name) {
    // The node is named by its full path, which ends in its name.
    return !outcome.ok && outcome.error.find(node + "' (") != std::string::npos &&
           outcome.error.find("reads '" + name + "'") != std::string::npos;
}

}  // namespace

// #809: a condition that reads a name nothing sets loaded, and its first tick
// threw, which the runtime turns into FAULT. The load refuses it, naming the
// node and the name; behind an initialiser the same tree loads and runs.
TEST(BTRuntimeScriptNameTest, AConditionReadingANameNothingSetsIsRefused) {
    const std::string unset = main_tree(R"(<AlwaysSuccess name="heater" _skipIf="!heater_on"/>)");
    BT::BehaviorTreeFactory factory;
    EXPECT_ANY_THROW(factory.createTreeFromText(unset).tickOnce()) << "BehaviorTree.CPP alone throws at tick";
    EXPECT_TRUE(refused_naming(load_tree_xml("anolis-bt-809-unset", unset), "heater", "heater_on"));

    const std::string initialised = main_tree(
        R"(<Sequence><Script code="heater_on := false"/><AlwaysSuccess name="heater" _skipIf="!heater_on"/></Sequence>)");
    EXPECT_EQ(BT::NodeStatus::SUCCESS, factory.createTreeFromText(initialised).tickOnce());
    const auto outcome = load_tree_xml("anolis-bt-809-initialised", initialised);
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

TEST(BTRuntimeScriptNameTest, ANameAnOutputPortWritesLoads) {
    for (const std::string writer :
         {R"(<BuildArgsJson json="{level}"/>)", R"(<SetBlackboard value="3" output_key="level"/>)"}) {
        const auto outcome =
            load_tree_xml("anolis-bt-809-port",
                          main_tree("<Sequence>" + writer + R"(<ScriptCondition code="level != ''"/></Sequence>)"));
        EXPECT_TRUE(outcome.ok) << writer << ": " << outcome.error;
    }
}

// SetBlackboard reads output_key as the name of the entry it writes, so
// output_key="{level}" writes nothing called level: it reads the name from
// level, which is empty, and throws at tick.
TEST(BTRuntimeScriptNameTest, SetBlackboardWithABlackboardKeyDoesNotSetIt) {
    const std::string xml = main_tree(
        R"(<Sequence><SetBlackboard value="3" output_key="{level}"/><ScriptCondition name="check" code="level > 0"/></Sequence>)");
    BT::BehaviorTreeFactory factory;
    EXPECT_ANY_THROW(factory.createTreeFromText(xml).tickOnce()) << "BehaviorTree.CPP alone throws at tick";
    EXPECT_TRUE(refused_naming(load_tree_xml("anolis-bt-809-setbb-key", xml), "check", "level"));
}

// A literal on a SubTree port is written into the SubTree's blackboard when
// the tree is built, so a script inside reads a set name.
TEST(BTRuntimeScriptNameTest, ALiteralOnASubTreePortLoads) {
    const std::string xml =
        main_tree(R"(<SubTree ID="Inner" setpoint="37"/>)",
                  R"(<BehaviorTree ID="Inner"><ScriptCondition code="setpoint > 0"/></BehaviorTree>)");
    BT::BehaviorTreeFactory factory;
    EXPECT_EQ(BT::NodeStatus::SUCCESS, factory.createTreeFromText(xml).tickOnce());
    const auto outcome = load_tree_xml("anolis-bt-809-subtree-literal", xml);
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

TEST(BTRuntimeScriptNameTest, APreconditionReadingANameNothingSetsIsRefused) {
    EXPECT_TRUE(refused_naming(
        load_tree_xml("anolis-bt-809-precondition",
                      main_tree(R"(<Precondition name="gate" if="armed"><AlwaysSuccess/></Precondition>)")),
        "gate", "armed"));
}

// An entry a port declares exists from the build, so '=' may assign it
// without ':=', and a later read of it is of a set name.
TEST(BTRuntimeScriptNameTest, AnAssignmentToAnExistingEntrySetsIt) {
    const auto outcome =
        load_tree_xml("anolis-bt-809-existing",
                      main_tree(R"(<Sequence><Script code="fn = 'set'"/><ScriptCondition code="fn == 'set'"/>)"
                                R"(<CallDevice device_handle="sim0/d" function_name="{fn}"/></Sequence>)"));
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

TEST(BTRuntimeScriptNameTest, AssignmentToANameNothingCreatesIsRefused) {
    EXPECT_TRUE(
        refused_naming(load_tree_xml("anolis-bt-809-assign", main_tree(R"(<Script name="count" code="total = 1"/>)")),
                       "count", "total"))
        << "'=' needs the entry to exist; ':=' creates it";
    EXPECT_TRUE(load_tree_xml("anolis-bt-809-create", main_tree(R"(<Script code="total := 0; total = 1"/>)")).ok);
    EXPECT_TRUE(refused_naming(
        load_tree_xml("anolis-bt-809-post", main_tree(R"(<AlwaysSuccess name="tally" _onSuccess="total += 1"/>)")),
        "tally", "total"));
}

// A name a port writes in the main tree is not seen in a SubTree that does
// not remap it, where BehaviorTree.CPP reports "Variable not found" at tick;
// with _autoremap it is, and a root name (@) is seen from any SubTree.
TEST(BTRuntimeScriptNameTest, ASubTreeSeesOnlyTheNamesItsBlackboardReaches) {
    const std::string inner =
        R"(<BehaviorTree ID="Inner"><ScriptCondition name="check" code="level != ''"/></BehaviorTree>)";
    const std::string writer = R"(<BuildArgsJson json="{level}"/>)";
    EXPECT_TRUE(
        refused_naming(load_tree_xml("anolis-bt-809-isolated",
                                     main_tree("<Sequence>" + writer + R"(<SubTree ID="Inner"/></Sequence>)", inner)),
                       "check", "level"));
    EXPECT_TRUE(
        load_tree_xml("anolis-bt-809-autoremap",
                      main_tree("<Sequence>" + writer + R"(<SubTree ID="Inner" _autoremap="true"/></Sequence>)", inner))
            .ok);
    EXPECT_TRUE(load_tree_xml("anolis-bt-809-root",
                              main_tree(R"(<Sequence><Script code="@flag := true"/><SubTree ID="Deep"/></Sequence>)",
                                        R"(<BehaviorTree ID="Deep"><ScriptCondition code="@flag"/></BehaviorTree>)"))
                    .ok);
}

// A script given through a SubTree port is read from the literal that built
// it: the names it creates count, and the names it reads are checked.
TEST(BTRuntimeScriptNameTest, AScriptPassedIntoASubTreeIsRead) {
    const std::string creates = main_tree(
        R"(<SubTree ID="Inner" code="y := 1"/>)",
        R"(<BehaviorTree ID="Inner"><Sequence><Script code="{code}"/><ScriptCondition code="y > 0"/></Sequence></BehaviorTree>)");
    BT::BehaviorTreeFactory factory;
    EXPECT_EQ(BT::NodeStatus::SUCCESS, factory.createTreeFromText(creates).tickOnce());
    const auto outcome = load_tree_xml("anolis-bt-809-passed-creates", creates);
    EXPECT_TRUE(outcome.ok) << outcome.error;

    const std::string reads =
        main_tree(R"(<SubTree ID="Inner" code="nope > 1"/>)",
                  R"(<BehaviorTree ID="Inner"><ScriptCondition name="check" code="{code}"/></BehaviorTree>)");
    EXPECT_ANY_THROW(factory.createTreeFromText(reads).tickOnce()) << "BehaviorTree.CPP alone throws at tick";
    EXPECT_TRUE(refused_naming(load_tree_xml("anolis-bt-809-passed-reads", reads), "check", "nope"));
}

namespace {

// The form Groot2 1.10.0 saves with default preferences (#818): every port a
// node's model declares with no default, or an empty one, that the node
// leaves out is written as attr="".
std::string groot2_default_save(const std::string& xml) {
    BT::BehaviorTreeFactory factory;
    factory.registerNodeType<anolis::automation::ReadSignalNode>("ReadSignal");
    factory.registerNodeType<anolis::automation::CallDeviceNode>("CallDevice");
    factory.registerNodeType<anolis::automation::CheckQualityNode>("CheckQuality");
    factory.registerNodeType<anolis::automation::GetParameterNode>("GetParameter");
    factory.registerNodeType<anolis::automation::GetParameterBoolNode>("GetParameterBool");
    factory.registerNodeType<anolis::automation::GetParameterInt64Node>("GetParameterInt64");
    factory.registerNodeType<anolis::automation::CheckBoolNode>("CheckBool");
    factory.registerNodeType<anolis::automation::PeriodicPulseWindowNode>("PeriodicPulseWindow");
    factory.registerNodeType<anolis::automation::RequestedPulseWindowNode>("RequestedPulseWindow");
    factory.registerNodeType<anolis::automation::EmitOnChangeOrIntervalNode>("EmitOnChangeOrInterval");
    factory.registerNodeType<anolis::automation::BuildArgsJsonNode>("BuildArgsJson");
    tinyxml2::XMLDocument doc;
    EXPECT_EQ(tinyxml2::XML_SUCCESS, doc.Parse(xml.c_str()));
    std::function<void(tinyxml2::XMLElement&)> fill = [&](tinyxml2::XMLElement& parent) {
        for (auto* element = parent.FirstChildElement(); element != nullptr; element = element->NextSiblingElement()) {
            if (const auto manifest = factory.manifests().find(element->Name());
                manifest != factory.manifests().end()) {
                for (const auto& [port, info] : manifest->second.ports) {
                    if (info.defaultValueString().empty() && element->Attribute(port.c_str()) == nullptr) {
                        element->SetAttribute(port.c_str(), "");
                    }
                }
            }
            fill(*element);
        }
    };
    for (auto* tree = doc.RootElement()->FirstChildElement("BehaviorTree"); tree != nullptr;
         tree = tree->NextSiblingElement("BehaviorTree")) {
        fill(*tree);
    }
    tinyxml2::XMLPrinter printer;
    doc.Print(&printer);
    return printer.CStr();
}

// Loads `xml` into a fresh BTRuntime and ticks it once; "" when it does not load.
std::string load_and_tick(const std::string& stem, const std::string& xml) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);
    const auto path = write_tree_file(stem, xml);
    const auto outcome = runtime.load(AutomationDefinitionRef{path.string()});
    std::string status;
    if (outcome.ok) {
        status = BT::toStr(runtime.tick());
    } else {
        ADD_FAILURE() << outcome.error;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return status;
}

}  // namespace

// #818: Groot2's default save writes arg1_bool="", which BehaviorTree.CPP
// cannot convert, and an empty argN_str beside an argN_num,
// which is two value sources. Saved that way the tree loads and the window
// and the arguments come out as they did before the save.
TEST(BTRuntimeGroot2SaveTest, ATreeSavedWithItsEmptyPortsRunsTheSame) {
    const std::string original = main_tree(
        R"(<Sequence>)"
        R"(<BuildArgsJson arg1_name="pwm" arg1_type="double" arg1_num="40" arg2_name="brake" arg2_bool="false" json="{args}"/>)"
        R"(<PeriodicPulseWindow interval_s="60" pulse_s="60" active="{on}"/>)"
        R"(<ScriptCondition code="on"/>)"
        R"(<ScriptCondition code="args == '{&quot;brake&quot;:false,&quot;pwm&quot;:40.0}'"/>)"
        R"(</Sequence>)");
    const std::string saved = groot2_default_save(original);
    ASSERT_NE(saved.find(R"(arg1_bool="")"), std::string::npos) << saved;
    ASSERT_NE(saved.find(R"(arg1_str="")"), std::string::npos) << saved;
    EXPECT_EQ("SUCCESS", load_and_tick("anolis-bt-818-original", original));
    EXPECT_EQ("SUCCESS", load_and_tick("anolis-bt-818-saved", saved));
}

TEST(BTRuntimeGroot2SaveTest, EveryTreeInTheRepoLoadsInItsDefaultSaveForm) {
    const std::filesystem::path source(ANOLIS_SOURCE_DIR);
    int trees = 0;
    for (const auto& dir :
         {source / "tests/integration/fixtures/behaviors", source / "tools/derived-signals/tree-probe"}) {
        for (const auto& file : std::filesystem::directory_iterator(dir)) {
            if (file.path().extension() != ".xml") {
                continue;
            }
            std::ifstream in(file.path());
            const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            const auto original = load_tree_xml("anolis-bt-818-repo", xml);
            ASSERT_TRUE(original.ok) << file.path() << ": " << original.error;
            const auto saved = load_tree_xml("anolis-bt-818-repo-saved", groot2_default_save(xml));
            EXPECT_TRUE(saved.ok) << file.path() << ": " << saved.error;
            ++trees;
        }
    }
    EXPECT_GE(trees, 5) << "the fixture trees were not found";
}

// "" cannot mean a default that is not empty, so the load refuses it.
TEST(BTRuntimeGroot2SaveTest, AnEmptyPortWithADefaultIsRefused) {
    const auto outcome = load_tree_xml(
        "anolis-bt-818-default", main_tree(R"(<PeriodicPulseWindow name="dosing" interval_s="" active="{on}"/>)"));
    EXPECT_FALSE(outcome.ok);
    EXPECT_NE(outcome.error.find("dosing"), std::string::npos) << outcome.error;
    EXPECT_NE(outcome.error.find("interval_s"), std::string::npos) << outcome.error;
    EXPECT_NE(outcome.error.find("'60'"), std::string::npos) << outcome.error;
}

// Read from what is registered, so a node added there is held to it as well:
// an empty optional port of any Anolis node is dropped, or refused when its
// default is not empty. Only an input shows which, and one of type string with
// no default does not.
TEST(BTRuntimeGroot2SaveTest, EveryRegisteredNodeHasItsEmptyInputsRead) {
    BT::BehaviorTreeFactory factory;
    anolis::automation::register_nodes(factory);
    int refused = 0;
    int dropped = 0;
    for (const auto& [type, manifest] : factory.manifests()) {
        if (factory.builtinNodes().contains(type)) {
            continue;
        }
        for (const auto& [port, info] : manifest.ports) {
            const bool required = port == "value" || port == "request";
            if (info.direction() == BT::PortDirection::OUTPUT || required) {
                continue;
            }
            const std::string node = "<" + type + " " + port + "=\"\"/>";
            if (!info.defaultValueString().empty()) {
                const auto outcome = load_tree_xml("anolis-bt-817-default", main_tree(node));
                EXPECT_NE(outcome.error.find("that port's default is"), std::string::npos)
                    << node << ": " << outcome.error;
                ++refused;
            } else if (info.type() != typeid(std::string)) {
                const auto outcome = load_tree_xml("anolis-bt-817-typed", main_tree(node));
                EXPECT_TRUE(outcome.ok) << node << ": " << outcome.error;
                ++dropped;
            }
        }
    }
    EXPECT_GT(refused, 0);
    EXPECT_GT(dropped, 0);
}

// The cost: an empty argN_str is the port left out, so a lone one is a slot
// with a name and no value, which BuildArgsJson refuses. It gave {"p":""}.
TEST(BTRuntimeGroot2SaveTest, ALoneEmptyStringArgumentIsAMissingValue) {
    EXPECT_EQ("FAILURE", load_and_tick("anolis-bt-818-lone-str",
                                       main_tree(R"(<BuildArgsJson arg1_name="p" arg1_str="" json="{j}"/>)")));
    EXPECT_EQ("SUCCESS",
              load_and_tick("anolis-bt-818-bb-str",
                            main_tree(R"(<Sequence><Script code="empty := ''"/>)"
                                      R"(<BuildArgsJson arg1_name="p" arg1_str="{empty}" json="{j}"/>)"
                                      R"(<ScriptCondition code="j == '{&quot;p&quot;:&quot;&quot;}'"/></Sequence>)")))
        << "an empty string from the blackboard is still an argument";
}

// The rewritten tree is parsed from text, where BehaviorTree.CPP would read a
// relative <include> against the working directory; it still resolves
// against the tree's own directory.
TEST(BTRuntimeGroot2SaveTest, ARelativeIncludeStillResolvesInARewrittenTree) {
    const auto included =
        write_tree_file("anolis-bt-818-included",
                        R"(<root BTCPP_format="4"><BehaviorTree ID="Inner"><AlwaysSuccess/></BehaviorTree></root>)");
    const std::string xml = R"(<root BTCPP_format="4" main_tree_to_execute="Main"><include path=")" +
                            included.filename().string() +
                            R"("/><BehaviorTree ID="Main"><Sequence><BuildArgsJson arg1_bool="" json="{j}"/>)"
                            R"(<SubTree ID="Inner"/></Sequence></BehaviorTree></root>)";
    EXPECT_EQ("SUCCESS", load_and_tick("anolis-bt-818-include", xml));
    std::error_code ec;
    std::filesystem::remove(included, ec);
}

// Only Anolis nodes are read this way. BehaviorTree.CPP's own nodes keep an
// empty attribute as written: SetBlackboard value="" sets an empty string,
// Script code="" loads, where dropped it would be a missing port, and Repeat
// num_cycles="" is refused, where dropped it would load.
TEST(BTRuntimeGroot2SaveTest, ABuiltInNodeKeepsItsEmptyAttribute) {
    EXPECT_EQ("SUCCESS",
              load_and_tick("anolis-bt-818-builtin", main_tree(R"(<Sequence><SetBlackboard value="" output_key="x"/>)"
                                                               R"(<ScriptCondition code="x == ''"/></Sequence>)")));
    const auto script = load_tree_xml("anolis-bt-818-script", main_tree(R"(<Script code=""/>)"));
    EXPECT_TRUE(script.ok) << script.error;
    EXPECT_FALSE(
        load_tree_xml("anolis-bt-818-repeat", main_tree(R"(<Repeat num_cycles=""><AlwaysSuccess/></Repeat>)")).ok);
}

// An empty port that names what a node acts on stays as written, so the
// config check refuses it as before; CallDevice's args="" still means no
// arguments (#806) and loads.
TEST(BTRuntimeGroot2SaveTest, NamingPortsAndEmptyArgsKeepTheirMeaning) {
    EXPECT_TRUE(mentions(check_one_node(R"(<CallDevice device_handle="" function_name="f"/>)"),
                         "is not provider_id/device_id"));
    EXPECT_TRUE(mentions(check_one_node(R"(<GetParameter param="" value="{v}"/>)"), "does not declare"));
    const auto outcome = load_tree_xml("anolis-bt-818-args",
                                       main_tree(R"(<CallDevice device_handle="sim0/d" function_name="f" args=""/>)"));
    EXPECT_TRUE(outcome.ok) << outcome.error;
}

// #817: CallDevice's args default is empty. Left out, empty, saved by Groot2 as
// empty, and `{}` (the default before), it sends a call with no arguments.
TEST(BTRuntimeGroot2SaveTest, EveryFormOfNoArgsSendsACallWithNoArguments) {
    using namespace anolis::automation;
    using anolis::tests::ValueMap;
    using ::testing::_;
    using ::testing::Invoke;
    using ::testing::Return;
    auto provider = std::make_shared<::testing::NiceMock<anolis::tests::MockProviderHandle>>();
    ON_CALL(*provider, is_available()).WillByDefault(Return(true));
    ON_CALL(*provider, list_devices(_)).WillByDefault(Invoke([](std::vector<anolis::tests::Device>& devices) {
        devices.emplace_back().set_device_id("dev0");
        return true;
    }));
    ON_CALL(*provider, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string& id, anolis::tests::DescribeDeviceResponse& response) {
            response.mutable_device()->set_device_id(id);
            auto* function = response.mutable_capabilities()->add_functions();
            function->set_function_id(1);
            function->set_name("f");
            auto* arg = function->add_args();
            arg->set_name("x");
            arg->set_type(anolis::deviceprovider::v1::VALUE_TYPE_INT64);
            return true;
        }));
    std::vector<std::size_t> argument_counts;
    ON_CALL(*provider, call(_, _, _, _, _))
        .WillByDefault(Invoke(
            [&](const std::string&, uint32_t, const std::string&, const ValueMap& args, anolis::tests::CallResponse&) {
                argument_counts.push_back(args.size());
                return true;
            }));
    anolis::registry::DeviceRegistry registry;
    anolis::registry::ProviderRegistry provider_registry{registry};
    provider_registry.add_provider("sim0", provider);
    ASSERT_TRUE(registry.discover_provider("sim0", *provider));
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);

    const auto call_with = [](const std::string& args) {
        return main_tree(R"(<CallDevice device_handle="sim0/dev0" function_name="f" )" + args + "/>");
    };
    const std::string saved = groot2_default_save(call_with(""));
    ASSERT_NE(saved.find(R"(args="")"), std::string::npos) << saved;
    const std::vector<std::pair<std::string, std::size_t>> trees = {{call_with(R"(args='json:{"x":1}')"), 1},
                                                                    {call_with(""), 0},
                                                                    {call_with(R"(args="")"), 0},
                                                                    {saved, 0},
                                                                    {call_with(R"(args="{}")"), 0}};
    for (const auto& [xml, arguments] : trees) {
        argument_counts.clear();
        const auto path = write_tree_file("anolis-bt-817-args", xml);
        const auto outcome = runtime.load(AutomationDefinitionRef{path.string()});
        EXPECT_TRUE(outcome.ok) << xml << ": " << outcome.error;
        EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick()) << xml;
        EXPECT_EQ((std::vector<std::size_t>{arguments}), argument_counts) << xml;
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

// #817: now_ms was a test's override of the clock and is no longer a port, so
// a tree that sets it is refused, also as the now_ms="" an editor saved.
TEST(BTRuntimeGroot2SaveTest, ATreeThatSetsNowMsIsRefused) {
    for (const std::string node :
         {R"(<PeriodicPulseWindow active="{on}" now_ms=)", R"(<RequestedPulseWindow request="1" active="{on}" now_ms=)",
          R"(<EmitOnChangeOrInterval key="k" emit="{on}" now_ms=)"}) {
        for (const std::string value : {R"("0"/>)", R"(""/>)", R"("{now}"/>)"}) {
            const auto outcome = load_tree_xml("anolis-bt-817-now", main_tree(node + value));
            EXPECT_FALSE(outcome.ok) << node << value;
            EXPECT_NE(outcome.error.find("now_ms"), std::string::npos) << outcome.error;
        }
    }
}

// Every <BehaviorTree> in the file is read, not only the first.
TEST(BTRuntimeGroot2SaveTest, AnEmptyPortInASubTreeIsDropped) {
    EXPECT_EQ("SUCCESS", load_and_tick("anolis-bt-818-subtree",
                                       main_tree(R"(<SubTree ID="Inner"/>)",
                                                 R"(<BehaviorTree ID="Inner"><Sequence><BuildArgsJson arg1_name="p" )"
                                                 R"(arg1_num="1" arg1_bool="" json="{j}"/><ScriptCondition )"
                                                 R"(code="j == '{&quot;p&quot;:1.0}'"/></Sequence>)"
                                                 R"(</BehaviorTree>)")));
}

// An input the node reads with no fallback keeps an empty attribute, as on
// main: EmitOnChangeOrInterval key="" still emits, and CheckBool value=""
// is still refused when the tree is built.
TEST(BTRuntimeGroot2SaveTest, RequiredInputsKeepTheirEmptyAttribute) {
    EXPECT_EQ("SUCCESS", load_and_tick("anolis-bt-818-key",
                                       main_tree(R"(<Sequence><EmitOnChangeOrInterval key="" emit="{e}" reason="{r}"/>)"
                                                 R"(<ScriptCondition code="e"/></Sequence>)")));
    EXPECT_FALSE(load_tree_xml("anolis-bt-818-value", main_tree(R"(<CheckBool value="" expected="true"/>)")).ok);
    EXPECT_FALSE(load_tree_xml("anolis-bt-818-request",
                               main_tree(R"(<RequestedPulseWindow request="" pulse_s="2" active="{a}" queued="{q}"/>)"))
                     .ok);
}

// An output named like a required input is dropped like any other: Groot2's
// value="" on a ReadSignal that uses only its quality loads.
TEST(BTRuntimeGroot2SaveTest, AnEmptyOutputNamedValueIsDropped) {
    for (const std::string node : {R"(<ReadSignal device_handle="sim0/d" signal_id="t" value="" quality="{q}"/>)",
                                   R"(<GetParameter param="sp" value=""/>)"}) {
        const auto outcome = load_tree_xml("anolis-bt-818-output", main_tree(node));
        EXPECT_TRUE(outcome.ok) << node << ": " << outcome.error;
    }
}

namespace {

// Each call is to a provider that does not exist, so it fails at once and the
// failure event names the device: the order of the events is the order of the
// calls. ForceSuccess keeps the sequence going.
constexpr char kTimedSequenceTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <Sequence>
      <ForceSuccess><CallDevice device_handle="ghost0/one" function_name="step"/></ForceSuccess>
      <Sleep msec="1500"/>
      <ForceSuccess><CallDevice device_handle="ghost0/two" function_name="step"/></ForceSuccess>
    </Sequence>
  </BehaviorTree>
</root>
)";

// A change gate with no keepalive: the call goes out once per change of key.
constexpr char kGatedCallTreeXml[] = R"(<?xml version="1.0"?>
<root BTCPP_format="4">
  <BehaviorTree ID="MainTree">
    <Sequence>
      <Script code="key := 'heater on'"/>
      <EmitOnChangeOrInterval key="{key}" keepalive_s="0" emit="{emit}" reason="{reason}"/>
      <Fallback>
        <Sequence>
          <ScriptCondition code="emit"/>
          <ForceSuccess><CallDevice device_handle="ghost0/heater" function_name="set"/></ForceSuccess>
        </Sequence>
        <AlwaysSuccess/>
      </Fallback>
    </Sequence>
  </BehaviorTree>
</root>
)";

std::vector<std::string> failed_calls(const std::unique_ptr<anolis::events::Subscription>& sub) {
    std::vector<std::string> handles;
    while (auto event = sub->try_pop()) {
        if (const auto* failed = std::get_if<anolis::events::AutomationCallFailedEvent>(&*event)) {
            handles.push_back(failed->device_handle);
        }
    }
    return handles;
}

}  // namespace

// anolis#811: leaving AUTO mid-sequence and entering it again starts the tree
// from the root. Before, the Sleep ran out in MANUAL and step two ran on the
// first tick after re-entry, step one not until the next cycle.
TEST(BTRuntimeTest, ANewAutoRunStartsTheTreeFromTheRoot) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    runtime.set_max_consecutive_call_failures(1000);
    const auto tree_path = write_tree_file("anolis-811-sequence", kTimedSequenceTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;

    std::vector<std::string> calls;
    ASSERT_TRUE(wait_for([&] {
        auto more = failed_calls(sub);
        calls.insert(calls.end(), more.begin(), more.end());
        return !calls.empty();
    }));
    EXPECT_EQ((std::vector<std::string>{"ghost0/one"}), calls);

    // Leave AUTO inside the Sleep, and stay out past its end.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));
    EXPECT_TRUE(failed_calls(sub).empty()) << "a call went out outside AUTO";

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    calls.clear();
    ASSERT_TRUE(wait_for([&] {
        auto more = failed_calls(sub);
        calls.insert(calls.end(), more.begin(), more.end());
        return !calls.empty();
    }));
    EXPECT_EQ((std::vector<std::string>{"ghost0/one"}), calls)
        << "the new run did not start from the root: it resumed the last one";

    // Step two comes a full Sleep after step one, not at once.
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    auto more = failed_calls(sub);
    EXPECT_TRUE(more.empty()) << "a call ran before the Sleep ended: " << (more.empty() ? "" : more.front());
    ASSERT_TRUE(wait_for([&] {
        auto later = failed_calls(sub);
        more.insert(more.end(), later.begin(), later.end());
        return !more.empty();
    }));
    EXPECT_EQ("ghost0/two", more.front());

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// anolis#811: a change gate emits on the first tick of every AUTO run, so a
// command is re-sent on each entry to AUTO. Before, the gate kept its last key
// across runs, and with no keepalive the call never went out again.
TEST(BTRuntimeTest, AGatedCallIsSentOnTheFirstTickOfEachAutoRun) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    runtime.set_max_consecutive_call_failures(1000);
    const auto tree_path = write_tree_file("anolis-811-gate", kGatedCallTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(runtime.start(err)) << err;

    for (int run = 1; run <= 3; ++run) {
        ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
        const auto ticks_before = runtime.get_health().total_ticks;
        ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks >= ticks_before + 10; }));
        ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        EXPECT_EQ((std::vector<std::string>{"ghost0/heater"}), failed_calls(sub))
            << "run " << run << " did not send the gated call exactly once";
    }

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// anolis#811: a new AUTO run instantiates the trees the active definition
// registered at load, so an included file edited, or removed, on disk after
// the load does not change what runs. Its edit would skip the load's checks.
TEST(BTRuntimeTest, ANewAutoRunDoesNotReadAnIncludedFileAgain) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    const auto nonce = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto dir = std::filesystem::temp_directory_path() / ("anolis-811-include-" + nonce);
    std::filesystem::create_directories(dir);
    const auto included = dir / "inner.xml";
    const auto write_inner = [&](const std::string& device) {
        std::ofstream(included, std::ios::binary)
            << R"(<root BTCPP_format="4"><BehaviorTree ID="Inner"><ForceSuccess><CallDevice device_handle=")" << device
            << R"(" function_name="step"/></ForceSuccess></BehaviorTree></root>)";
    };
    write_inner("ghost0/as_loaded");
    const auto tree_path = dir / "main.xml";
    std::ofstream(tree_path, std::ios::binary)
        << R"(<root BTCPP_format="4" main_tree_to_execute="Main"><include path="inner.xml"/>)"
           R"(<BehaviorTree ID="Main"><SubTree ID="Inner"/></BehaviorTree></root>)";

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    runtime.set_max_consecutive_call_failures(1000);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(runtime.start(err)) << err;

    for (const std::string edit : {"ghost0/edited", ""}) {
        if (edit.empty()) {
            std::filesystem::remove(included);
        } else {
            write_inner(edit);
        }
        ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
        const auto ticks_before = runtime.get_health().total_ticks;
        ASSERT_TRUE(wait_for([&] { return runtime.get_health().total_ticks >= ticks_before + 3; }));
        ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto calls = failed_calls(sub);
        ASSERT_FALSE(calls.empty());
        for (const auto& call : calls) {
            EXPECT_EQ("ghost0/as_loaded", call) << "after the include was " << (edit.empty() ? "removed" : "edited");
        }
    }

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

#ifndef _WIN32
// #571: the digest and the served definition came from one read of the file and
// the tree from another, so an edit between the two ran a tree they did not
// describe. A pipe gives every read after the first something else.
TEST(BTRuntimeTest, TheTreeRunsTheBytesThatAreDigested) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, nullptr);

    // The include is relative, so the definition's directory still counts.
    const auto nonce = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto dir = std::filesystem::temp_directory_path() / ("anolis-571-" + nonce);
    std::filesystem::create_directories(dir / "sub");
    std::ofstream(dir / "sub" / "inner.xml", std::ios::binary)
        << R"(<root BTCPP_format="4"><BehaviorTree ID="Inner"><AlwaysSuccess/></BehaviorTree></root>)";
    const std::string first = R"(<root BTCPP_format="4" main_tree_to_execute="Main"><include path="sub/inner.xml"/>)"
                              R"(<BehaviorTree ID="Main"><SubTree ID="Inner"/></BehaviorTree></root>)";
    const std::string later =
        R"(<root BTCPP_format="4" main_tree_to_execute="Main"><BehaviorTree ID="Main"><AlwaysFailure/></BehaviorTree></root>)";
    const auto pipe = dir / "main.xml";
    ASSERT_EQ(0, ::mkfifo(pipe.c_str(), 0600));

    std::atomic<bool> done{false};
    std::atomic<int> reads{0};
    std::thread writer([&] {
        while (!done.load()) {
            const int fd = ::open(pipe.c_str(), O_WRONLY | O_NONBLOCK);  // fails until a reader has it open
            if (fd >= 0) {
                const std::string& text = reads.fetch_add(1) == 0 ? first : later;
                EXPECT_EQ(static_cast<ssize_t>(text.size()), ::write(fd, text.data(), text.size()));
                ::close(fd);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));  // let that reader reach the end
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const auto outcome = runtime.load(AutomationDefinitionRef{pipe.string()});
    done.store(true);
    writer.join();

    EXPECT_TRUE(outcome.ok) << outcome.error;
    EXPECT_EQ(1, reads.load()) << "the definition was read again";
    const auto served = runtime.definition();
    ASSERT_TRUE(served.has_value());
    EXPECT_EQ(first, served->bytes);
    EXPECT_EQ(BT::NodeStatus::SUCCESS, runtime.tick());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
#endif

// anolis#811: a load refused after parsing leaves its trees registered, not
// the active definition's. A new AUTO run then keeps the last tree and halts
// it, so it still starts from the root.
TEST(BTRuntimeTest, AfterARefusedLoadANewAutoRunHaltsTheLastTree) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    runtime.set_max_consecutive_call_failures(1000);
    const auto tree_path = write_tree_file("anolis-811-kept", kTimedSequenceTreeXml);
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    const auto refused_path = write_tree_file(
        "anolis-811-refused",
        R"(<root BTCPP_format="4"><BehaviorTree ID="MainTree"><AlwaysSuccess _skipif="true"/></BehaviorTree></root>)");
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    std::vector<std::string> first_run;
    ASSERT_TRUE(wait_for([&] {
        auto more = failed_calls(sub);
        first_run.insert(first_run.end(), more.begin(), more.end());
        return !first_run.empty();
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::MANUAL, err)) << err;
    ASSERT_FALSE(runtime.load(AutomationDefinitionRef{refused_path.string()}).ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));
    failed_calls(sub);

    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    std::vector<std::string> calls;
    ASSERT_TRUE(wait_for([&] {
        auto more = failed_calls(sub);
        calls.insert(calls.end(), more.begin(), more.end());
        return !calls.empty();
    }));
    EXPECT_EQ((std::vector<std::string>{"ghost0/one"}), calls)
        << "the kept tree was not halted: it resumed the last run";

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
    std::filesystem::remove(refused_path, ec);
}

namespace {

// bioreactor-v1's shape: a gate, CheckBool on its emit, and the call under a
// Fallback, with the call's success wired back to the gate.
std::string gated_failing_call_tree(int64_t keepalive_s, bool wire_sent) {
    return std::string(R"(<root BTCPP_format="4"><BehaviorTree ID="MainTree"><Sequence>)"
                       R"(<Script code="key := 'pump off'"/>)"
                       R"(<EmitOnChangeOrInterval key="{key}" keepalive_s=")") +
           std::to_string(keepalive_s) + R"(" )" + (wire_sent ? R"(sent="{write_ok}" )" : "") +
           R"(emit="{emit}" reason="{reason}"/>)"
           R"(<Fallback><Sequence><CheckBool value="{emit}" expected="true"/>)"
           R"(<CallDevice device_handle="ghost0/pump0" function_name="set" success="{write_ok}"/>)"
           R"(</Sequence><AlwaysSuccess/></Fallback></Sequence></BehaviorTree></root>)";
}

}  // namespace

// anolis#812: a gated call that keeps failing is sent again until three fail
// in a row, and the run faults (#678), with and without a keepalive. Before,
// with keepalive_s 0 it was sent once and the run stayed in AUTO.
TEST(BTRuntimeTest, AGatedCallThatKeepsFailingFaultsTheRun) {
    using namespace anolis::automation;
    for (const int64_t keepalive_s : {int64_t{0}, int64_t{1}}) {
        SCOPED_TRACE("keepalive_s " + std::to_string(keepalive_s));
        anolis::registry::DeviceRegistry registry;
        anolis::state::StateCache state_cache(registry, 100);
        anolis::control::CallRouter call_router(registry, state_cache);
        anolis::registry::ProviderRegistry provider_registry{registry};
        ModeManager mode_manager(RuntimeMode::MANUAL);
        ParameterManager parameter_manager;
        auto emitter = std::make_shared<anolis::events::EventEmitter>();
        auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

        BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
        runtime.set_event_emitter(emitter);
        const auto tree_path = write_tree_file("anolis-812-fault", gated_failing_call_tree(keepalive_s, true));
        ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
        std::string err;
        ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
        const auto started = std::chrono::steady_clock::now();
        ASSERT_TRUE(runtime.start(err)) << err;
        EXPECT_TRUE(wait_for([&] { return mode_manager.current_mode() == RuntimeMode::FAULT; }))
            << "the run did not fault on a gated call that kept failing";
        const auto took =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        EXPECT_EQ(3u, failed_calls(sub).size());
        // Sent at 0, 1 and 2 s: the resend spacing, not every tick.
        EXPECT_GE(took.count(), 1900);

        runtime.stop();
        std::error_code ec;
        std::filesystem::remove(tree_path, ec);
    }
}

// anolis#812: without `sent` the gate cannot tell, and a failed call with no
// keepalive is sent once, as before: the port is what turns resending on.
TEST(BTRuntimeTest, AGatedCallWithoutSentIsSentOnce) {
    using namespace anolis::automation;
    anolis::registry::DeviceRegistry registry;
    anolis::state::StateCache state_cache(registry, 100);
    anolis::control::CallRouter call_router(registry, state_cache);
    anolis::registry::ProviderRegistry provider_registry{registry};
    ModeManager mode_manager(RuntimeMode::MANUAL);
    ParameterManager parameter_manager;
    auto emitter = std::make_shared<anolis::events::EventEmitter>();
    auto sub = emitter->subscribe(anolis::events::EventFilter::all(), 0, "test");

    BTRuntime runtime(state_cache, call_router, provider_registry, mode_manager, &parameter_manager);
    runtime.set_event_emitter(emitter);
    const auto tree_path = write_tree_file("anolis-812-unwired", gated_failing_call_tree(0, false));
    ASSERT_TRUE(runtime.load(AutomationDefinitionRef{tree_path.string()}).ok);
    std::string err;
    ASSERT_TRUE(mode_manager.set_mode(RuntimeMode::AUTO, err)) << err;
    ASSERT_TRUE(runtime.start(err)) << err;
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_EQ(RuntimeMode::AUTO, mode_manager.current_mode());
    EXPECT_EQ(1u, failed_calls(sub).size());

    runtime.stop();
    std::error_code ec;
    std::filesystem::remove(tree_path, ec);
}

// anolis#812: a `sent` nothing in the tree writes, misspelt or literal, would
// send the command again every second for ever, and the load refuses it,
// naming the gate. A `sent` wired to a call's success loads.
TEST(BTRuntimeTest, ASentNothingWritesIsRefused) {
    const auto tree = [](const std::string& sent) {
        return std::string(R"(<root BTCPP_format="4"><BehaviorTree ID="MainTree"><Sequence>)"
                           R"(<Script code="key := 'pump off'"/>)"
                           R"(<EmitOnChangeOrInterval name="pump_gate" key="{key}" keepalive_s="0" sent=")") +
               sent +
               R"(" emit="{emit}" reason="{reason}"/>)"
               R"(<CallDevice device_handle="ghost0/pump0" function_name="set" success="{write_ok}"/>)"
               R"(</Sequence></BehaviorTree></root>)";
    };
    for (const std::string sent : {"{write_okk}", "true"}) {
        SCOPED_TRACE(sent);
        const auto outcome = load_tree_xml("anolis-812-sent-unwritten", tree(sent));
        EXPECT_FALSE(outcome.ok);
        EXPECT_NE(outcome.error.find("pump_gate"), std::string::npos) << outcome.error;
        EXPECT_NE(outcome.error.find("nothing in the tree writes"), std::string::npos) << outcome.error;
    }
    EXPECT_TRUE(load_tree_xml("anolis-812-sent-wired", tree("{write_ok}")).ok);
}

// anolis#812: the load check follows SubTree remapping, so it accepts a gate
// and a call that share an entry across SubTrees and refuses one whose `sent`
// is only a same-named entry of its own. A Script, or SetBlackboard's literal
// output_key, writing `sent` counts too, so calls under ForceSuccess can be
// combined into one result.
TEST(BTRuntimeTest, TheSentCheckFollowsSubTreesAndCountsScripts) {
    const std::string gate = R"(<EmitOnChangeOrInterval name="gate" key="{key}" keepalive_s="0" sent="{write_ok}" )"
                             R"(emit="{emit}" reason="{reason}"/>)";
    const std::string call = R"(<CallDevice device_handle="ghost0/pump0" function_name="set" success="{write_ok}"/>)";
    const auto with_subtree = [](const std::string& main, const std::string& inner) {
        return R"(<root BTCPP_format="4" main_tree_to_execute="Main"><BehaviorTree ID="Main"><Sequence>)"
               R"(<Script code="key := 'pump off'"/>)" +
               main + R"(</Sequence></BehaviorTree><BehaviorTree ID="Inner"><Sequence>)" + inner +
               R"(</Sequence></BehaviorTree></root>)";
    };
    struct Case {
        const char* name;
        std::string xml;
        bool loads;
    };
    const std::vector<Case> cases = {
        {"the gate in a SubTree, sent remapped to the parent's entry",
         with_subtree(R"(<SubTree ID="Inner" key="{key}" write_ok="{write_ok}"/>)" + call, gate), true},
        {"the call in a SubTree, success remapped up",
         with_subtree(gate + R"(<SubTree ID="Inner" write_ok="{write_ok}"/>)", call), true},
        {"the gate in a SubTree, sent a same-named entry of its own",
         with_subtree(R"(<SubTree ID="Inner" key="{key}"/>)" + call, gate), false},
        {"calls under ForceSuccess, combined by a Script",
         with_subtree(
             gate +
                 R"(<ForceSuccess><CallDevice device_handle="ghost0/ph0" function_name="set" success="{ph_ok}"/></ForceSuccess>)"
                 R"(<ForceSuccess><CallDevice device_handle="ghost0/do0" function_name="set" success="{do_ok}"/></ForceSuccess>)"
                 R"(<Script code="write_ok := ph_ok &amp;&amp; do_ok"/>)",
             "<AlwaysSuccess/>"),
         true},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        const auto outcome = load_tree_xml("anolis-812-sent-subtree", c.xml);
        EXPECT_EQ(c.loads, outcome.ok) << outcome.error;
        if (!c.loads) {
            EXPECT_NE(outcome.error.find("nothing in the tree writes"), std::string::npos) << outcome.error;
        }
    }
}

// Which refusal a caller is given when several apply (docs/rfcs/kernel.md, D4).
//
// The order is behaviour: it decides between HTTP 409 and 400 or 404, what the
// operator reads, and whether the behaviour tree counts a failed call. Most of
// these tests start from a call that breaks several rules and mend one at a time,
// so the next refusal in line has to appear. A reordering then names the two
// rules that changed places.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "control/call_router.hpp"
#include "control/i_actuation_latch.hpp"
#include "control/mode_manager.hpp"
#include "mocks/mock_provider_handle.hpp"
#include "registry/device_registry.hpp"
#include "registry/kept_per_inventory.hpp"
#include "registry/provider_registry.hpp"
#include "state/i_device_loss_latch.hpp"
#include "state/state_cache.hpp"

using namespace anolis;
using namespace anolis::tests;
using automation::RuntimeMode;
using ::testing::_;
using ::testing::HasSubstr;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

namespace adpp = anolis::deviceprovider::v1;

namespace {

constexpr auto kPrecondition = anolis::values::Status::FailedPrecondition;  // HTTP 409
constexpr auto kInvalid = anolis::values::Status::InvalidArgument;          // HTTP 400
constexpr auto kNotFound = anolis::values::Status::NotFound;                // HTTP 404
constexpr auto kUnavailable = anolis::values::Status::Unavailable;          // HTTP 503

constexpr const char *kAutoEnded = "Automation has stopped";
constexpr const char *kFaultDuring = "a FAULT was requested during this transition";
constexpr const char *kIdle = "blocked in IDLE mode";
constexpr const char *kManualInAuto = "blocked in AUTO mode";
constexpr const char *kAllowedOnly = "is allowed only in";
constexpr const char *kLatched = "latched by e-stop";
constexpr const char *kStopSince = "from before a stop, or from while it held";
constexpr const char *kLost = "has not been re-armed";
constexpr const char *kTooSoon = "may be called once every";

struct StopLatch : control::IActuationLatch {
    std::atomic<bool> engaged{false};
    std::atomic<std::uint64_t> count{0};
    // When set, answers the n-th question to the latch, counted from 1, in
    // place of `engaged`.
    std::function<bool(int)> script;
    mutable int questions = 0;

    bool is_engaged() const override { return script ? script(++questions) : engaged.load(); }
    std::uint64_t stops() const override { return count.load(); }
    void come_and_be_cleared() {
        engaged = true;
        ++count;
        engaged = false;
    }
};

struct LossLatch : state::IDeviceLossLatch {
    std::set<std::string> handles;
    // Run when the router first asks about a tree call's device: the last
    // check on arrival, after the mode gates and before the checks again
    // ahead of the wait for the provider's turn. The check build's comparison
    // (#1208) reads latched(), not this.
    std::function<void()> after_the_arrival_gates;
    mutable bool asked = false;

    bool is_latched(const std::string &handle) const override {
        if (!asked && after_the_arrival_gates) {
            asked = true;
            after_the_arrival_gates();
        }
        return handles.count(handle) != 0;
    }
    std::vector<std::string> latched() const override { return {handles.begin(), handles.end()}; }
};

class RefusalOrderTest : public ::testing::Test {
protected:
    void SetUp() override {
        mock->_id = "sim0";
        ON_CALL(*mock, is_available()).WillByDefault(Invoke([this] {
            if (while_looking_it_up) {
                while_looking_it_up();
            }
            return available;
        }));
        ON_CALL(*mock, list_devices(_)).WillByDefault(Invoke([](std::vector<Device> &devices) {
            devices.emplace_back().set_device_id("dev1");
            return true;
        }));
        // "free" runs in any mode, and the others only in the one they name. Each
        // takes one required argument, and "free" has a minimum interval that no
        // test outlasts.
        ON_CALL(*mock, describe_device("dev1", _))
            .WillByDefault(Invoke([](const std::string &, DescribeDeviceResponse &response) {
                response.mutable_device()->set_device_id("dev1");
                const auto add = [&response](const char *name, uint32_t id, const char *mode, uint32_t interval_ms,
                                             adpp::FunctionPolicy_Category category =
                                                 adpp::FunctionPolicy_Category_CATEGORY_ACTUATE) {
                    auto *fn = response.mutable_capabilities()->add_functions();
                    fn->set_name(name);
                    fn->set_function_id(id);
                    fn->mutable_policy()->set_category(category);
                    fn->mutable_policy()->set_min_interval_ms(interval_ms);
                    if (mode != nullptr) {
                        fn->mutable_policy()->add_allowed_modes(mode);
                    }
                    auto *arg = fn->add_args();
                    arg->set_name("level");
                    arg->set_type(adpp::VALUE_TYPE_INT64);
                    arg->set_required(true);
                };
                add("free", 1, nullptr, 600000);
                add("manual_only", 2, "MANUAL", 0);
                add("fault_only", 3, "FAULT", 0);
                add("auto_only", 4, "AUTO", 0);
                add("look", 5, nullptr, 0, adpp::FunctionPolicy_Category_CATEGORY_READ);
                add("tune", 6, nullptr, 0, adpp::FunctionPolicy_Category_CATEGORY_CONFIG);
                add("quick", 7, nullptr, 0);
                return true;
            }));
        ON_CALL(*mock, call(_, _, _, _, _)).WillByDefault(Invoke([this](auto &&...) {
            ++sent;
            return true;
        }));
        std::vector<registry::RegisteredDevice> devices;
        ASSERT_TRUE(registry.inspect_provider_devices("sim0", *mock, devices));
        registry.publish_provider("sim0", mock, std::move(devices));
        router.set_mode_manager(&mode, "BLOCK");
        router.set_actuation_latch(&stop);
        router.set_device_loss_latch(&loss);
    }

    void set_mode(RuntimeMode target) {
        std::string error;
        ASSERT_TRUE(mode.set_mode(target, error)) << error;
    }

    static control::CallRequest request(const std::string &handle, const std::string &function) {
        control::CallRequest req;
        req.device_handle = handle;
        req.function_name = function;
        return req;
    }

    static control::CallRequest with_level(control::CallRequest req) {
        req.args["level"] = int64_t{1};
        return req;
    }

    static control::CallRequest from_tree(control::CallRequest req) {
        req.is_automated = true;
        req.is_behavior_tree = true;
        return req;
    }

    static control::CallRequest from_hook(control::CallRequest req) {
        req.is_automated = true;
        return req;
    }

    // Returns the result, for what else a test wants to ask of it.
    control::CallResult expect_refused(const control::CallRequest &req, anolis::values::Status code, const char *text) {
        const int before = sent;
        const auto result = router.execute_call(req, providers);
        EXPECT_FALSE(result.success);
        EXPECT_FALSE(result.dispatched);
        EXPECT_EQ(result.status_code, code) << result.error_message;
        EXPECT_THAT(result.error_message, HasSubstr(text));
        EXPECT_EQ(sent, before) << "a refused call was sent";
        return result;
    }

    registry::DeviceRegistry registry;
    state::StateCache state_cache{registry, 100};
    control::CallRouter router{registry, state_cache};
    registry::ProviderRegistry providers{registry};
    automation::ModeManager mode{RuntimeMode::IDLE};
    StopLatch stop;
    LossLatch loss;
    std::shared_ptr<NiceMock<MockProviderHandle>> mock = std::make_shared<NiceMock<MockProviderHandle>>();
    bool available = true;
    // Run between the checks of the mode and those of the function.
    std::function<void()> while_looking_it_up;
    int sent = 0;
};

}  // namespace

TEST_F(RefusalOrderTest, AnOperatorsCallOnArrival) {
    stop.engaged = true;

    // The mode, before anything is looked up.
    expect_refused(request("no-slash", "x"), kPrecondition, kIdle);
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    expect_refused(request("no-slash", "x"), kPrecondition, kManualInAuto);
    set_mode(RuntimeMode::MANUAL);

    // Then what it names, from the outside in.
    expect_refused(request("no-slash", "x"), kInvalid, "Invalid device handle");
    expect_refused(request("absent/dev9", "x"), kNotFound, "Provider not found");
    available = false;
    expect_refused(request("sim0/dev9", "x"), kUnavailable, "Provider not available");
    available = true;
    expect_refused(request("sim0/dev9", "x"), kNotFound, "Device not found");
    expect_refused(request("sim0/dev1", "x"), kNotFound, "not found");

    // Then whether it may run, and last its arguments and its interval.
    expect_refused(request("sim0/dev1", "fault_only"), kPrecondition, kAllowedOnly);
    expect_refused(request("sim0/dev1", "free"), kPrecondition, kLatched);
    stop.engaged = false;
    ASSERT_TRUE(router.execute_call(with_level(request("sim0/dev1", "free")), providers).success);
    expect_refused(request("sim0/dev1", "free"), kInvalid, "level");
    expect_refused(with_level(request("sim0/dev1", "free")), kPrecondition, kTooSoon);
}

TEST_F(RefusalOrderTest, ATreesCallOnArrival) {
    stop.engaged = true;
    loss.handles.insert("sim0/dev1");

    // Outside AUTO it hears only that AUTO has ended, whatever else is wrong,
    // and is not charged a failed call (#762).
    EXPECT_TRUE(expect_refused(from_tree(request("no-slash", "x")), kPrecondition, kAutoEnded).automation_stopped);

    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    EXPECT_FALSE(
        expect_refused(from_tree(request("no-slash", "x")), kInvalid, "Invalid device handle").automation_stopped);
    expect_refused(from_tree(request("sim0/dev1", "manual_only")), kPrecondition, kAllowedOnly);
    expect_refused(from_tree(request("sim0/dev1", "free")), kPrecondition, kLatched);
    stop.engaged = false;
    expect_refused(from_tree(request("sim0/dev1", "free")), kPrecondition, kLost);
    loss.handles.clear();
    expect_refused(from_tree(request("sim0/dev1", "free")), kInvalid, "level");
}

// A hook of a transition toward actuation hears of a FAULT before anything else
// (#775). Otherwise a hook is judged as an operator is, except that AUTO does
// not refuse it.
TEST_F(RefusalOrderTest, AHooksCallOnArrival) {
    stop.engaged = true;
    auto stamped = from_hook(request("no-slash", "x"));
    expect_refused(stamped, kPrecondition, kIdle);
    stamped.fault_requests_at_transition = 0;
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::FAULT);
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::IDLE);
    expect_refused(stamped, kPrecondition, kFaultDuring);

    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    expect_refused(from_hook(request("no-slash", "x")), kInvalid, "Invalid device handle");
    expect_refused(from_hook(request("sim0/dev1", "manual_only")), kPrecondition, kAllowedOnly);
    expect_refused(from_hook(request("sim0/dev1", "free")), kPrecondition, kLatched);
    stop.engaged = false;
    expect_refused(from_hook(request("sim0/dev1", "free")), kInvalid, "level");
}

// A hook on an entry to FAULT is held by the latch like any other call: a stop
// that needs one makes its call itself (#1195).
TEST_F(RefusalOrderTest, TheLatchHoldsAFaultEntryHook) {
    auto hook = from_hook(with_level(request("sim0/dev1", "free")));
    hook.fault_entry_hook = true;
    hook.makes_safe = true;
    set_mode(RuntimeMode::MANUAL);
    stop.engaged = true;
    expect_refused(hook, kPrecondition, kLatched);
    stop.engaged = false;
    EXPECT_TRUE(router.execute_call(hook, providers).success);
}

// #1201, #1212: a hook into FAULT or out of AUTO passes the interval and is still
// recorded, so that no other call passes right after it.
TEST_F(RefusalOrderTest, AHookThatSaysSoPassesTheMinimumIntervalAndNoOtherCallDoes) {
    set_mode(RuntimeMode::MANUAL);
    const auto call = with_level(request("sim0/dev1", "free"));
    auto hook = from_hook(call);
    hook.passes_min_interval = true;
    ASSERT_TRUE(router.execute_call(hook, providers).success);
    expect_refused(call, kPrecondition, kTooSoon);
    expect_refused(from_hook(call), kPrecondition, kTooSoon);
    const auto again = router.execute_call(hook, providers);
    EXPECT_TRUE(again.success) << again.error_message;
    set_mode(RuntimeMode::AUTO);
    expect_refused(from_tree(call), kPrecondition, kTooSoon);
}

// #1201, #1207: only a request that says so passes allowed_modes and the IDLE
// gate, and not the latch.
TEST_F(RefusalOrderTest, AFaultEntryHookIsSentInAnyModeOnlyWhenItSaysSo) {
    auto hook = from_hook(with_level(request("sim0/dev1", "auto_only")));
    hook.fault_entry_hook = true;
    set_mode(RuntimeMode::MANUAL);
    expect_refused(hook, kPrecondition, kAllowedOnly);
    hook.sent_in_any_mode = true;
    const auto passed = router.execute_call(hook, providers);
    EXPECT_TRUE(passed.success) << passed.error_message;
    stop.engaged = true;
    expect_refused(hook, kPrecondition, kLatched);
    stop.engaged = false;
    // IDLE refuses it on arrival and once it has waited.
    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::IDLE); };
    const auto waited = router.execute_call(hook, providers);
    EXPECT_TRUE(waited.success) << waited.error_message;
    mock->while_waiting_for_session = nullptr;
    const auto arrived = router.execute_call(hook, providers);
    EXPECT_TRUE(arrived.success) << arrived.error_message;
    hook.sent_in_any_mode = false;
    expect_refused(hook, kPrecondition, kIdle);
}

// After a wait the stop latch is asked first, ahead of the mode: the one way
// this differs from a call that has just arrived. Step 10 of the kernel RFC
// changes it on purpose, and changes this test with it.
TEST_F(RefusalOrderTest, AnOperatorsCallAfterAWait) {
    set_mode(RuntimeMode::MANUAL);
    const auto req = with_level(request("sim0/dev1", "manual_only"));

    mock->while_waiting_for_session = [this] {
        stop.engaged = true;
        set_mode(RuntimeMode::IDLE);
    };
    expect_refused(req, kPrecondition, kLatched);

    stop.engaged = false;
    set_mode(RuntimeMode::MANUAL);
    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::IDLE); };
    expect_refused(req, kPrecondition, kIdle);

    set_mode(RuntimeMode::MANUAL);
    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::AUTO); };
    expect_refused(req, kPrecondition, kManualInAuto);

    set_mode(RuntimeMode::MANUAL);
    router.set_mode_manager(&mode, "OVERRIDE");
    expect_refused(req, kPrecondition, kAllowedOnly);
}

TEST_F(RefusalOrderTest, ATreesCallAfterAWait) {
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    const auto req = from_tree(with_level(request("sim0/dev1", "free")));

    // Told of the latch though AUTO has ended as well, and not charged a failed
    // call either way.
    mock->while_waiting_for_session = [this] {
        stop.engaged = true;
        loss.handles.insert("sim0/dev1");
        set_mode(RuntimeMode::MANUAL);
    };
    EXPECT_TRUE(expect_refused(req, kPrecondition, kLatched).automation_stopped);
    // As it arrives, too. An operator's call is no business of the tree's.
    set_mode(RuntimeMode::AUTO);
    EXPECT_TRUE(expect_refused(req, kPrecondition, kLatched).automation_stopped);
    set_mode(RuntimeMode::MANUAL);
    EXPECT_FALSE(expect_refused(with_level(request("sim0/dev1", "free")), kPrecondition, kLatched).automation_stopped);

    stop.engaged = false;
    loss.handles.clear();
    set_mode(RuntimeMode::AUTO);
    mock->while_waiting_for_session = [this] {
        loss.handles.insert("sim0/dev1");
        set_mode(RuntimeMode::MANUAL);
    };
    EXPECT_TRUE(expect_refused(req, kPrecondition, kAutoEnded).automation_stopped);

    loss.handles.clear();
    set_mode(RuntimeMode::AUTO);
    mock->while_waiting_for_session = [this] { loss.handles.insert("sim0/dev1"); };
    EXPECT_FALSE(expect_refused(req, kPrecondition, kLost).automation_stopped);
}

// Once AUTO has ended, that is what the tree is told, not that the mode it
// ended in refuses the call. Otherwise it is charged a failed call (#762).
TEST_F(RefusalOrderTest, ATreesCallHearsThatAutoEndedBeforeTheModeThatFollowed) {
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    mock->while_waiting_for_session = [this] {
        set_mode(RuntimeMode::MANUAL);
        set_mode(RuntimeMode::IDLE);
    };
    EXPECT_TRUE(expect_refused(from_tree(with_level(request("sim0/dev1", "free"))), kPrecondition, kAutoEnded)
                    .automation_stopped);

    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::MANUAL); };
    EXPECT_TRUE(expect_refused(from_tree(with_level(request("sim0/dev1", "auto_only"))), kPrecondition, kAutoEnded)
                    .automation_stopped);

    // The same when AUTO ends while the call is being looked up.
    set_mode(RuntimeMode::AUTO);
    stop.engaged = true;
    while_looking_it_up = [this] { set_mode(RuntimeMode::MANUAL); };
    EXPECT_TRUE(expect_refused(from_tree(with_level(request("sim0/dev1", "auto_only"))), kPrecondition, kAutoEnded)
                    .automation_stopped);
}

// The minimum interval is asked once the call has its provider's turn, after
// the gates are asked again there (#1117): a call that arrives too soon waits
// for its turn and is refused then, unless something the gates ask about
// changed while it waited.
TEST_F(RefusalOrderTest, TheMinimumIntervalIsAskedOnceTheCallHasTheTurn) {
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    const auto req = from_tree(with_level(request("sim0/dev1", "free")));
    ASSERT_TRUE(router.execute_call(req, providers).success);

    bool waited = false;
    mock->while_waiting_for_session = [&waited] { waited = true; };
    EXPECT_FALSE(expect_refused(req, kPrecondition, kTooSoon).automation_stopped);
    EXPECT_TRUE(waited) << "refused for the interval before it waited for the turn";

    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::MANUAL); };
    EXPECT_TRUE(expect_refused(req, kPrecondition, kAutoEnded).automation_stopped);

    set_mode(RuntimeMode::AUTO);
    waited = false;
    mock->while_waiting_for_session = [&waited] { waited = true; };
    loss.after_the_arrival_gates = [this] { set_mode(RuntimeMode::MANUAL); };
    EXPECT_TRUE(expect_refused(req, kPrecondition, kAutoEnded).automation_stopped);
    EXPECT_FALSE(waited) << "AUTO ended before the wait, and the call waited anyway";
}

// In the check build, a call nothing races is compared at each of the router's
// three places and skipped at none, a refused one included, and a mode change
// at its request and its commit (#1208). Authority reading differently on each
// read would skip every comparison, and find no difference.
TEST_F(RefusalOrderTest, TheCheckBuildComparesACallAtEachPlace) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY compares";
    }
    const std::vector<const char *> kinds = {
        "admit_mode",          "admit_function", "admit_since", "admit_mode skipped", "admit_function skipped",
        "admit_since skipped", "mode_request",   "mode_commit"};
    const auto counts = [&kinds] {
        std::vector<long> out;
        for (const char *kind : kinds) {
            out.push_back(registry::check::hits(kind));
        }
        return out;
    };
    const auto delta = [](const std::vector<long> &before, const std::vector<long> &after) {
        std::vector<long> out;
        for (std::size_t i = 0; i < before.size(); ++i) {
            out.push_back(after[i] - before[i]);
        }
        return out;
    };

    auto before = counts();
    set_mode(RuntimeMode::MANUAL);
    EXPECT_EQ(delta(before, counts()), (std::vector<long>{0, 0, 0, 0, 0, 0, 1, 1}));

    // admit_since is asked ahead of the wait and again once the call has the turn.
    before = counts();
    ASSERT_TRUE(router.execute_call(with_level(request("sim0/dev1", "free")), providers).success);
    EXPECT_EQ(delta(before, counts()), (std::vector<long>{1, 1, 2, 0, 0, 0, 0, 0}));

    // A refused call is compared at each place it reaches: once the function
    // is known, for the latch, and before the wait, for a stale mark.
    stop.engaged = true;
    before = counts();
    expect_refused(with_level(request("sim0/dev1", "free")), kPrecondition, kLatched);
    EXPECT_EQ(delta(before, counts()), (std::vector<long>{1, 1, 0, 0, 0, 0, 0, 0}));
    stop.engaged = false;

    auto stale = with_level(request("sim0/dev1", "free"));
    stale.asked = control::StopMark{stop.count.load(), false};
    stop.come_and_be_cleared();
    before = counts();
    expect_refused(stale, kPrecondition, kStopSince);
    EXPECT_EQ(delta(before, counts()), (std::vector<long>{1, 1, 1, 0, 0, 0, 0, 0}));

    // And on arrival.
    set_mode(RuntimeMode::IDLE);
    before = counts();
    expect_refused(with_level(request("sim0/dev1", "free")), kPrecondition, kIdle);
    EXPECT_EQ(delta(before, counts()), (std::vector<long>{1, 0, 0, 0, 0, 0, 0, 0}));
}

// A stop that engages between the latch and the count of the check build's
// reading, and is cleared once the router has seen it, leaves that reading and
// the next the same. The count read on either side of the latch shows it, and
// the comparison is skipped: compared, the unit would admit what the router
// refused. The latch's questions in a client's call, in the check build: 1 the
// call's stop mark, 2 and 3 the readings around the mode gates, 4 the reading
// before the function's checks, 5 the router's own. With that reading
// unsteady, no reading follows the function's checks.
TEST_F(RefusalOrderTest, TheCheckBuildSkipsAReadingAStopCameThrough) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY compares";
    }
    set_mode(RuntimeMode::MANUAL);
    std::vector<std::string> differences;
    const auto previous = registry::check::set_difference_handler(
        [&differences](const char *kind, const std::string &, const std::string &) { differences.emplace_back(kind); });
    const long skipped = registry::check::hits("admit_function skipped");
    stop.script = [this](int question) {
        if (question == 4) {
            ++stop.count;  // the stop engages after its latch was read free
            return false;
        }
        return question == 5;  // the router sees it, and it is cleared
    };
    expect_refused(with_level(request("sim0/dev1", "free")), kPrecondition, kLatched);
    stop.script = nullptr;
    registry::check::set_difference_handler(previous);
    EXPECT_TRUE(differences.empty()) << differences.front();
    EXPECT_EQ(registry::check::hits("admit_function skipped") - skipped, 1);
}

// The comparison is of the whole refusal, not only whether a call was refused.
// A hook that makes outputs safe and carries a FAULT-request mark is a
// combination the runtime never builds: the router refuses it for the FAULT,
// the unit (which drops the mark) for IDLE. Both refuse, with other messages.
TEST_F(RefusalOrderTest, TheCheckBuildComparesTheMessageOfARefusal) {
    if (!registry::check::enabled()) {
        GTEST_SKIP() << "only a build with ANOLIS_CHECK_INVENTORY compares";
    }
    std::vector<std::string> differences;
    const auto previous = registry::check::set_difference_handler(
        [&differences](const char *kind, const std::string &, const std::string &) { differences.emplace_back(kind); });
    auto odd = with_level(request("sim0/dev1", "free"));
    odd.is_automated = true;
    odd.makes_safe = true;
    odd.fault_requests_at_transition = mode.authority_reading().fault_requests + 1;
    expect_refused(odd, kPrecondition, kFaultDuring);
    registry::check::set_difference_handler(previous);
    EXPECT_EQ(differences, std::vector<std::string>{"admit_mode"});
}

TEST_F(RefusalOrderTest, AHooksCallAfterAWait) {
    set_mode(RuntimeMode::MANUAL);
    auto hook = with_level(request("sim0/dev1", "manual_only"));
    hook.is_automated = true;
    hook.fault_requests_at_transition = 0;

    mock->while_waiting_for_session = [this] {
        stop.engaged = true;
        set_mode(RuntimeMode::FAULT);
    };
    expect_refused(hook, kPrecondition, kLatched);

    stop.engaged = false;
    set_mode(RuntimeMode::MANUAL);
    hook.fault_requests_at_transition = 1;
    mock->while_waiting_for_session = [this] {
        set_mode(RuntimeMode::FAULT);
        set_mode(RuntimeMode::MANUAL);
        set_mode(RuntimeMode::IDLE);
    };
    expect_refused(hook, kPrecondition, kFaultDuring);

    set_mode(RuntimeMode::MANUAL);
    hook.fault_requests_at_transition.reset();
    mock->while_waiting_for_session = [this] { set_mode(RuntimeMode::IDLE); };
    expect_refused(hook, kPrecondition, kIdle);
}

// A stop that came and was cleared while a call waited: the latch no longer
// holds, and the call is refused all the same (#1196). So is one that only
// configures, as the latch would refuse it.
TEST_F(RefusalOrderTest, ACallThatWaitedThroughAStopIsRefusedAfterTheClear) {
    set_mode(RuntimeMode::MANUAL);
    mock->while_waiting_for_session = [this] { stop.come_and_be_cleared(); };
    const auto free = with_level(request("sim0/dev1", "free"));
    EXPECT_FALSE(expect_refused(free, kPrecondition, kStopSince).may_have_been_written);
    expect_refused(with_level(request("sim0/dev1", "tune")), kPrecondition, kStopSince);
    expect_refused(from_hook(with_level(request("sim0/dev1", "quick"))), kPrecondition, kStopSince);

    // It is told of the stop before the mode it ended in, and of the latch while that holds.
    mock->while_waiting_for_session = [this] {
        stop.come_and_be_cleared();
        set_mode(RuntimeMode::IDLE);
    };
    expect_refused(free, kPrecondition, kStopSince);
    set_mode(RuntimeMode::MANUAL);
    mock->while_waiting_for_session = [this] {
        ++stop.count;
        stop.engaged = true;
    };
    expect_refused(free, kPrecondition, kLatched);
    stop.engaged = false;

    // One made after the clear is sent, and the refused ones did not start its interval.
    mock->while_waiting_for_session = nullptr;
    EXPECT_TRUE(router.execute_call(free, providers).success);
}

// What only reads, and what makes outputs safe, is sent.
TEST_F(RefusalOrderTest, AReadAndACallThatMakesSafePassAStopThatCameWhileTheyWaited) {
    set_mode(RuntimeMode::MANUAL);
    mock->while_waiting_for_session = [this] { stop.come_and_be_cleared(); };
    EXPECT_TRUE(router.execute_call(with_level(request("sim0/dev1", "look")), providers).success);
    auto safe = with_level(request("sim0/dev1", "quick"));
    safe.safe_state = true;
    EXPECT_TRUE(router.execute_call(safe, providers).success);
    auto hook = from_hook(with_level(request("sim0/dev1", "quick")));
    hook.makes_safe = true;
    EXPECT_TRUE(router.execute_call(hook, providers).success);
    EXPECT_EQ(sent, 3);
}

// A tree's tick, or a transition's hooks, can go on after a stop and its clear
// with what was decided before. The call is refused as it arrives, and the tree
// is not charged a failed call, though the mode is AUTO again.
TEST_F(RefusalOrderTest, ACallDecidedBeforeAStopIsRefusedThoughItIsMadeAfterTheClear) {
    set_mode(RuntimeMode::MANUAL);
    set_mode(RuntimeMode::AUTO);
    auto tree = from_tree(with_level(request("sim0/dev1", "quick")));
    tree.asked = router.stop_mark();
    EXPECT_TRUE(router.execute_call(tree, providers).success);
    stop.come_and_be_cleared();
    bool waited = false;
    mock->while_waiting_for_session = [&waited] { waited = true; };
    EXPECT_TRUE(expect_refused(tree, kPrecondition, kStopSince).automation_stopped);
    EXPECT_FALSE(waited);
    tree.asked = router.stop_mark();
    EXPECT_TRUE(router.execute_call(tree, providers).success);
}

// Asked for while the latch held, and made once it is cleared: no stop has come
// in between, and it is refused all the same. While the latch holds it is the
// latch that refuses it.
TEST_F(RefusalOrderTest, ACallAskedForWhileTheLatchHeldIsRefusedAfterTheClear) {
    set_mode(RuntimeMode::MANUAL);
    stop.engaged = true;
    ++stop.count;
    auto call = with_level(request("sim0/dev1", "quick"));
    call.asked = router.stop_mark();
    expect_refused(call, kPrecondition, kLatched);
    stop.engaged = false;
    expect_refused(call, kPrecondition, kStopSince);
    call.asked = router.stop_mark();
    EXPECT_TRUE(router.execute_call(call, providers).success);
}

// A safe-state call is asked only whether what it names is there and whether its
// arguments fit.
TEST_F(RefusalOrderTest, ASafeStateCallIsRefusedOnlyForWhatItNamesOrItsArguments) {
    stop.engaged = true;
    const auto safe = [](control::CallRequest req) {
        req.safe_state = true;
        return req;
    };
    ASSERT_EQ(mode.current_mode(), RuntimeMode::IDLE);

    expect_refused(safe(request("no-slash", "x")), kInvalid, "Invalid device handle");
    available = false;
    expect_refused(safe(request("sim0/dev1", "fault_only")), kUnavailable, "Provider not available");
    available = true;
    expect_refused(safe(request("sim0/dev1", "fault_only")), kInvalid, "level");
    EXPECT_TRUE(router.execute_call(safe(with_level(request("sim0/dev1", "fault_only"))), providers).success);
    EXPECT_TRUE(router.execute_call(safe(with_level(request("sim0/dev1", "free"))), providers).success);
    EXPECT_TRUE(router.execute_call(safe(with_level(request("sim0/dev1", "free"))), providers).success);
    EXPECT_EQ(sent, 3);
}

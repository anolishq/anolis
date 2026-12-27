#include "registry/device_registry.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "mocks/mock_provider_handle.hpp"

using namespace anolis;
using namespace testing;
using namespace anolis::tests;

namespace {

// A provider whose ListDevices answers with the given ids, each described with
// one double signal, or fails to describe when `describable` is false.
std::shared_ptr<NiceMock<MockProviderHandle>> provider_listing(const std::string &provider_id,
                                                               std::vector<std::string> ids, bool describable = true) {
    auto provider = std::make_shared<NiceMock<MockProviderHandle>>();
    provider->_id = provider_id;
    ON_CALL(*provider, provider_id()).WillByDefault(ReturnRef(provider->_id));
    ON_CALL(*provider, is_available()).WillByDefault(Return(true));
    ON_CALL(*provider, list_devices(_)).WillByDefault(Invoke([ids](std::vector<Device> &devices) {
        for (const auto &id : ids) {
            Device dev;
            dev.set_device_id(id);
            devices.push_back(dev);
        }
        return true;
    }));
    ON_CALL(*provider, describe_device(_, _))
        .WillByDefault(Invoke([describable](const std::string &id, DescribeDeviceResponse &response) {
            if (!describable) {
                return false;
            }
            response.mutable_device()->set_device_id(id);
            auto *sig = response.mutable_capabilities()->add_signals();
            sig->set_signal_id("temp");
            sig->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
            return true;
        }));
    return provider;
}

}  // namespace

// The registry converts a provider's description once, into native types
// (#1098): every ArgSpec field, a bound only when the provider set it, a
// category by number, and the description the runtime reads.
TEST(DeviceRegistryTest, InspectionConvertsTheDescriptionToNativeTypes) {
    namespace adpp = anolis::deviceprovider::v1;
    // A category the protocol does not name is the point of this one.
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    const auto unnamed_category = static_cast<adpp::FunctionPolicy_Category>(7);
    auto provider = provider_listing("sim0", {"dev0"});
    ON_CALL(*provider, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
            auto *device = response.mutable_device();
            device->set_device_id(id);
            device->set_label("Heater");
            device->set_type_id("sim.heater");
            device->set_type_version("2");
            (*device->mutable_tags())["zone"] = "a";
            (*device->mutable_tags())["anolis.claim"] = "bus0";
            auto *caps = response.mutable_capabilities();
            auto *sig = caps->add_signals();
            sig->set_signal_id("temp");
            sig->set_value_type(adpp::VALUE_TYPE_UINT64);

            auto *bounded = caps->add_functions();
            bounded->set_name("set");
            bounded->set_function_id(1);
            bounded->mutable_policy()->set_category(unnamed_category);
            auto *duty = bounded->add_args();
            duty->set_name("duty");
            duty->set_type(adpp::VALUE_TYPE_DOUBLE);
            duty->set_unit("%");
            duty->set_description("Duty cycle");
            duty->set_required(true);
            duty->set_min_double(0.0);
            duty->set_max_double(100.0);
            duty->set_min_int64(-2);
            duty->set_max_int64(2);
            duty->set_min_uint64(1);
            duty->set_max_uint64(9);
            duty->add_allowed_values("low");
            duty->add_allowed_values("high");
            auto *note = bounded->add_args();
            note->set_name("note");
            note->set_type(adpp::VALUE_TYPE_STRING);

            auto *read = caps->add_functions();
            read->set_name("get");
            read->set_function_id(2);
            read->mutable_policy()->set_category(adpp::FunctionPolicy_Category_CATEGORY_READ);
            return true;
        }));
    registry::DeviceRegistry registry;
    ASSERT_TRUE(registry.discover_provider("sim0", *provider)) << registry.last_error();
    const auto device = registry.get_device_copy("sim0", "dev0");
    ASSERT_TRUE(device.has_value());

    const auto &description = device->capabilities.description;
    EXPECT_EQ(description.label, "Heater");
    EXPECT_EQ(description.type_id, "sim.heater");
    EXPECT_EQ(description.type_version, "2");
    EXPECT_EQ(description.tags, (std::map<std::string, std::string>{{"anolis.claim", "bus0"}, {"zone", "a"}}));
    EXPECT_EQ(device->capabilities.signals_by_id.at("temp").type, values::ValueType::Uint64);

    const auto &set = device->capabilities.functions_by_id.at("set");
    EXPECT_EQ(static_cast<int>(set.category), 7);
    EXPECT_TRUE(registry::is_actuating(set));
    ASSERT_EQ(set.args.size(), 2u);
    const auto &duty = set.args[0];
    EXPECT_EQ(duty.name, "duty");
    EXPECT_EQ(duty.type, values::ValueType::Double);
    EXPECT_EQ(duty.unit, "%");
    EXPECT_EQ(duty.description, "Duty cycle");
    EXPECT_TRUE(duty.required);
    EXPECT_EQ(duty.min_double, 0.0);
    EXPECT_EQ(duty.max_double, 100.0);
    EXPECT_EQ(duty.min_int64, -2);
    EXPECT_EQ(duty.max_int64, 2);
    EXPECT_EQ(duty.min_uint64, 1u);
    EXPECT_EQ(duty.max_uint64, 9u);
    EXPECT_EQ(duty.allowed_values, (std::vector<std::string>{"low", "high"}));
    const auto &note = set.args[1];
    EXPECT_EQ(note.name, "note");
    EXPECT_EQ(note.type, values::ValueType::String);
    EXPECT_FALSE(note.required);
    EXPECT_FALSE(note.min_double || note.max_double || note.min_int64 || note.max_int64 || note.min_uint64 ||
                 note.max_uint64);
    EXPECT_TRUE(note.allowed_values.empty());

    const auto &get = device->capabilities.functions_by_id.at("get");
    EXPECT_EQ(get.category, registry::FunctionCategory::Read);
    EXPECT_FALSE(registry::is_actuating(get));
}

// anolishq/anolis#461: a provider that answers and lists no devices (bread on
// an unpowered bus) is up with an empty inventory, not a failed discovery.
TEST(DeviceRegistryTest, AProviderThatListsNoDevicesDiscoversAnEmptyInventory) {
    registry::DeviceRegistry registry;
    auto sim = provider_listing("sim0", {"dev0"});
    auto bread = provider_listing("bread0", {});
    ASSERT_TRUE(registry.discover_provider("sim0", *sim));

    EXPECT_TRUE(registry.discover_provider("bread0", *bread)) << registry.last_error();
    EXPECT_TRUE(registry.get_devices_for_provider("bread0").empty());
    EXPECT_EQ(registry.get_devices_for_provider("sim0").size(), 1u) << "another provider's devices were touched";
}

// The restart path inspects and then commits with replace: a provider that
// comes back listing nothing replaces its old inventory with none.
TEST(DeviceRegistryTest, ARestartThatListsNoDevicesReplacesTheInventoryWithNone) {
    registry::DeviceRegistry registry;
    auto before = provider_listing("bread0", {"rlht0", "dcmt0"});
    ASSERT_TRUE(registry.discover_provider("bread0", *before));
    ASSERT_EQ(registry.get_devices_for_provider("bread0").size(), 2u);

    auto after = provider_listing("bread0", {});
    std::vector<registry::RegisteredDevice> replacement;
    ASSERT_TRUE(registry.inspect_provider_devices("bread0", *after, replacement)) << registry.last_error();
    EXPECT_TRUE(replacement.empty());
    registry.commit_provider_devices("bread0", std::move(replacement), true);
    EXPECT_TRUE(registry.get_devices_for_provider("bread0").empty());
}

TEST(DeviceRegistryTest, AFailedListDevicesStillFailsDiscovery) {
    registry::DeviceRegistry registry;
    auto provider = provider_listing("bread0", {});
    ON_CALL(*provider, list_devices(_)).WillByDefault(Return(false));
    EXPECT_FALSE(registry.discover_provider("bread0", *provider));
}

// Listed devices none of which describe leave the provider up with none, as
// one surviving device leaves it up with one (anolishq/anolis#461).
TEST(DeviceRegistryTest, ListedDevicesNoneOfWhichDescribeLeaveAnEmptyInventory) {
    registry::DeviceRegistry registry;
    auto provider = provider_listing("bread0", {"rlht0"}, false);
    EXPECT_TRUE(registry.discover_provider("bread0", *provider)) << registry.last_error();
    EXPECT_TRUE(registry.get_devices_for_provider("bread0").empty());
}

// #566: v1 implements no leases. A function that declares requires_lease is
// discovered, and a WARN names it, so it is not silently treated as leased.
TEST(DeviceRegistryTest, AFunctionThatRequiresALeaseIsWarnedAboutAtDiscovery) {
    registry::DeviceRegistry registry;
    auto provider = provider_listing("sim0", {"dev0"});
    ON_CALL(*provider, describe_device(_, _))
        .WillByDefault(Invoke([](const std::string &id, DescribeDeviceResponse &response) {
            response.mutable_device()->set_device_id(id);
            auto *fn = response.mutable_capabilities()->add_functions();
            fn->set_name("take_over");
            fn->set_function_id(1);
            fn->mutable_policy()->set_requires_lease(true);
            return true;
        }));

    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    const bool ok = registry.discover_provider("sim0", *provider);
    std::cerr.rdbuf(old);

    ASSERT_TRUE(ok) << registry.last_error();
    EXPECT_THAT(captured.str(), HasSubstr("sim0/dev0/take_over declares requires_lease"));
    EXPECT_THAT(captured.str(), HasSubstr("[WARN]"));
}

// #558: handles are unique. A provider that lists a device_id twice gets the
// first copy registered once, and committing a provider again without replace
// does not leave two entries for one handle.
namespace {

std::set<std::string> handles_of(const std::vector<registry::RegisteredDevice> &devices) {
    std::set<std::string> handles;
    for (const auto &device : devices) {
        handles.insert(device.get_handle());
    }
    return handles;
}

}  // namespace

TEST(DeviceRegistryTest, ADeviceListedTwiceIsRegisteredOnce) {
    registry::DeviceRegistry registry;
    auto bread = provider_listing("bread0", {"dcmt0", "dcmt0", "rlht0"});
    // Each id is described once, the second copy not at all: publishing keys
    // devices by handle, so the count below holds either way.
    EXPECT_CALL(*bread, describe_device("dcmt0", _)).Times(1);
    EXPECT_CALL(*bread, describe_device("rlht0", _)).Times(1);
    ASSERT_TRUE(registry.discover_provider("bread0", *bread)) << registry.last_error();

    const auto devices = registry.get_all_devices();
    EXPECT_EQ(devices.size(), 2u);
    EXPECT_EQ(handles_of(devices).size(), devices.size());
    EXPECT_EQ(registry.device_count(), 2u);
}

TEST(DeviceRegistryTest, CommittingAProviderAgainWithoutReplaceLeavesOneEntryPerHandle) {
    registry::DeviceRegistry registry;
    auto bread = provider_listing("bread0", {"dcmt0", "rlht0"});
    ASSERT_TRUE(registry.discover_provider("bread0", *bread)) << registry.last_error();
    ASSERT_TRUE(registry.discover_provider("bread0", *bread, false)) << registry.last_error();

    const auto devices = registry.get_all_devices();
    EXPECT_EQ(devices.size(), 2u);
    EXPECT_EQ(handles_of(devices).size(), devices.size());
    EXPECT_EQ(registry.device_count(), 2u);
}

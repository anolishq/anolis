#include "provider/device_codec.hpp"

#include "provider/value_codec.hpp"

namespace anolis {
namespace provider {

namespace {

namespace adpp = anolis::deviceprovider::v1;

static_assert(static_cast<int>(values::FunctionCategory::Unspecified) ==
                  adpp::FunctionPolicy_Category_CATEGORY_UNSPECIFIED &&
              static_cast<int>(values::FunctionCategory::Read) == adpp::FunctionPolicy_Category_CATEGORY_READ &&
              static_cast<int>(values::FunctionCategory::Config) == adpp::FunctionPolicy_Category_CATEGORY_CONFIG &&
              static_cast<int>(values::FunctionCategory::Actuate) == adpp::FunctionPolicy_Category_CATEGORY_ACTUATE);

values::ArgSpec to_arg_spec(const adpp::ArgSpec &arg) {
    values::ArgSpec spec;
    spec.name = arg.name();
    spec.type = to_value_type(arg.type());
    spec.unit = arg.unit();
    spec.description = arg.description();
    spec.required = arg.required();
    if (arg.has_min_double()) spec.min_double = arg.min_double();
    if (arg.has_max_double()) spec.max_double = arg.max_double();
    if (arg.has_min_int64()) spec.min_int64 = arg.min_int64();
    if (arg.has_max_int64()) spec.max_int64 = arg.max_int64();
    if (arg.has_min_uint64()) spec.min_uint64 = arg.min_uint64();
    if (arg.has_max_uint64()) spec.max_uint64 = arg.max_uint64();
    spec.allowed_values.assign(arg.allowed_values().begin(), arg.allowed_values().end());
    return spec;
}

}  // namespace

DescribedDevice to_described_device(const adpp::DescribeDeviceResponse &response) {
    DescribedDevice described;
    const auto &device = response.device();
    described.description.label = device.label();
    described.description.type_id = device.type_id();
    described.description.type_version = device.type_version();
    described.description.tags.insert(device.tags().begin(), device.tags().end());

    const auto &capabilities = response.capabilities();
    described.signals.reserve(static_cast<size_t>(capabilities.signals_size()));
    for (const auto &signal : capabilities.signals()) {
        values::SignalSpec spec;
        spec.signal_id = signal.signal_id();
        spec.label = signal.name();
        spec.unit = signal.unit();
        spec.description = signal.description();
        spec.type = to_value_type(signal.value_type());
        spec.readable = true;                           // All signals readable in v0
        spec.writable = false;                          // No writable signals in v0
        spec.is_polled = (signal.poll_hint_hz() > 0);   // Polled if the provider gave a poll hint
        spec.stale_after_ms = signal.stale_after_ms();  // Provider-declared freshness bound (#220)
        spec.poll_hint_hz = signal.poll_hint_hz();
        described.signals.push_back(std::move(spec));
    }

    described.functions.reserve(static_cast<size_t>(capabilities.functions_size()));
    for (const auto &function : capabilities.functions()) {
        values::FunctionSpec spec;
        spec.function_id = function.function_id();
        spec.function_name = function.name();
        spec.label = function.description();
        // Retain the actuation classification. proto3 yields CATEGORY_UNSPECIFIED
        // when policy is absent, which is the fail-closed default we want. By
        // number, so a category the protocol does not name keeps it.
        spec.category = static_cast<values::FunctionCategory>(static_cast<int>(function.policy().category()));
        spec.allowed_modes.assign(function.policy().allowed_modes().begin(), function.policy().allowed_modes().end());
        spec.min_interval_ms = function.policy().min_interval_ms();
        spec.requires_lease = function.policy().requires_lease();
        for (const auto &arg : function.args()) {
            spec.args.push_back(to_arg_spec(arg));
        }
        described.functions.push_back(std::move(spec));
    }
    return described;
}

}  // namespace provider
}  // namespace anolis

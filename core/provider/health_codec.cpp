#include "provider/health_codec.hpp"

namespace anolis {
namespace provider {

namespace {

namespace adpp = anolis::deviceprovider::v1;

static_assert(static_cast<int>(ProviderState::Unspecified) == adpp::ProviderHealth::STATE_UNSPECIFIED &&
              static_cast<int>(ProviderState::Ok) == adpp::ProviderHealth::STATE_OK &&
              static_cast<int>(ProviderState::Degraded) == adpp::ProviderHealth::STATE_DEGRADED &&
              static_cast<int>(ProviderState::Fault) == adpp::ProviderHealth::STATE_FAULT);
static_assert(static_cast<int>(DeviceState::Unspecified) == adpp::DeviceHealth::STATE_UNSPECIFIED &&
              static_cast<int>(DeviceState::Ok) == adpp::DeviceHealth::STATE_OK &&
              static_cast<int>(DeviceState::Stale) == adpp::DeviceHealth::STATE_STALE &&
              static_cast<int>(DeviceState::Unreachable) == adpp::DeviceHealth::STATE_UNREACHABLE &&
              static_cast<int>(DeviceState::Fault) == adpp::DeviceHealth::STATE_FAULT);

}  // namespace

ProviderReport to_provider_report(const adpp::GetHealthResponse &response) {
    ProviderReport report;
    const auto &provider = response.provider();
    report.state = static_cast<ProviderState>(static_cast<int>(provider.state()));
    report.message = provider.message();
    report.metrics.insert(provider.metrics().begin(), provider.metrics().end());

    report.devices.reserve(static_cast<size_t>(response.devices_size()));
    for (const auto &device : response.devices()) {
        DeviceReport entry;
        entry.device_id = device.device_id();
        entry.state = static_cast<DeviceState>(static_cast<int>(device.state()));
        entry.message = device.message();
        entry.metrics.insert(device.metrics().begin(), device.metrics().end());
        if (device.has_last_seen()) {
            entry.last_seen_epoch_ms =
                static_cast<int64_t>(device.last_seen().seconds()) * 1000 + device.last_seen().nanos() / 1000000;
        }
        report.devices.push_back(std::move(entry));
    }
    return report;
}

}  // namespace provider
}  // namespace anolis

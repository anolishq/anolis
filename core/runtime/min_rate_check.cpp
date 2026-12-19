#include "runtime/min_rate_check.hpp"

#include <algorithm>
#include <format>

namespace anolis {
namespace runtime {

UnsampledMinRates find_unsampled_min_rates(const std::vector<MinRateConfig> &min_rates,
                                           const std::vector<registry::RegisteredDevice> &devices) {
    UnsampledMinRates out;
    for (const auto &rate : min_rates) {
        const auto device = std::find_if(devices.begin(), devices.end(), [&](const auto &candidate) {
            return candidate.get_handle() == rate.device_handle;
        });
        if (device == devices.end()) {
            out.unregistered_devices.push_back(rate);
            continue;
        }
        const auto &signals = device->capabilities.signals_by_id;
        const auto signal = signals.find(rate.signal_id);
        if (signal == signals.end()) {
            out.unsampled.push_back(std::format("{} declares no signal '{}'", rate.device_handle, rate.signal_id));
        } else if (!signal->second.is_polled) {
            out.unsampled.push_back(std::format("{}/{} is not polled: its provider gives it no poll_hint_hz",
                                                rate.device_handle, rate.signal_id));
        }
    }
    return out;
}

}  // namespace runtime
}  // namespace anolis

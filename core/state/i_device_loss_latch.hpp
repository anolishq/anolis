#pragma once

/**
 * @file i_device_loss_latch.hpp
 * @brief Read-only view of the per-device loss latch.
 *
 * CallRouter consults this to refuse behaviour-tree calls to a device that went
 * unreachable and has not been deliberately re-armed, and the status report
 * lists the latched devices. DeviceLossBook keeps the latch (#1165); this keeps
 * its readers off its inputs.
 */

#include <string>
#include <vector>

namespace anolis {
namespace state {

class IDeviceLossLatch {
public:
    virtual ~IDeviceLossLatch() = default;

    /** @brief True while this device is latched against autonomous actuation. */
    virtual bool is_latched(const std::string &device_handle) const = 0;

    /**
     * @brief Handles currently latched, for the status surface.
     *
     * A latch means a real actuator is refusing automation. Log lines are not a
     * surface an operator watches, so it is reported on GET /v0/runtime/status.
     */
    virtual std::vector<std::string> latched() const = 0;
};

}  // namespace state
}  // namespace anolis

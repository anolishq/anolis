#pragma once

/**
 * @file definition_check.hpp
 * @brief Checks the names an automation definition uses against the devices
 *        the providers reported (#824).
 *
 * Report only: a finding says that the machine has no such device, function or
 * signal, not that a run will fail, since a definition may never reach the use.
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "control/safe_state.hpp"
#include "registry/inventory.hpp"
#include "values/value.hpp"

namespace anolis {
namespace control {
class CallRouter;
}  // namespace control

namespace automation {

/** @brief One place where the definition calls a device or reads a signal. */
struct DeclaredUse {
    enum class Kind { Call, Signal };
    Kind kind = Kind::Call;
    std::string where;  ///< Names the place in the log. Engine vocabulary: never on the wire.
    // Unset when the value is only known while automation runs, or, with its
    // `_left_out`, when the definition gives none.
    std::optional<std::string> device_handle;
    std::optional<std::string> name;  ///< The function or the signal.
    bool device_left_out = false;
    bool name_left_out = false;
    std::optional<std::map<std::string, values::Value>> args;
    std::string args_error;  ///< Why literal arguments could not be read; `args` is then empty.
};

/** @brief A device, function, signal or argument that does not fit the machine. */
struct DefinitionFinding {
    enum class Cause {
        UnknownDevice,
        DeviceAbsent,      ///< Its provider reports it unreachable: a machine fault, not a wrong name (#465).
        DeviceUnverified,  ///< Missing, and its provider's health is not known (#995), or it could not be registered.
        UnknownFunction,
        NotAllowedInAuto,  ///< The function's allowed_modes leaves out AUTO (#566).
        InvalidArguments,
        UnknownSignal,
        SignalNotPolled  ///< The device has it, but its provider gives it no poll hint (#1173).
    };
    Cause cause = Cause::UnknownDevice;
    std::string device_handle;
    std::optional<std::string> function;
    std::optional<std::string> signal_id;
    std::string message;
    std::vector<std::string> where;  ///< Every place with this finding, for the log.
};

const char *to_string(DefinitionFinding::Cause cause);

struct UseCounts {
    size_t calls = 0;
    size_t call_arguments = 0;
    size_t signals = 0;
};

struct DefinitionCheck {
    std::vector<DefinitionFinding> findings;  ///< In order of device, function, signal.
    UseCounts checked;                        ///< A verdict was reached.
    UseCounts not_checked;
    std::vector<std::string> unchecked;  ///< What was not checked, for the log.
};

/**
 * @brief What one provider's health said of its missing devices.
 *
 * Kept from the first read that succeeds after each start of the provider. It
 * speaks only for the generation
 * it was read under: once the provider is withdrawn or published again, a
 * missing device is unverified until the next is read.
 */
struct MissingReport {
    std::uint64_t generation = 0;
    control::AbsentDevices absent;
    std::string unreadable;  ///< Why the health could not be read; empty when it was.
};
using MissingReports = std::map<std::string, MissingReport>;  // by provider id

/** @brief Check every use against one inventory. Talks to no provider. */
DefinitionCheck check_definition(const registry::Inventory &inventory, const control::CallRouter &call_router,
                                 const std::vector<DeclaredUse> &uses, const MissingReports &missing);

}  // namespace automation
}  // namespace anolis

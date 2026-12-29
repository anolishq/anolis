#include "automation/definition_check.hpp"

#include <algorithm>
#include <format>
#include <tuple>

#include "control/call_router.hpp"

namespace anolis {
namespace automation {

namespace {

using Cause = DefinitionFinding::Cause;

// Why `handle`, which the inventory lacks, is missing.
std::pair<Cause, std::string> judge_missing(const registry::Inventory &inventory, const std::string &handle,
                                            const MissingReports &missing) {
    const auto slash = handle.find('/');
    const std::string provider = handle.substr(0, slash);
    const std::string device = slash == std::string::npos ? std::string() : handle.substr(slash + 1);
    const std::string lacks = std::format("{} lists no device '{}'", provider, device);
    const auto unverified = [&](const std::string &why) {
        return std::pair(Cause::DeviceUnverified,
                         std::format("{}, and {}, so whether it is missing or misspelt is unknown", lacks, why));
    };

    const auto *published = inventory.find_provider(provider);
    if (published == nullptr) {
        return {Cause::UnknownDevice, lacks};
    }
    const auto report = missing.find(provider);
    if (report == missing.end() || report->second.generation != published->generation) {
        return unverified("its health has not been read since a restart began");
    }
    if (!report->second.unreadable.empty()) {
        return unverified(std::format("its health could not be read ({})", report->second.unreadable));
    }
    if (const auto absent = report->second.absent.find(handle); absent != report->second.absent.end()) {
        return {Cause::DeviceAbsent,
                std::format("{} reports device '{}' missing: {}", provider, device, absent->second)};
    }
    return {Cause::UnknownDevice, lacks};
}

}  // namespace

const char *to_string(Cause cause) {
    switch (cause) {
        case Cause::UnknownDevice:
            return "unknown_device";
        case Cause::DeviceAbsent:
            return "device_absent";
        case Cause::DeviceUnverified:
            return "device_unverified";
        case Cause::UnknownFunction:
            return "unknown_function";
        case Cause::InvalidArguments:
            return "invalid_arguments";
        case Cause::UnknownSignal:
            return "unknown_signal";
    }
    return "unknown_device";
}

DefinitionCheck check_definition(const registry::Inventory &inventory, const control::CallRouter &call_router,
                                 const std::vector<DeclaredUse> &uses, const MissingReports &missing) {
    DefinitionCheck result;
    const auto key = [](const DefinitionFinding &f) {
        return std::tie(f.device_handle, f.function, f.signal_id, f.cause, f.message);
    };

    for (const auto &use : uses) {
        const bool call = use.kind == DeclaredUse::Kind::Call;
        const std::string target =
            std::format("{}/{}", use.device_handle.value_or("(device set while running)"),
                        use.name.value_or(call ? "(function set while running)" : "(signal set while running)"));
        const auto skip = [&](size_t UseCounts::*count, const std::string &what) {
            ++(result.not_checked.*count);
            if (std::ranges::find(result.unchecked, what) == result.unchecked.end()) {
                result.unchecked.push_back(what);
            }
        };
        const auto find = [&](Cause cause, const std::string &message) {
            DefinitionFinding finding;
            finding.cause = cause;
            finding.device_handle = *use.device_handle;
            (call ? finding.function : finding.signal_id) = use.name;
            finding.message = message;
            const auto same =
                std::ranges::find_if(result.findings, [&](const auto &other) { return key(other) == key(finding); });
            if (same != result.findings.end()) {
                same->where.push_back(use.where);
                return;
            }
            finding.where.push_back(use.where);
            result.findings.push_back(std::move(finding));
        };
        const auto count = call ? &UseCounts::calls : &UseCounts::signals;

        const registry::RegisteredDevice *device = nullptr;
        bool reached = false;  // a verdict on the call's function, or the signal
        bool exists = false;
        if (use.device_handle) {
            device = inventory.find_device(*use.device_handle);
            if (device == nullptr) {
                const auto [cause, message] = judge_missing(inventory, *use.device_handle, missing);
                find(cause, message);
                reached = cause == Cause::UnknownDevice;
            } else if (use.name) {
                reached = true;
                exists = call ? device->capabilities.functions_by_id.contains(*use.name)
                              : device->capabilities.signals_by_id.contains(*use.name);
                if (!exists) {
                    find(call ? Cause::UnknownFunction : Cause::UnknownSignal,
                         std::format("{} not found: {} on device {}", call ? "Function" : "Signal",
                                     use.name->empty() ? "(no name given)" : *use.name, *use.device_handle));
                }
            }
        }
        if (reached) {
            ++(result.checked.*count);
        } else {
            skip(count, target);
        }
        if (!call) {
            continue;
        }

        // Without its function there is nothing to check the arguments against.
        if (!exists || (!use.args && use.args_error.empty())) {
            skip(&UseCounts::call_arguments, "the arguments of " + target);
            continue;
        }
        ++result.checked.call_arguments;
        std::string error = use.args_error;
        if (error.empty()) {
            control::CallRequest request;
            request.device_handle = *use.device_handle;
            request.function_name = *use.name;
            request.args = *use.args;
            if (call_router.validate_call(inventory, request, error)) {
                continue;
            }
        }
        find(Cause::InvalidArguments, error);
    }

    std::ranges::sort(result.findings, [&](const auto &a, const auto &b) { return key(a) < key(b); });
    return result;
}

}  // namespace automation
}  // namespace anolis

#include "automation/definition_check.hpp"

#include <format>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "control/call_router.hpp"
#include "control/mode_manager.hpp"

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
    const auto found = missing.find(provider);
    const MissingReport *report =
        found != missing.end() && found->second.generation == published->generation ? &found->second : nullptr;
    if (report != nullptr) {
        if (const auto absent = report->absent.find(handle); absent != report->absent.end()) {
            return {Cause::DeviceAbsent,
                    std::format("{} reports device '{}' missing: {}", provider, device, absent->second)};
        }
    }
    if (const auto skipped = published->unregistered.find(device); skipped != published->unregistered.end()) {
        return {Cause::DeviceUnverified, std::format("{} lists device '{}', but it could not be registered: {}",
                                                     provider, device, skipped->second)};
    }
    if (report == nullptr) {
        return unverified("its health has not been read since a restart began");
    }
    if (!report->unreadable.empty()) {
        return unverified(std::format("its health could not be read ({})", report->unreadable));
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
        case Cause::NotAllowedInAuto:
            return "not_allowed_in_auto";
        case Cause::InvalidArguments:
            return "invalid_arguments";
        case Cause::UnknownSignal:
            return "unknown_signal";
        case Cause::SignalNotPolled:
            return "signal_not_polled";
    }
    return "unknown_device";
}

DefinitionCheck check_definition(const registry::Inventory &inventory, const control::CallRouter &call_router,
                                 const std::vector<DeclaredUse> &uses, const MissingReports &missing) {
    DefinitionCheck result;
    // One finding however many places have it, in order of device, function, signal.
    std::map<std::tuple<std::string, std::optional<std::string>, std::optional<std::string>, Cause, std::string>,
             std::vector<std::string>>
        findings;
    std::set<std::string> unchecked;
    const auto label = [](const std::optional<std::string> &value, bool left_out, const char *what) {
        return value ? *value
                     : (left_out ? std::format("(no {} given)", what) : std::format("({} set while running)", what));
    };

    for (const auto &use : uses) {
        const bool call = use.kind == DeclaredUse::Kind::Call;
        const std::string target = label(use.device_handle, use.device_left_out, "device") + "/" +
                                   label(use.name, use.name_left_out, call ? "function" : "signal");
        const auto skip = [&](size_t UseCounts::*count, const std::string &what) {
            ++(result.not_checked.*count);
            if (unchecked.insert(what).second) {
                result.unchecked.push_back(what);
            }
        };
        const auto find = [&](Cause cause, const std::string &message) {
            findings[{*use.device_handle, call ? use.name : std::nullopt, call ? std::nullopt : use.name, cause,
                      message}]
                .push_back(use.where);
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
                const auto &functions = device->capabilities.functions_by_id;
                const auto function = call ? functions.find(*use.name) : functions.end();
                const auto &signals = device->capabilities.signals_by_id;
                const auto signal = call ? signals.end() : signals.find(*use.name);
                exists = call ? function != functions.end() : signal != signals.end();
                // The flag StateCache picks what it polls by. The message does not say
                // that no reading arrives: a provider may send one nobody asked for.
                if (signal != signals.end() && !signal->second.is_polled) {
                    find(Cause::SignalNotPolled,
                         std::format("{}/{} is not polled: its provider gives it no poll_hint_hz", *use.device_handle,
                                     *use.name));
                }
                if (function != functions.end()) {
                    const std::string automatic = mode_to_string(RuntimeMode::AUTO);
                    if (const auto modes = control::CallRouter::modes_excluding(function->second, automatic)) {
                        find(Cause::NotAllowedInAuto, std::format("{} is allowed only in {}; automation runs in {}",
                                                                  *use.name, *modes, automatic));
                    }
                }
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

    for (auto &[key, where] : findings) {
        const auto &[device_handle, function, signal_id, cause, message] = key;
        result.findings.push_back({cause, device_handle, function, signal_id, message, std::move(where)});
    }
    return result;
}

}  // namespace automation
}  // namespace anolis

#pragma once

/**
 * @file provider_lifecycle.hpp
 * @brief Starting a provider and learning its devices, in the runtime's own types (#1101).
 *
 * What the host does before the kernel has the session (kernel RFC, D2).
 */

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "values/device.hpp"
#include "values/status.hpp"

namespace anolis {
namespace provider {

/**
 * @brief Why one exchange failed: its own status and message (#950).
 *
 * `last_error()` and `last_status_code()` are provider-wide and are read after
 * the exchange has released the session, so another thread's exchange can
 * overwrite them first. An exchange that fills this in never reports another
 * one's failure.
 */
struct ExchangeError {
    values::Status code = values::Status::Ok;
    std::string message;
    // Whether the request may have reached the provider. True unless the
    // session knows it stopped before writing, so an error built anywhere, a
    // mock's included, never claims a send did not happen (K8, #1131).
    bool may_have_been_written = true;
    // The provider was sent the request and did not answer it in time, so this
    // says nothing about the device (#986). Set by the session alone, and never
    // to be guessed from `code`: a provider's own answer can be DeadlineExceeded.
    bool no_reply = false;
};

/** @brief An exchange's value, or its own error. */
template <typename T>
class Result {
public:
    Result(T value) : outcome_(std::move(value)) {}              // NOLINT(google-explicit-constructor)
    Result(ExchangeError error) : outcome_(std::move(error)) {}  // NOLINT(google-explicit-constructor)

    bool ok() const { return std::holds_alternative<T>(outcome_); }
    explicit operator bool() const { return ok(); }
    const T &value() const { return std::get<T>(outcome_); }
    T &value() { return std::get<T>(outcome_); }
    const ExchangeError &error() const { return std::get<ExchangeError>(outcome_); }

private:
    std::variant<T, ExchangeError> outcome_;
};

/** @brief What a provider said in its handshake. */
struct Handshake {
    std::string provider_name;
    std::string provider_version;
    std::map<std::string, std::string> metadata;
};

/** @brief One device as its provider describes it, each list in the order declared. */
struct DescribedDevice {
    values::DeviceDescription description;
    std::vector<values::SignalSpec> signals;
    std::vector<values::FunctionSpec> functions;
};

/**
 * @brief Starting, stopping and discovering a provider.
 *
 * Starting a provider and discovering its devices happen before the kernel is
 * given the session.
 */
class ProviderLifecycle {
public:
    virtual ~ProviderLifecycle() = default;

    /**
     * @brief Start the provider and complete its handshake.
     *
     * With `budget`, the whole start, handshake and readiness included, ends
     * within it (#556); without it each stage waits its own timeout.
     */
    virtual Result<Handshake> start(std::optional<std::chrono::milliseconds> budget) = 0;

    /**
     * @brief Stop the provider process and mark the session unavailable.
     *
     * Idempotent. Used before a restart so a wedged process is gone before its
     * replacement starts (#326).
     *
     * @return true once the process and everything it started have exited;
     *         false if any of it is still running (#563)
     */
    virtual bool stop() = 0;

    /** @brief The provider's device ids, in the order it lists them. */
    virtual Result<std::vector<std::string>> list_devices() = 0;

    /** @brief One device's description, signals and functions. */
    virtual Result<DescribedDevice> describe_device(const std::string &device_id) = 0;
};

}  // namespace provider
}  // namespace anolis

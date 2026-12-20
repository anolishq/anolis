#pragma once

/**
 * @file i_provider_handle.hpp
 * @brief Abstract provider-session interface used by the runtime core.
 */

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "protocol.pb.h"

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
    anolis::deviceprovider::v1::Status_Code code = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
};

/**
 * @brief Asked once a call has the session, immediately before it is sent.
 *
 * Returning false withdraws the call: nothing is sent. It runs on the caller's
 * thread with the session held, so it must not start another exchange.
 */
using DispatchCheck = std::function<bool()>;

/**
 * @brief Abstract handle for a connected provider session.
 *
 * Runtime subsystems depend on this interface rather than `ProviderHandle`
 * directly so tests can substitute mocks and alternate implementations.
 *
 * Threading:
 * Callers may use a handle from multiple runtime threads. Implementations are
 * expected to provide the synchronization needed for their own transport/session
 * state.
 *
 * Error handling:
 * RPC-like methods return `false` on transport failure, protocol failure, or
 * provider-declared non-OK status. Callers inspect `last_error()` and
 * `last_status_code()` for the most recent failure details.
 */
class IProviderHandle {
public:
    virtual ~IProviderHandle() = default;

    /**
     * @brief Start the provider session and perform any required readiness handshake.
     *
     * A successful return means the handle is ready for normal RPC operations.
     */
    virtual bool start() = 0;

    /**
     * @brief Report whether the provider session is currently usable.
     */
    virtual bool is_available() const = 0;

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

    /**
     * @brief Execute the ADPP `Hello` handshake.
     */
    virtual bool hello(anolis::deviceprovider::v1::HelloResponse &response) = 0;

    /**
     * @brief List the devices currently exposed by the provider.
     */
    virtual bool list_devices(std::vector<anolis::deviceprovider::v1::Device> &devices) = 0;

    /**
     * @brief Fetch full capability metadata for one provider-local device.
     */
    virtual bool describe_device(const std::string &device_id,
                                 anolis::deviceprovider::v1::DescribeDeviceResponse &response) = 0;

    /**
     * @brief Read one or more signals from a device.
     *
     * Implementations are expected to block until a response or timeout.
     *
     * `status` is the code for THIS read, set on every path: CODE_OK on
     * success, the provider's code when it answered with an error, or a
     * transport-class code (UNAVAILABLE / DEADLINE_EXCEEDED) when it did not
     * answer at all. Callers that need to classify a failure must use this
     * rather than `last_status_code()`, which is provider-wide and can be
     * overwritten by a concurrent RPC on another thread between the failing
     * read returning and the caller looking.
     */
    virtual bool read_signals(const std::string &device_id, const std::vector<std::string> &signal_ids,
                              anolis::deviceprovider::v1::ReadSignalsResponse &response,
                              anolis::deviceprovider::v1::Status_Code &status) = 0;

    /**
     * @brief read_signals() that also gives this read's own failure message.
     *
     * The default takes the message from last_error(), so it is only as good
     * as that; ProviderHandle fills it in before releasing the session.
     */
    virtual bool read_signals(const std::string &device_id, const std::vector<std::string> &signal_ids,
                              anolis::deviceprovider::v1::ReadSignalsResponse &response, ExchangeError &error) {
        const bool ok = read_signals(device_id, signal_ids, response, error.code);
        if (!ok) {
            error.message = last_error();
        }
        return ok;
    }

    /**
     * @brief Execute a device function call.
     *
     * `function_id` and `function_name` are both provided so callers can route
     * by numeric or symbolic selector while preserving the resolved mapping sent
     * over the provider protocol.
     */
    virtual bool call(const std::string &device_id, uint32_t function_id, const std::string &function_name,
                      const std::map<std::string, anolis::deviceprovider::v1::Value> &args,
                      anolis::deviceprovider::v1::CallResponse &response) = 0;

    /**
     * @brief call() that asks `may_dispatch` last, and gives this call's own
     * failure code and message.
     *
     * A call can wait for the session behind a poll or a health read, so what
     * allowed it may no longer hold when its turn comes (#1004). When
     * `may_dispatch` returns false, this returns false and sends nothing. The
     * caller knows why it refused, so `error` says nothing about it.
     *
     * The default has no session to wait on. It takes the failure from
     * last_status_code() and last_error(), so it is only as good as those;
     * ProviderHandle fills it in before releasing the session.
     */
    virtual bool call(const std::string &device_id, uint32_t function_id, const std::string &function_name,
                      const std::map<std::string, anolis::deviceprovider::v1::Value> &args,
                      anolis::deviceprovider::v1::CallResponse &response, ExchangeError &error,
                      const DispatchCheck &may_dispatch) {
        if (!may_dispatch()) {
            return false;
        }
        const bool ok = call(device_id, function_id, function_name, args, response);
        if (!ok) {
            error.code = last_status_code();
            error.message = last_error();
        }
        return ok;
    }

    /**
     * @brief Fetch provider-reported health via the ADPP GetHealth RPC.
     *
     * The response carries the provider's own view: provider-level state and
     * metrics plus per-device DeviceHealth entries, including devices the
     * provider expected but could not bring up (reported UNREACHABLE) that are
     * therefore absent from the runtime registry.
     */
    virtual bool get_health(anolis::deviceprovider::v1::GetHealthResponse &response) = 0;

    /**
     * @brief GetHealth that gives up when the session stays busy for `max_wait`.
     *
     * One exchange is in flight per session, so a plain get_health() queues
     * behind a stuck call for up to that call's timeout (#411). This waits at
     * most `max_wait` for the session and returns false without sending
     * anything when it is still busy. Once sent, the exchange keeps the
     * normal timeout: cutting it short would mark the session unhealthy.
     * The default has no session to wait on and calls get_health().
     */
    virtual bool try_get_health(anolis::deviceprovider::v1::GetHealthResponse &response,
                                std::chrono::milliseconds max_wait) {
        (void)max_wait;
        return get_health(response);
    }

    /**
     * @brief Get the most recent human-readable failure string.
     *
     * Returned by value: implementations may be called concurrently and copy
     * the string under their own lock, so a reference could not stay valid.
     */
    virtual std::string last_error() const = 0;

    /**
     * @brief Get the most recent provider status code associated with a call.
     */
    virtual anolis::deviceprovider::v1::Status_Code last_status_code() const = 0;

    /**
     * @brief Get the configured runtime-facing provider identifier.
     */
    virtual const std::string &provider_id() const = 0;
};

}  // namespace provider
}  // namespace anolis

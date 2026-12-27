/**
 * @file provider_handle.cpp
 * @brief Synchronous ADPP client logic for one spawned provider process.
 *
 * The handle serializes RPCs over one stdio transport, performs the initial
 * `Hello`/`WaitReady` lifecycle handshake, and marks the session unhealthy on
 * transport or protocol-correlation failures.
 */

#include "provider_handle.hpp"

#include <chrono>
#include <format>
#include <iostream>
#include <thread>

#include "anolis_build_config.hpp"
#include "logging/logger.hpp"
#include "provider/device_codec.hpp"

namespace anolis {
namespace provider {

ProviderHandle::ProviderHandle(const std::string &provider_id, const std::string &executable_path,
                               const std::vector<std::string> &args, int timeout_ms, int hello_timeout_ms,
                               int ready_timeout_ms, int shutdown_timeout_ms)
    : process_(provider_id, executable_path, args, shutdown_timeout_ms),
      next_request_id_(1),
      timeout_ms_(timeout_ms),
      hello_timeout_ms_(hello_timeout_ms),
      ready_timeout_ms_(ready_timeout_ms) {}

bool ProviderHandle::stop() {
    // Under mutex_ so an in-flight request finishes before its pipes close, and
    // the flag first so every later request and is_available() see it.
    std::lock_guard<std::timed_mutex> lock(mutex_);
    session_healthy_.store(false, std::memory_order_release);
    return process_.shutdown();
}

Result<Handshake> ProviderHandle::start(std::optional<std::chrono::milliseconds> budget) {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (budget) {
        deadline = std::chrono::steady_clock::now() + *budget;
    }
    Handshake handshake;
    if (!start_impl(deadline, handshake)) {
        // The failed exchange's code: DeadlineExceeded when Hello or WaitReady
        // did not answer in time, the budget included. A start that failed
        // before any exchange, as when the process did not start, has none,
        // and is Unavailable.
        const values::Status code = to_status(last_status_code());
        return ExchangeError{code == values::Status::Ok ? values::Status::Unavailable : code, last_error()};
    }
    return handshake;
}

bool ProviderHandle::startup_wait(int own_timeout_ms, std::optional<std::chrono::steady_clock::time_point> deadline,
                                  const char *rpc, int &wait_ms) {
    wait_ms = own_timeout_ms;
    if (!deadline) {
        return true;
    }
    // Rounded up, so a wait cut to the deadline does not end just short of it.
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0) {
        set_error(std::format("Startup budget used up before {}", rpc));
        return false;
    }
    if (left < wait_ms) {
        wait_ms = static_cast<int>(left);
    }
    return true;
}

bool ProviderHandle::start_impl(std::optional<std::chrono::steady_clock::time_point> deadline, Handshake &handshake) {
    LOG_INFO("[" << process_.provider_id() << "] Starting provider");
    session_healthy_.store(false, std::memory_order_release);

    // Spawn process
    if (!process_.spawn()) {
        set_error(process_.last_error());
        return false;
    }
    session_healthy_.store(true, std::memory_order_release);

    // `Hello` is both the protocol negotiation step and the first proof that
    // framing and protobuf round-trips are working against the spawned child.
    anolis::deviceprovider::v1::HelloResponse hello_response;
    int hello_wait_ms = 0;
    if (!startup_wait(hello_timeout_ms_, deadline, "Hello", hello_wait_ms) ||
        !hello_within(hello_response, hello_wait_ms)) {
        session_healthy_.store(false, std::memory_order_release);
        LOG_ERROR("[" << process_.provider_id() << "] Hello handshake failed: " << last_error());
        return false;
    }

    LOG_INFO("[" << process_.provider_id() << "] Hello succeeded: " << hello_response.provider_name() << " v"
                 << hello_response.provider_version());

    // `WaitReady` is optional and capability-signaled so older or simpler
    // providers can still participate without a second startup RPC.
    handshake.provider_name = hello_response.provider_name();
    handshake.provider_version = hello_response.provider_version();
    handshake.metadata.insert(hello_response.metadata().begin(), hello_response.metadata().end());

    bool supports_ready = hello_response.metadata().count("supports_wait_ready") &&
                          hello_response.metadata().at("supports_wait_ready") == "true";

    if (supports_ready) {
        LOG_INFO("[" << process_.provider_id() << "] Provider supports WaitReady, waiting for initialization...");
        anolis::deviceprovider::v1::WaitReadyResponse ready_response;
        int ready_wait_ms = 0;
        if (!startup_wait(ready_timeout_ms_, deadline, "WaitReady", ready_wait_ms) ||
            !wait_ready_within(ready_response, ready_wait_ms)) {
            session_healthy_.store(false, std::memory_order_release);
            LOG_ERROR("[" << process_.provider_id() << "] WaitReady failed: " << last_error());
            return false;
        }

        // Log initialization diagnostics
        const auto &diagnostics = ready_response.diagnostics();
        if (diagnostics.count("init_time_ms")) {
            LOG_INFO("[" << process_.provider_id() << "] Provider initialized in " << diagnostics.at("init_time_ms")
                         << "ms");
        }
        // Executable profile v1 §3/§6: a provider whose host requirements are
        // unmet stays up and not ready; say which ones, since its devices will
        // be missing. The text is the provider's; the runtime only relays it.
        if (diagnostics.count("host_check") && diagnostics.at("host_check") == "unmet") {
            const auto unmet = diagnostics.find("host_unmet");
            LOG_WARN("[" << process_.provider_id() << "] Host requirements unmet: "
                         << (unmet == diagnostics.end() ? std::string("(no detail)") : unmet->second));
        }
    } else {
        LOG_INFO("[" << process_.provider_id() << "] Provider does not support WaitReady");
    }

    return true;
}

bool ProviderHandle::hello_within(anolis::deviceprovider::v1::HelloResponse &response, int timeout_ms) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    auto *hello_req = request.mutable_hello();
    hello_req->set_protocol_version("v1");
    hello_req->set_client_name("anolis-runtime");
    hello_req->set_client_version(ANOLIS_VERSION);

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status;
    if (!send_request(request, resp, request_id, status, std::nullopt, timeout_ms)) {
        return false;
    }

    if (!resp.has_hello()) {
        set_error("Response missing hello field");
        return false;
    }

    response = resp.hello();
    if (response.protocol_version() != "v1") {
        set_error("Protocol version mismatch: runtime expects v1, provider reported " + response.protocol_version());
        return false;
    }

    return true;
}

bool ProviderHandle::wait_ready_within(anolis::deviceprovider::v1::WaitReadyResponse &response, int timeout_ms) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    auto *ready_req = request.mutable_wait_ready();
    ready_req->set_max_wait_ms_hint(timeout_ms);

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status;
    // ready_timeout_ms_ unless a startup budget cuts it (hardware initialization can be slow)
    if (!send_request(request, resp, request_id, status, std::nullopt, timeout_ms)) {
        return false;
    }

    if (!resp.has_wait_ready()) {
        set_error("Response missing wait_ready field");
        return false;
    }

    response = resp.wait_ready();
    return true;
}

Result<std::vector<std::string>> ProviderHandle::list_devices() {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    request.mutable_list_devices();

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
    if (!send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &message)) {
        return ExchangeError{to_status(status), std::move(message)};
    }

    if (!resp.has_list_devices()) {
        set_error("Response missing list_devices field");
        return ExchangeError{values::Status::Internal, "Response missing list_devices field"};
    }

    std::vector<std::string> ids;
    ids.reserve(static_cast<size_t>(resp.list_devices().devices_size()));
    for (const auto &device : resp.list_devices().devices()) {
        ids.push_back(device.device_id());
    }
    return ids;
}

Result<DescribedDevice> ProviderHandle::describe_device(const std::string &device_id) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    request.mutable_describe_device()->set_device_id(device_id);

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
    if (!send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &message)) {
        return ExchangeError{to_status(status), std::move(message)};
    }

    if (!resp.has_describe_device()) {
        set_error("Response missing describe_device field");
        return ExchangeError{values::Status::Internal, "Response missing describe_device field"};
    }

    return to_described_device(resp.describe_device());
}

bool ProviderHandle::read_signals(const std::string &device_id, const std::vector<std::string> &signal_ids,
                                  anolis::deviceprovider::v1::ReadSignalsResponse &response,
                                  anolis::deviceprovider::v1::Status_Code &status) {
    ExchangeError error;
    const bool ok = read_signals(device_id, signal_ids, response, error);
    status = to_proto_status(error.code);
    return ok;
}

bool ProviderHandle::read_signals(const std::string &device_id, const std::vector<std::string> &signal_ids,
                                  anolis::deviceprovider::v1::ReadSignalsResponse &response, ExchangeError &error) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    auto *read_req = request.mutable_read_signals();
    read_req->set_device_id(device_id);
    for (const auto &sig_id : signal_ids) {
        read_req->add_signal_ids(sig_id);
    }

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    const bool sent = send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &error.message);
    error.code = to_status(status);
    if (!sent) {
        return false;
    }

    if (!resp.has_read_signals()) {
        error.code = values::Status::Internal;
        error.message = "Response missing read_signals field";
        set_error(error.message);
        return false;
    }

    response = resp.read_signals();
    return true;
}

bool ProviderHandle::call(const std::string &device_id, uint32_t function_id, const std::string &function_name,
                          const std::map<std::string, anolis::deviceprovider::v1::Value> &args,
                          anolis::deviceprovider::v1::CallResponse &response) {
    ExchangeError error;
    return call(device_id, function_id, function_name, args, response, error, [] { return true; });
}

bool ProviderHandle::call(const std::string &device_id, uint32_t function_id, const std::string &function_name,
                          const std::map<std::string, anolis::deviceprovider::v1::Value> &args,
                          anolis::deviceprovider::v1::CallResponse &response, ExchangeError &error,
                          const DispatchCheck &may_dispatch) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    auto *call_req = request.mutable_call();
    call_req->set_device_id(device_id);
    call_req->set_function_id(function_id);
    call_req->set_function_name(function_name);
    for (const auto &[key, value] : args) {
        (*call_req->mutable_args())[key] = value;
    }

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    const bool sent =
        send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &error.message, &may_dispatch);
    error.code = to_status(status);
    if (!sent) {
        return false;
    }

    if (!resp.has_call()) {
        // A reply with no call in it is not a provider-declared OK.
        error.code = values::Status::Internal;
        error.message = "Response missing call field";
        set_error(error.message);
        return false;
    }

    response = resp.call();
    return true;
}

bool ProviderHandle::get_health(anolis::deviceprovider::v1::GetHealthResponse &response) {
    return get_health_impl(response, std::nullopt);
}

bool ProviderHandle::try_get_health(anolis::deviceprovider::v1::GetHealthResponse &response,
                                    std::chrono::milliseconds max_wait) {
    return get_health_impl(response, max_wait);
}

bool ProviderHandle::get_health_impl(anolis::deviceprovider::v1::GetHealthResponse &response,
                                     std::optional<std::chrono::milliseconds> lock_wait) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    request.mutable_get_health();

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status;
    if (!send_request(request, resp, request_id, status, lock_wait)) {
        return false;
    }

    if (!resp.has_get_health()) {
        set_error("Response missing get_health field");
        return false;
    }

    response = resp.get_health();
    return true;
}

bool ProviderHandle::send_request(const anolis::deviceprovider::v1::Request &request,
                                  anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                                  anolis::deviceprovider::v1::Status_Code &status,
                                  std::optional<std::chrono::milliseconds> lock_wait, std::optional<int> timeout_ms,
                                  std::string *failure_message, const DispatchCheck *may_dispatch) {
    std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
    if (!lock_wait) {
        lock.lock();
    } else if (!lock.try_lock_for(*lock_wait)) {
        // Another exchange still holds the session. Nothing was sent, and
        // error_/last_status_code_ describe that exchange, so leave them.
        status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
        return false;
    }

    // The last wait before the send is over, so this is the check that counts.
    if (may_dispatch != nullptr && !(*may_dispatch)()) {
        status = anolis::deviceprovider::v1::Status_Code_CODE_FAILED_PRECONDITION;
        return false;
    }

    const bool ok = exchange_locked(request, response, request_id, status, timeout_ms);
    if (!ok && failure_message != nullptr) {
        *failure_message = error_;  // still under mutex_, so this exchange's own
    }
    return ok;
}

bool ProviderHandle::exchange_locked(const anolis::deviceprovider::v1::Request &request,
                                     anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                                     anolis::deviceprovider::v1::Status_Code &status, std::optional<int> timeout_ms) {
    using anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    using anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;

    // Every exit below assigns `status` and mirrors it into last_status_code_
    // while still holding the lock, so the shared view and the per-call value
    // can never disagree for this exchange. A transport failure is a status of
    // its own, not "whatever the previous exchange returned".
    const auto fail = [&](anolis::deviceprovider::v1::Status_Code code, std::string message) {
        status = code;
        last_status_code_ = code;
        error_ = std::move(message);
        return false;
    };

    // One in-flight request per provider session keeps framing simple and makes
    // request_id mismatch a hard protocol error rather than a multiplexing case.
    if (!session_healthy_.load(std::memory_order_acquire)) {
        return fail(Status_Code_CODE_UNAVAILABLE, "Provider session not healthy");
    }

    // Check provider is running
    if (!process_.is_running()) {
        session_healthy_.store(false, std::memory_order_release);
        return fail(Status_Code_CODE_UNAVAILABLE, "Provider process not running");
    }

    // Serialize request
    std::string serialized;
    if (!request.SerializeToString(&serialized)) {
        return fail(Status_Code_CODE_INTERNAL, "Failed to serialize request");
    }

    // Handshake and ready RPCs intentionally use dedicated timeout budgets that
    // differ from normal control/read operations.
    int timeout_to_use = timeout_ms_;  // Default for normal operations
    if (timeout_ms) {
        timeout_to_use = *timeout_ms;  // the caller's, e.g. what a startup budget left (#556)
    } else if (request.has_hello()) {
        timeout_to_use = hello_timeout_ms_;
    } else if (request.has_wait_ready()) {
        timeout_to_use = ready_timeout_ms_;
    }

    // Send frame
    if (!process_.client().write_frame(reinterpret_cast<const uint8_t *>(serialized.data()), serialized.size(),
                                       timeout_to_use)) {
        session_healthy_.store(false, std::memory_order_release);
        return fail(Status_Code_CODE_UNAVAILABLE, "Failed to write request: " + process_.client().last_error());
    }

    // Wait for response with request_id validation. On failure it has already
    // set error_ and the transport-class status.
    if (!wait_for_response(response, request_id, timeout_to_use, status)) {
        last_status_code_ = status;
        return false;
    }

    // Capture status code
    status = response.status().code();
    last_status_code_ = status;

    // Check status code
    if (status != anolis::deviceprovider::v1::Status_Code_CODE_OK) {
        error_ = "Provider returned error: " + response.status().message();
        return false;
    }

    return true;
}

bool ProviderHandle::wait_for_response(anolis::deviceprovider::v1::Response &response, uint64_t expected_request_id,
                                       int timeout_ms, anolis::deviceprovider::v1::Status_Code &status) {
    using anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
    using anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    using anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;

    auto start = std::chrono::steady_clock::now();

    // Simple polling loop with timeout
    while (true) {
        // Check overall timeout
        auto elapsed = std::chrono::steady_clock::now() - start;
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        if (elapsed_ms >= timeout_ms) {
            session_healthy_.store(false, std::memory_order_release);
            error_ = "Timeout waiting for response (" + std::to_string(timeout_ms) + "ms)";
            status = Status_Code_CODE_DEADLINE_EXCEEDED;
            LOG_ERROR("[" << process_.provider_id() << "] " << error_);
            return false;
        }

        int remaining = static_cast<int>(timeout_ms - elapsed_ms);
        // Poll in short intervals so the runtime can notice provider death and
        // surface a better error than one long blocking read timeout.
        int poll_wait = (remaining > 50) ? 50 : remaining;

        if (process_.client().wait_for_data(poll_wait)) {
            // Data available, read full frame with TOTAL remaining time
            elapsed = std::chrono::steady_clock::now() - start;  // Update elapsed
            elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
            int read_timeout = static_cast<int>(timeout_ms - elapsed_ms);
            if (read_timeout < 0) {
                read_timeout = 0;
            }

            std::vector<uint8_t> frame_data;
            if (process_.client().read_frame(frame_data, read_timeout)) {
                // Parse response
                if (!response.ParseFromArray(frame_data.data(), static_cast<int>(frame_data.size()))) {
                    session_healthy_.store(false, std::memory_order_release);
                    error_ = "Failed to parse response protobuf";
                    status = Status_Code_CODE_INTERNAL;
                    return false;
                }

                // Correlated request IDs are required because the runtime treats
                // this transport as strictly synchronous; any mismatch means the
                // session is no longer trustworthy.
                if (response.request_id() != expected_request_id) {
                    session_healthy_.store(false, std::memory_order_release);
                    error_ = "Response request_id mismatch (expected " + std::to_string(expected_request_id) +
                             ", got " + std::to_string(response.request_id()) + ")";
                    status = Status_Code_CODE_INTERNAL;
                    LOG_ERROR("[" << process_.provider_id() << "] " << error_);
                    return false;
                }

                return true;
            }

            if (!process_.client().last_error().empty()) {
                session_healthy_.store(false, std::memory_order_release);
                error_ = "Failed to read response: " + process_.client().last_error();
                status = Status_Code_CODE_UNAVAILABLE;
            } else {
                error_ = "Timed out reading response payload";
                status = Status_Code_CODE_DEADLINE_EXCEEDED;
            }
            return false;
        } else if (!process_.client().last_error().empty()) {
            session_healthy_.store(false, std::memory_order_release);
            error_ = "Failed waiting for response: " + process_.client().last_error();
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        }

        // Check if process died
        if (!process_.is_running()) {
            session_healthy_.store(false, std::memory_order_release);
            error_ = "Provider process died while waiting for response";
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        }
    }
}

}  // namespace provider
}  // namespace anolis

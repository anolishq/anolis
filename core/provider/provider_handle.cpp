/**
 * @file provider_handle.cpp
 * @brief Synchronous ADPP client logic for one spawned provider process.
 *
 * The handle serializes RPCs over one stdio transport, performs the initial
 * `Hello`/`WaitReady` lifecycle handshake, and marks the session unhealthy on
 * transport or protocol-correlation failures.
 */

#include "provider_handle.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <iostream>
#include <optional>
#include <thread>
#include <utility>

#include "anolis_build_config.hpp"
#include "logging/logger.hpp"
#include "provider/device_codec.hpp"
#include "provider/health_codec.hpp"
#include "provider/value_codec.hpp"

namespace anolis {
namespace provider {

namespace {
// What GetHealth's timeouts are counted under.
constexpr const char *kHealth = "health";
// How many SetWill and Heartbeat requests may have no reply before no more is
// sent (#987).
constexpr std::size_t kMostHeartbeatsOverdue = 3;

bool is_heartbeat(const anolis::deviceprovider::v1::Request &request) {
    return request.has_heartbeat() || request.has_set_will();
}

std::optional<ControllerLoss> loss_in(const anolis::deviceprovider::v1::Response &response) {
    if (!response.has_heartbeat() || !response.heartbeat().has_report()) {
        return std::nullopt;
    }
    const auto &report = response.heartbeat().report();
    ControllerLoss loss;
    loss.episode = report.episode();
    if (report.has_started_at()) {
        loss.started_at =
            std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(report.started_at().seconds()) +
                std::chrono::nanoseconds(report.started_at().nanos())));
    }
    return loss;
}
}  // namespace

ProviderHandle::ProviderHandle(const std::string &provider_id, const std::string &executable_path,
                               const std::vector<std::string> &args, int timeout_ms, int hello_timeout_ms,
                               int ready_timeout_ms, int shutdown_timeout_ms, std::shared_ptr<ProviderTurn> turn,
                               int timeouts_to_end)
    : process_(provider_id, executable_path, args, shutdown_timeout_ms),
      next_request_id_(1),
      turn_(turn ? std::move(turn) : std::make_shared<ProviderTurn>()),
      timeouts_to_end_(timeouts_to_end),
      timeout_ms_(timeout_ms),
      hello_timeout_ms_(hello_timeout_ms),
      ready_timeout_ms_(ready_timeout_ms) {}

bool ProviderHandle::stop() {
    // Under the turn so an in-flight request finishes before its pipes close,
    // and the flag first so every later request and is_available() see it.
    const auto held = turn_->take();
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

    const auto will = handshake.metadata.find("supports_will");
    supports_will_.store(will != handshake.metadata.end() && will->second == "true", std::memory_order_release);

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

Result<std::vector<Sample>> ProviderHandle::read(const std::string &device_id,
                                                 const std::vector<std::string> &signal_ids, Priority priority) {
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
    std::string message;
    Trace trace;
    if (!send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &message, nullptr, &trace,
                      priority)) {
        return ExchangeError{to_status(status), std::move(message), trace.written, trace.no_reply};
    }

    if (!resp.has_read_signals()) {
        set_error("Response missing read_signals field");
        return ExchangeError{values::Status::Internal, "Response missing read_signals field"};
    }

    return to_samples(resp.read_signals());
}

Result<Done> ProviderHandle::call(const std::string &device_id, const values::FunctionSpec &function,
                                  const std::map<std::string, values::Value> &args, const DispatchCheck &may_dispatch,
                                  Priority priority) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    auto *call_req = request.mutable_call();
    call_req->set_device_id(device_id);
    call_req->set_function_id(function.function_id);
    call_req->set_function_name(function.function_name);
    // The one conversion of a call's arguments to the provider's wire values.
    for (const auto &[key, value] : args) {
        (*call_req->mutable_args())[key] = to_proto_value(value);
    }

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
    Trace trace;
    if (!send_request(request, resp, request_id, status, std::nullopt, std::nullopt, &message, &may_dispatch, &trace,
                      priority)) {
        return ExchangeError{to_status(status), std::move(message), trace.written, trace.no_reply};
    }

    if (!resp.has_call()) {
        // A reply with no call in it is not a provider-declared OK.
        set_error("Response missing call field");
        return ExchangeError{values::Status::Internal, "Response missing call field"};
    }

    // An operation id with OK means the provider accepted the call and is
    // still running it. Nothing here waits for it, so it is not reported as
    // done (#1059). The session stays healthy: the provider answered.
    if (!resp.call().operation_id().empty()) {
        return ExchangeError{
            values::Status::Unimplemented,
            std::format("provider {} answered {} on {} with operation id {}: the call was sent and may "
                        "still be running, and asynchronous calls are not supported",
                        process_.provider_id(), function.function_name, device_id, resp.call().operation_id())};
    }
    return to_done(resp.call());
}

Result<ProviderReport> ProviderHandle::health(std::optional<std::chrono::milliseconds> max_wait) {
    anolis::deviceprovider::v1::Request request;
    uint64_t request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    request.set_request_id(request_id);
    request.mutable_get_health();

    anolis::deviceprovider::v1::Response resp;
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
    Trace trace;
    if (!send_request(request, resp, request_id, status, max_wait, std::nullopt, &message, nullptr, &trace)) {
        return ExchangeError{to_status(status), std::move(message), trace.written, trace.no_reply};
    }

    if (!resp.has_get_health()) {
        set_error("Response missing get_health field");
        return ExchangeError{values::Status::Internal, "Response missing get_health field"};
    }

    return to_provider_report(resp.get_health());
}

Result<HeartbeatReply> ProviderHandle::controller_exchange(const anolis::deviceprovider::v1::Request &request,
                                                           anolis::deviceprovider::v1::Response &response,
                                                           const DispatchCheck &may_dispatch) {
    anolis::deviceprovider::v1::Status_Code status = anolis::deviceprovider::v1::Status_Code_CODE_OK;
    std::string message;
    Trace trace;
    if (!send_request(request, response, request.request_id(), status, std::nullopt, std::nullopt, &message,
                      &may_dispatch, &trace, Priority::Heartbeat) &&
        !trace.no_reply) {
        return ExchangeError{to_status(status), std::move(message), trace.written, trace.no_reply};
    }
    HeartbeatReply reply;
    reply.answered = !trace.no_reply;
    reply.losses = std::move(trace.losses);
    reply.queue_wait = trace.queue_wait;
    reply.write = trace.write;
    reply.written_at = trace.written_at;
    reply.reply =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - trace.written_at);
    return reply;
}

Result<HeartbeatReply> ProviderHandle::observe_controller(std::chrono::milliseconds heartbeat_timeout,
                                                          const DispatchCheck &may_dispatch) {
    anolis::deviceprovider::v1::Request request;
    request.set_request_id(next_request_id_.fetch_add(1, std::memory_order_relaxed));
    auto *will = request.mutable_set_will();
    // One will per session, so the same one again after a lost reply.
    will->set_generation(1);
    will->set_heartbeat_timeout_ms(static_cast<uint32_t>(heartbeat_timeout.count()));
    will->set_regime(anolis::deviceprovider::v1::REGIME_OBSERVE);

    anolis::deviceprovider::v1::Response response;
    return controller_exchange(request, response, may_dispatch);
}

Result<HeartbeatReply> ProviderHandle::heartbeat(const DispatchCheck &may_dispatch) {
    anolis::deviceprovider::v1::Request request;
    request.set_request_id(next_request_id_.fetch_add(1, std::memory_order_relaxed));
    request.mutable_heartbeat();

    anolis::deviceprovider::v1::Response response;
    return controller_exchange(request, response, may_dispatch);
}

bool ProviderHandle::is_late_reply(const anolis::deviceprovider::v1::Response &response) {
    if (overdue_.erase(response.request_id()) == 0) {
        return false;
    }
    if (heartbeats_overdue_.erase(response.request_id()) > 0) {
        if (const auto loss = loss_in(response)) {
            late_losses_.push_back(*loss);
        }
        if (response.status().code() != anolis::deviceprovider::v1::Status_Code_CODE_OK) {
            late_refusal_ = "Provider returned error: " + response.status().message();
        }
    } else {
        LOG_INFO("[" << process_.provider_id() << "] Discarded the late reply to request " << response.request_id());
    }
    return true;
}

bool ProviderHandle::may_send_heartbeat(anolis::deviceprovider::v1::Status_Code &status, std::string &message) {
    while (!overdue_.empty() && process_.client().wait_for_data(0)) {
        std::vector<uint8_t> frame;
        anolis::deviceprovider::v1::Response late;
        if (!process_.client().read_frame(frame, timeout_ms_) ||
            !late.ParseFromArray(frame.data(), static_cast<int>(frame.size())) || !is_late_reply(late)) {
            session_healthy_.store(false, std::memory_order_release);
            status = anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;
            message = "Unexpected data from the provider: " + process_.client().last_error();
            LOG_ERROR("[" << process_.provider_id() << "] " << message);
            return false;
        }
    }
    if (late_refusal_) {
        status = anolis::deviceprovider::v1::Status_Code_CODE_INVALID_ARGUMENT;
        message = *late_refusal_;
        return false;
    }
    if (heartbeats_overdue_.size() >= kMostHeartbeatsOverdue) {
        status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
        message = std::format("{} heartbeats have no answer yet", heartbeats_overdue_.size());
        return false;
    }
    return true;
}

bool ProviderHandle::send_request(const anolis::deviceprovider::v1::Request &request,
                                  anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                                  anolis::deviceprovider::v1::Status_Code &status,
                                  std::optional<std::chrono::milliseconds> lock_wait, std::optional<int> timeout_ms,
                                  std::string *failure_message, const DispatchCheck *may_dispatch, Trace *trace,
                                  Priority priority) {
    std::string message;
    const auto failed = [&](anolis::deviceprovider::v1::Status_Code code) {
        status = code;
        record_failure(code, message);
        if (failure_message != nullptr) {
            *failure_message = message;
        }
        return false;
    };

    // A session no longer healthy fails before the wait (#1117), with the
    // error it would get once served: a stopped handle stays registered until
    // its replacement is published, and must not wait behind that one's start.
    if (!session_healthy_.load(std::memory_order_acquire)) {
        message = "Provider session not healthy";
        return failed(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE);
    }

    const auto asked = std::chrono::steady_clock::now();
    ProviderTurn::Held held;
    if (!lock_wait) {
        held = turn_->take(priority);
    } else {
        held = turn_->take_within(*lock_wait);
        if (!held) {
            // Another exchange still has the turn. Nothing was sent.
            status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
            return false;
        }
    }

    // The exchange served before this one may have ended the session, as a
    // read that times out does: fail as above, before the dispatch check is
    // asked, so a call that cannot be sent is not taken for a dispatched one.
    if (!session_healthy_.load(std::memory_order_acquire)) {
        message = "Provider session not healthy";
        return failed(anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE);
    }

    if (trace != nullptr) {
        trace->queue_wait =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - asked);
    }

    // The last wait before the send is over, so this is the check that counts.
    if (may_dispatch != nullptr && !(*may_dispatch)()) {
        status = anolis::deviceprovider::v1::Status_Code_CODE_FAILED_PRECONDITION;
        return false;
    }

    const bool may_abandon = request.has_get_health() && lock_wait.has_value();
    if (!exchange_locked(request, response, request_id, status, timeout_ms, message, trace, may_abandon)) {
        return failed(status);
    }
    return true;
}

bool ProviderHandle::exchange_locked(const anolis::deviceprovider::v1::Request &request,
                                     anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                                     anolis::deviceprovider::v1::Status_Code &status, std::optional<int> timeout_ms,
                                     std::string &message, Trace *trace, bool may_abandon) {
    using anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    using anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;

    // Every exit below assigns `status` and, on failure, this exchange's own
    // message. A transport failure is a status of its own, not "whatever the
    // previous exchange returned".
    const auto fail = [&](anolis::deviceprovider::v1::Status_Code code, std::string why) {
        status = code;
        message = std::move(why);
        return false;
    };

    // One request at a time per provider session keeps framing simple: a reply
    // is to the request just sent, or to one that timed out before it (#986).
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

    if (is_heartbeat(request) && !may_send_heartbeat(status, message)) {
        // A late refusal is the answer to one that was written.
        if (trace != nullptr) {
            trace->written = late_refusal_.has_value();
        }
        return false;
    }

    // Send frame
    const auto write_begins = std::chrono::steady_clock::now();
    if (!process_.client().write_frame(reinterpret_cast<const uint8_t *>(serialized.data()), serialized.size(),
                                       timeout_to_use)) {
        session_healthy_.store(false, std::memory_order_release);
        return fail(Status_Code_CODE_UNAVAILABLE, "Failed to write request: " + process_.client().last_error());
    }
    if (trace != nullptr) {
        trace->written = true;  // the provider may act on it from here on (#1131)
        trace->written_at = std::chrono::steady_clock::now();
        trace->write = std::chrono::duration_cast<std::chrono::microseconds>(trace->written_at - write_begins);
        if (is_heartbeat(request)) {
            trace->losses = std::exchange(late_losses_, {});
        }
    }

    // Wait for response with request_id validation. On failure it has already
    // set the message and the transport-class status.
    const bool starting = request.has_hello() || request.has_wait_ready();
    const std::string counted_as = request.has_read_signals() ? "read " + request.read_signals().device_id()
                                   : request.has_call()       ? "call " + request.call().device_id()
                                   : request.has_get_health() ? kHealth
                                                              : "";
    const bool heartbeat = is_heartbeat(request);
    if (!wait_for_response(response, request_id,
                           heartbeat ? static_cast<int>(heartbeat_reply_wait_.count()) : timeout_to_use, heartbeat,
                           starting, may_abandon, counted_as, status, message, trace)) {
        return false;
    }
    if (heartbeat && trace != nullptr) {
        if (const auto loss = loss_in(response)) {
            trace->losses.push_back(*loss);
        }
    }

    // Capture status code
    status = response.status().code();

    // Check status code
    if (status != anolis::deviceprovider::v1::Status_Code_CODE_OK) {
        message = "Provider returned error: " + response.status().message();
        return false;
    }

    return true;
}

bool ProviderHandle::wait_for_response(anolis::deviceprovider::v1::Response &response, uint64_t expected_request_id,
                                       int timeout_ms, bool heartbeat, bool starting, bool may_abandon,
                                       const std::string &counted_as, anolis::deviceprovider::v1::Status_Code &status,
                                       std::string &message, Trace *trace) {
    using anolis::deviceprovider::v1::Status_Code_CODE_INTERNAL;
    using anolis::deviceprovider::v1::Status_Code_CODE_UNAVAILABLE;

    auto start = std::chrono::steady_clock::now();

    // Simple polling loop with timeout
    while (true) {
        // Check overall timeout
        auto elapsed = std::chrono::steady_clock::now() - start;
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        if (elapsed_ms >= timeout_ms && heartbeat) {
            overdue_.insert(expected_request_id);
            heartbeats_overdue_.insert(expected_request_id);
            status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
            message = std::format("No answer to the heartbeat within {} ms", timeout_ms);
            if (trace != nullptr) {
                trace->no_reply = true;
            }
            return false;
        }
        if (elapsed_ms >= timeout_ms) {
            reply_overdue(expected_request_id, timeout_ms, counted_as, status, message, trace);
            return false;
        }

        if (starting && stopping_ && stopping_()) {
            session_healthy_.store(false, std::memory_order_release);
            message = "The runtime is stopping";
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        }

        if (may_abandon && abandon_health_ && abandon_health_()) {
            overdue_.insert(expected_request_id);  // its reply may still come; not counted as missed
            message = "The runtime is stopping";
            status = Status_Code_CODE_UNAVAILABLE;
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
            if (heartbeat) {
                read_timeout = timeout_ms_;  // a frame that has begun is read whole
            }

            std::vector<uint8_t> frame_data;
            if (process_.client().read_frame(frame_data, read_timeout)) {
                // Parse response
                if (!response.ParseFromArray(frame_data.data(), static_cast<int>(frame_data.size()))) {
                    session_healthy_.store(false, std::memory_order_release);
                    message = "Failed to parse response protobuf";
                    status = Status_Code_CODE_INTERNAL;
                    return false;
                }

                // The reply to a request that timed out: its caller has gone, so
                // it is dropped, and the wait for this one's goes on (#986).
                if (is_late_reply(response)) {
                    continue;
                }

                // A reply to anything else was never asked for, so the session is
                // no longer trustworthy.
                if (response.request_id() != expected_request_id) {
                    session_healthy_.store(false, std::memory_order_release);
                    message = "Response request_id mismatch (expected " + std::to_string(expected_request_id) +
                              ", got " + std::to_string(response.request_id()) + ")";
                    status = Status_Code_CODE_INTERNAL;
                    LOG_ERROR("[" << process_.provider_id() << "] " << message);
                    return false;
                }

                if (!heartbeat) {
                    answered(counted_as);
                }
                return true;
            }

            // The time ran out before any of the frame was taken, so the framing
            // is whole: the loop's own check above ends the wait. A provider that
            // closed its pipe is not that; its read fails at once.
            if (!process_.client().stopped_mid_frame() &&
                std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(timeout_ms)) {
                continue;
            }
            session_healthy_.store(false, std::memory_order_release);
            message = "Failed to read response: " + process_.client().last_error();
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        } else if (!process_.client().last_error().empty()) {
            session_healthy_.store(false, std::memory_order_release);
            message = "Failed waiting for response: " + process_.client().last_error();
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        }

        // Check if process died
        if (!process_.is_running()) {
            session_healthy_.store(false, std::memory_order_release);
            message = "Provider process died while waiting for response";
            status = Status_Code_CODE_UNAVAILABLE;
            return false;
        }
    }
}

void ProviderHandle::reply_overdue(uint64_t request_id, int timeout_ms, const std::string &counted_as,
                                   anolis::deviceprovider::v1::Status_Code &status, std::string &message,
                                   Trace *trace) {
    status = anolis::deviceprovider::v1::Status_Code_CODE_DEADLINE_EXCEEDED;
    message = std::format("Timeout waiting for response ({}ms)", timeout_ms);
    if (trace != nullptr) {
        trace->no_reply = true;
    }
    overdue_.insert(request_id);
    int in_a_row = ++timeouts_by_request_[counted_as];
    if (counted_as != kHealth) {
        in_a_row = std::max(in_a_row, ++device_timeouts_);
    }
    const bool making_safe = turn_->making_safe();
    if (counted_as.empty() || making_safe || in_a_row >= timeouts_to_end_) {
        session_healthy_.store(false, std::memory_order_release);
        LOG_ERROR("[" << process_.provider_id() << "] " << message << ", " << in_a_row << " in a row"
                      << (making_safe ? ", while outputs are being made safe" : "") << ": ending the session");
        return;
    }
    LOG_WARN("[" << process_.provider_id() << "] " << message << ", " << in_a_row << " of " << timeouts_to_end_
                 << " in a row that end the session");
}

void ProviderHandle::answered(const std::string &counted_as) {
    timeouts_by_request_.erase(counted_as);
    if (counted_as != kHealth) {
        device_timeouts_ = 0;
    }
}

}  // namespace provider
}  // namespace anolis

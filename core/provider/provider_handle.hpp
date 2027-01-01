#pragma once

/**
 * @file provider_handle.hpp
 * @brief High-level synchronous ADPP client wrapper for one provider process.
 */

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/envelope.pb.h"
#include "anolis/deviceprovider/v1/handshake.pb.h"
#include "anolis/deviceprovider/v1/readiness.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "provider/provider_session.hpp"
#include "provider/provider_turn.hpp"
#include "provider_process.hpp"

namespace anolis {
namespace provider {

/**
 * @brief Blocking ADPP client facade backed by a spawned provider process.
 *
 * ProviderHandle layers request/response framing, protobuf serialization,
 * request ID correlation, and handshake/ready checks on top of
 * `ProviderProcess`.
 *
 * Threading:
 * Public RPC methods are safe to call from multiple threads, but requests are
 * serialized internally so one provider session has at most one in-flight ADPP
 * exchange at a time.
 *
 * Availability:
 * `is_available()` is stronger than child liveness alone; it also requires the
 * session to remain healthy after framing, timeout, or protocol checks.
 */
class ProviderHandle : public Provider {
public:
    /**
     * @brief Construct a provider handle with operation-specific timeouts.
     *
     * `turn` is the provider's turn (#1117): the runtime gives every handle it
     * makes for one provider id the same one, so exchanges on an old and a new
     * handle wait for each other. Without one, the handle has its own.
     */
    ProviderHandle(const std::string &provider_id, const std::string &executable_path,
                   const std::vector<std::string> &args = {}, int timeout_ms = 5000, int hello_timeout_ms = 5000,
                   int ready_timeout_ms = 60000, int shutdown_timeout_ms = 2000,
                   std::shared_ptr<ProviderTurn> turn = nullptr, int timeouts_to_end = 3);
    ~ProviderHandle() override = default;

    ProviderHandle(const ProviderHandle &) = delete;
    ProviderHandle &operator=(const ProviderHandle &) = delete;

    /**
     * @brief Spawn the process, perform `Hello`, and optionally wait for `WaitReady`.
     *
     * Returns what the provider said in `Hello`, or why the start failed.
     *
     * With `budget` (#556), the spawn, `Hello` and `WaitReady` share it: each
     * RPC waits for the smaller of its own timeout and what is left, and
     * `WaitReady`'s hint carries that wait. The start fails, with the session
     * unhealthy, when the budget runs out first; the process is left for stop()
     * to reap.
     */
    Result<Handshake> start(std::optional<std::chrono::milliseconds> budget) override;

    /**
     * @brief Have start() give up its wait for `Hello` or `WaitReady` once `stopping` is true (#559).
     *
     * Set before start(). It is asked about every 50 ms, and no other exchange
     * asks it. The start fails as Unavailable, and the process is left for
     * stop() to reap.
     */
    void abandon_start_when(std::function<bool()> stopping) { stopping_ = std::move(stopping); }

    /**
     * @brief Have health() with a `max_wait` give up its wait for the reply once `stopping` is true (#1234).
     *
     * A provider that hangs then holds up a shutdown for about 50 ms, not for
     * its timeout. The session stays usable, for the calls a shutdown makes, and
     * the reply does not count as missed. Set before the handle is shared.
     */
    void abandon_health_reports_when(std::function<bool()> stopping) { abandon_health_ = std::move(stopping); }

    /** @brief Report whether the process is alive and the ADPP session is healthy. */
    bool is_available() const override {
        return session_healthy_.load(std::memory_order_acquire) && process_.is_running();
    }

    /** @brief Close the session and shut the process down; waits for any in-flight request. */
    bool stop() override;

    /** @brief Issue `ListDevices` and return the provider's device ids, in its order. */
    Result<std::vector<std::string>> list_devices() override;
    /** @brief Issue `DescribeDevice` for one provider-local device ID, converted. */
    Result<DescribedDevice> describe_device(const std::string &device_id) override;
    /** @brief Issue `ReadSignals` for one device and requested signal subset, with this read's own error (#950). */
    Result<std::vector<Sample>> read(const std::string &device_id, const std::vector<std::string> &signal_ids,
                                     Priority priority = Priority::Rest) override;
    /**
     * @brief Issue `Call`, asking `may_dispatch` with the session held (#1004), with its own error (#950).
     *
     * A reply with `operation_id` set says the provider accepted the call and
     * is still running it. The runtime does not wait for asynchronous calls,
     * so such a reply is a failure that says the call was sent (#1059).
     */
    Result<Done> call(const std::string &device_id, const values::FunctionSpec &function,
                      const std::map<std::string, values::Value> &args, const DispatchCheck &may_dispatch,
                      Priority priority = Priority::Rest) override;

    /** @brief The turn this handle's exchanges take (#1117). */
    const std::shared_ptr<ProviderTurn> &turn() const { return turn_; }

    /** @brief GetHealth, converted; with `max_wait`, waits at most that for a busy session (#411). */
    Result<ProviderReport> health(std::optional<std::chrono::milliseconds> max_wait) override;

    bool supports_controller_loss() const override { return supports_will_.load(std::memory_order_acquire); }
    /** @brief Issue `SetWill` for the observe regime (#987). */
    Result<HeartbeatReply> observe_controller(std::chrono::milliseconds heartbeat_timeout,
                                              const DispatchCheck &may_dispatch) override;
    /**
     * @brief Issue `Heartbeat` (#987).
     *
     * It waits 100 ms for the reply. One that comes later is left for the next
     * exchange to take in, and a loss it reports is handed back by the next
     * heartbeat. So one the provider does not answer neither ends the session
     * nor counts towards the requests that do, and holds up a stop for a moment
     * only. While three are unanswered no more is sent.
     */
    Result<HeartbeatReply> heartbeat(const DispatchCheck &may_dispatch) override;
    /** @brief How long a heartbeat waits for its reply. For tests; before the handle is shared. */
    void set_heartbeat_reply_wait(std::chrono::milliseconds wait) { heartbeat_reply_wait_ = wait; }

private:
    /**
     * @brief The last error an exchange or a start step recorded, for start()'s own failure.
     *
     * Only start() reads it, before the handle is shared; an exchange on a
     * running session hands back its own message instead (#950).
     */
    std::string last_error() const {
        std::lock_guard<std::mutex> lock(error_mutex_);
        return error_;
    }

    /** @brief The last ADPP status code an exchange recorded, under `error_mutex_` as last_error() is. */
    anolis::deviceprovider::v1::Status_Code last_status_code() const {
        std::lock_guard<std::mutex> lock(error_mutex_);
        return last_status_code_;
    }

    ProviderProcess process_;
    std::atomic<bool> session_healthy_{false};
    std::atomic<bool> supports_will_{false};
    std::atomic<uint32_t> next_request_id_;
    // Who may make the next exchange (#1117): held for each one, and by stop().
    std::shared_ptr<ProviderTurn> turn_;
    // The replies that timed out and may still come, and how many requests in a
    // row have had none in time (#986). Only under the turn. Reads and calls are
    // counted together over all devices, and apart for each device: neither
    // another device's replies nor its own to calls hide a read that is stuck.
    // GetHealth counts alone, and leaves the devices' counts as they are. No
    // other request may time out: a device whose DescribeDevice did would be
    // left out of the inventory, where no stop reaches it.
    std::set<uint64_t> overdue_;
    int device_timeouts_ = 0;
    std::map<std::string, int> timeouts_by_request_;  // "read <device>", "call <device>" or "health"
    // Those of overdue_ that are heartbeats, and the losses that late replies to
    // them reported (#987). Only under the turn.
    std::set<uint64_t> heartbeats_overdue_;
    std::vector<ControllerLoss> late_losses_;
    std::optional<std::string> late_refusal_;  // and an error that one of them was
    std::chrono::milliseconds heartbeat_reply_wait_{100};
    const int timeouts_to_end_;
    // Guards only error_ and last_status_code_, never an exchange.
    mutable std::mutex error_mutex_;
    std::string error_;
    anolis::deviceprovider::v1::Status_Code last_status_code_ = anolis::deviceprovider::v1::Status_Code_CODE_OK;

    std::function<bool()> stopping_;        // abandon_start_when(); empty when nothing ends a start early
    std::function<bool()> abandon_health_;  // abandon_health_reports_when(); or empty

    int timeout_ms_;        // ADPP operation timeout
    int hello_timeout_ms_;  // Process liveness check timeout
    int ready_timeout_ms_;  // Hardware initialization timeout

    /** @brief Record an error for start()'s own failure. */
    void set_error(std::string message) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        error_ = std::move(message);
    }

    /** @brief Record an exchange's failure for start()'s own failure. */
    void record_failure(anolis::deviceprovider::v1::Status_Code code, const std::string &message) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_status_code_ = code;
        error_ = message;
    }

    /** @brief What became of one exchange, for its ExchangeError. */
    struct Trace {
        bool written = false;   // the whole request was written (#1131)
        bool no_reply = false;  // and no reply came in time (#986)
        // How long each part took (#987).
        std::chrono::microseconds queue_wait{0};
        std::chrono::microseconds write{0};
        std::chrono::steady_clock::time_point written_at;
        std::vector<ControllerLoss> losses;  // for HeartbeatReply
    };

    /**
     * @brief Take in the replies that are already there, and see whether another heartbeat may be sent (#987).
     *
     * A write to a provider that reads nothing blocks once its pipe is full, so
     * no heartbeat is sent while three have no answer.
     */
    bool may_send_heartbeat(anolis::deviceprovider::v1::Status_Code &status, std::string &message);

    /** @brief Whether `response` answers a request that timed out; such a reply is dropped (#986). */
    bool is_late_reply(const anolis::deviceprovider::v1::Response &response);

    /** @brief SetWill's and Heartbeat's exchange, with what it took. */
    Result<HeartbeatReply> controller_exchange(const anolis::deviceprovider::v1::Request &request,
                                               anolis::deviceprovider::v1::Response &response,
                                               const DispatchCheck &may_dispatch);

    /**
     * @brief Serialize, send, and validate one ADPP request/response exchange.
     *
     * `status` is set on every path to the code for this exchange: the
     * provider's own code when a response completed, otherwise a
     * transport-class code (UNAVAILABLE for a dead or unwritable session,
     * DEADLINE_EXCEEDED for a timeout, INTERNAL for a malformed reply).
     *
     * A session no longer healthy fails with UNAVAILABLE before the turn is
     * waited for (#1117): a stopped handle stays in the registry until its
     * replacement is published, and an exchange on it must not wait behind
     * the new handle's start. It is checked again once the turn is held,
     * before `may_dispatch` is asked, since the exchange served before this
     * one may have ended the session.
     *
     * With `lock_wait`, gives up when the turn is not served after that long:
     * returns false with DEADLINE_EXCEEDED and sends nothing.
     *
     * With `timeout_ms`, the exchange waits that long instead of the timeout
     * its request type selects.
     *
     * With `failure_message`, a failed exchange hands back its own message,
     * built by this exchange, so no other exchange can replace it (#950).
     *
     * With `may_dispatch`, asks it once the turn is held. If it refuses,
     * returns false with FAILED_PRECONDITION and sends nothing (#1004).
     *
     * With `trace`, says whether the whole request was written, and whether no
     * reply came in time. A write that fails leaves a truncated frame, which
     * the provider cannot act on.
     */
    bool send_request(const anolis::deviceprovider::v1::Request &request,
                      anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                      anolis::deviceprovider::v1::Status_Code &status,
                      std::optional<std::chrono::milliseconds> lock_wait = std::nullopt,
                      std::optional<int> timeout_ms = std::nullopt, std::string *failure_message = nullptr,
                      const DispatchCheck *may_dispatch = nullptr, Trace *trace = nullptr,
                      Priority priority = Priority::Rest);

    /** @brief The body of send_request(), run with the turn held; a failure's message goes to `message`. */
    bool exchange_locked(const anolis::deviceprovider::v1::Request &request,
                         anolis::deviceprovider::v1::Response &response, uint64_t request_id,
                         anolis::deviceprovider::v1::Status_Code &status, std::optional<int> timeout_ms,
                         std::string &message, Trace *trace = nullptr, bool may_abandon = false);

    /** @brief start(), with `Hello` and `WaitReady` cut short at `deadline` when given. */
    bool start_impl(std::optional<std::chrono::steady_clock::time_point> deadline, Handshake &handshake);

    /**
     * @brief The wait for one startup RPC: `own_timeout_ms`, cut to what is left before `deadline`.
     *
     * Returns false, with error_ set, when nothing is left.
     */
    bool startup_wait(int own_timeout_ms, std::optional<std::chrono::steady_clock::time_point> deadline,
                      const char *rpc, int &wait_ms);

    /** @brief `Hello`, waiting at most `timeout_ms`. */
    bool hello_within(anolis::deviceprovider::v1::HelloResponse &response, int timeout_ms);
    /** @brief `WaitReady`, waiting at most `timeout_ms`, which is also its `max_wait_ms_hint`. */
    bool wait_ready_within(anolis::deviceprovider::v1::WaitReadyResponse &response, int timeout_ms);

    /**
     * @brief Wait for the reply to `expected_request_id` within the given timeout.
     *
     * A reply that does not come leaves the session usable (#986), unless it is
     * the last of `timeouts_to_end_` in a row, outputs are being made safe, or
     * `counted_as` is empty: a request none of whose replies may be missed. It may
     * still come: a reply to a request that timed out is discarded, here and in a
     * later wait. A reply to any other request, and a frame that is not whole
     * when the time is up, end the session.
     *
     * With `starting`, also gives up once `stopping_` is true, and with
     * `may_abandon` once `abandon_health_` is.
     */
    bool wait_for_response(anolis::deviceprovider::v1::Response &response, uint64_t expected_request_id, int timeout_ms,
                           bool heartbeat, bool starting, bool may_abandon, const std::string &counted_as,
                           anolis::deviceprovider::v1::Status_Code &status, std::string &message, Trace *trace);

    /** @brief One exchange had no reply in time: counts it, and ends the session if it was one too many. */
    void reply_overdue(uint64_t request_id, int timeout_ms, const std::string &counted_as,
                       anolis::deviceprovider::v1::Status_Code &status, std::string &message, Trace *trace);

    /** @brief A request had its reply in time, an error included: its counts start again. */
    void answered(const std::string &counted_as);
};

}  // namespace provider
}  // namespace anolis

#pragma once

/**
 * @file provider_session.hpp
 * @brief What the kernel does with a running provider, in the runtime's own types (#1101).
 *
 * The session of kernel RFC D2. Each result carries this exchange's own error,
 * so no caller reads a provider-wide "last error" another exchange may have
 * overwritten (#950).
 */

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "provider/provider_lifecycle.hpp"
#include "provider/provider_report.hpp"
#include "provider/provider_turn.hpp"
#include "values/device.hpp"
#include "values/value.hpp"

namespace anolis {
namespace provider {

/** @brief One reading of one signal, as the provider gave it. */
struct Sample {
    std::string signal_id;
    values::Value value;
    values::Quality quality = values::Quality::Unspecified;
    /** The provider's timestamp, when it gave one. */
    std::optional<std::chrono::system_clock::time_point> timestamp;
};

/** @brief A call that the provider answered with success, and the values it returned, by name. */
struct Done {
    std::map<std::string, values::Value> results;
};

/** @brief A loss of its controller that a provider reports (#987). */
struct ControllerLoss {
    std::uint64_t episode = 0;  // counts the losses on this session, from 1
    /** When the provider declared it, on its own clock, when it said. */
    std::optional<std::chrono::system_clock::time_point> started_at;
};

/** @brief A heartbeat that was sent, and how long each part of the exchange took (#987). */
struct HeartbeatReply {
    bool answered = false;  // in time; a later answer is taken in by a later exchange
    // What this answer reports, and answers that came late since the last heartbeat.
    std::vector<ControllerLoss> losses;
    std::chrono::microseconds queue_wait{0};
    std::chrono::microseconds write{0};
    std::chrono::microseconds reply{0};
    std::chrono::steady_clock::time_point written_at;
};

/**
 * @brief Asked once a call has the session, immediately before it is sent.
 *
 * Returning false withdraws the call: nothing is sent. It runs on the caller's
 * thread with the session held, so it must not start another exchange.
 */
using DispatchCheck = std::function<bool()>;

/**
 * @brief A running provider, as the kernel uses it.
 *
 * Threading: callers may use a session from several threads; an
 * implementation serializes its own exchanges.
 */
class ProviderSession {
public:
    virtual ~ProviderSession() = default;

    /** @brief Whether the session is usable now. */
    virtual bool is_available() const = 0;

    /**
     * @brief Read signals from one device.
     *
     * On failure the error's code is the provider's when it answered with one,
     * or a transport code (Unavailable, DeadlineExceeded) when it did not.
     */
    virtual Result<std::vector<Sample>> read(const std::string &device_id, const std::vector<std::string> &signal_ids,
                                             Priority priority = Priority::Rest) = 0;

    /**
     * @brief Call a device function, asking `may_dispatch` last (#1004).
     *
     * The call can wait for the provider's turn behind another call, a poll or
     * a health read, so what allowed it may no longer hold when its turn comes. When
     * `may_dispatch` returns false, nothing is sent and the call fails; the
     * caller knows why. A session that fails the call before asking
     * `may_dispatch` at all, as one no longer healthy does (#1117), sent
     * nothing either, and its error says why. A failure's
     * `ExchangeError::may_have_been_written` says whether the request may have
     * reached the provider; an implementation that cannot tell leaves it true,
     * since a call that makes outputs safe is sent again only when it is false
     * (#1131).
     *
     * With Priority::Stop it goes ahead of every request that waits with another,
     * not of one in progress (#986).
     */
    virtual Result<Done> call(const std::string &device_id, const values::FunctionSpec &function,
                              const std::map<std::string, values::Value> &args, const DispatchCheck &may_dispatch,
                              Priority priority = Priority::Rest) = 0;

    /**
     * @brief The provider's own report of its health and its devices'.
     *
     * It includes devices the provider expected but could not bring up
     * (reported unreachable), which are therefore absent from the registry.
     *
     * With `max_wait`, gives up when the session stays busy that long: one
     * exchange is in flight per session, so a read without it queues behind a
     * stuck call for up to that call's timeout (#411). It then sends nothing
     * and fails. Once sent, the exchange keeps the normal timeout: cutting it
     * short would mark the session unhealthy.
     */
    virtual Result<ProviderReport> health(std::optional<std::chrono::milliseconds> max_wait) = 0;

    /** @brief Whether the provider said it can report the loss of its controller (`supports_will`, #987). */
    virtual bool supports_controller_loss() const { return false; }

    /**
     * @brief Have the provider report when no heartbeat has come for `heartbeat_timeout` (#987).
     *
     * The observe regime of the controller-loss RFC: the provider only reports,
     * and changes no output. The same again is accepted and changes nothing.
     * Fails when nothing was sent, as when `may_dispatch` refuses once the turn
     * is held, and when the provider answered with an error.
     */
    virtual Result<HeartbeatReply> observe_controller(std::chrono::milliseconds /*heartbeat_timeout*/,
                                                      const DispatchCheck & /*may_dispatch*/) {
        return ExchangeError{values::Status::Unimplemented, "controller loss is not supported", false};
    }

    /** @brief Tell the provider that the runtime makes progress (#987). Fails as observe_controller() does. */
    virtual Result<HeartbeatReply> heartbeat(const DispatchCheck & /*may_dispatch*/) {
        return ExchangeError{values::Status::Unimplemented, "controller loss is not supported", false};
    }
};

/**
 * @brief A provider as the runtime holds it: its lifecycle and its session.
 *
 * The runtime's restart and shutdown stop providers through the registry; the
 * router, state cache, health snapshot and HTTP use only the session. Holding
 * the two apart is for the host steps (kernel RFC, steps 12 and 15).
 */
class Provider : public ProviderSession, public ProviderLifecycle {};

}  // namespace provider
}  // namespace anolis

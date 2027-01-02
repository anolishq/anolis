#pragma once

/**
 * @file provider_turn.hpp
 * @brief One provider's turn: who may make the next exchange (kernel RFC, D6; #1117).
 *
 * Held for one exchange. A software stop's own requests go ahead of every other
 * waiter (#986), and a heartbeat ahead of the rest (#987); so do its calls to devices that may
 * not answer, but two in a row at most (#1221). An exchange in
 * progress is not interrupted. Otherwise first come, first served: waiters are served in the order they arrived, so
 * polling cannot starve a call.
 *
 * Order of locks (D6): a stop's turn, then a provider's turn, then state. The kernel's
 * state locks may be taken while a turn is held; no thread waits for a turn
 * while it holds one of them, and no stop, mode transition or re-assert starts
 * while a turn is held (#427). In a ThreadSanitizer build the turn is annotated
 * as a mutex, so deadlock detection checks this order.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "provider/loop_progress.hpp"

namespace anolis {
namespace provider {

/**
 * @brief Whether calls that make the machine safe are being sent (#986).
 *
 * That is a stop's or a re-assert's safe-state calls, the hooks of a mode
 * change, or startup up to its safe state. A provider that lets one request
 * time out in that time is given up, in an exchange already in progress too, so
 * that the calls to the other providers do not wait for it again.
 */
class MakingSafe {
public:
    /** @brief From its construction until it goes. They may overlap. Movable, not copyable. */
    class Scope {
    public:
        explicit Scope(std::shared_ptr<MakingSafe> of) : of_(std::move(of)) { ++of_->scopes_; }
        Scope(Scope &&other) noexcept = default;
        Scope &operator=(Scope &&) = delete;
        ~Scope() {
            if (of_ != nullptr) {
                --of_->scopes_;
            }
        }
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;

    private:
        std::shared_ptr<MakingSafe> of_;
    };

    bool active() const { return scopes_ > 0; }

private:
    std::atomic<int> scopes_{0};
};

/**
 * @brief While it lives, the requests of this thread are those of a stop to devices that
 *        may not answer (#1221).
 *
 * One that gets no answer does not count towards the end of its provider's session: a
 * board without power is no sign that the provider hangs, which its polls still notice.
 * And they wait for the turn as Priority::Late.
 */
class LateCalls {
public:
    LateCalls();
    ~LateCalls();
    LateCalls(const LateCalls &) = delete;
    LateCalls &operator=(const LateCalls &) = delete;

    static bool on_this_thread();
};

/** @brief Who goes first among those that wait for a provider's turn, the first named first (#986). */
enum class Priority {
    Stop,       // a software stop's own calls, and the read after each, which the stop waits for
    Heartbeat,  // so that polling cannot starve it (#987)
    Late,       // see LateCalls: ahead of the rest, as a second stop may wait for one, but two in a row at most
    Rest,
};

class ProviderTurn {
public:
    /** @brief The turn while it is held; given back when this goes. Movable, not copyable. */
    class Held {
    public:
        Held() = default;
        Held(const Held &) = delete;
        Held &operator=(const Held &) = delete;
        Held(Held &&other) noexcept : turn_(other.turn_) { other.turn_ = nullptr; }
        Held &operator=(Held &&other) noexcept;
        ~Held();

        explicit operator bool() const { return turn_ != nullptr; }

    private:
        friend class ProviderTurn;
        explicit Held(ProviderTurn *turn) : turn_(turn) {}
        ProviderTurn *turn_ = nullptr;
    };

    /**
     * @brief `making_safe` is shared by all of a runtime's turns; without one it is never active.
     *
     * `tick_progress` is shared too: the turn tells it when the tick loop's
     * thread waits for this turn, and holds it (#987).
     */
    explicit ProviderTurn(std::shared_ptr<const MakingSafe> making_safe = nullptr,
                          std::shared_ptr<LoopProgress> tick_progress = nullptr);
    ~ProviderTurn();
    ProviderTurn(const ProviderTurn &) = delete;
    ProviderTurn &operator=(const ProviderTurn &) = delete;

    /** @brief Wait for the turn, without a bound. */
    Held take(Priority priority = Priority::Rest);

    /**
     * @brief Wait at most `max_wait` for the turn (#411).
     *
     * Empty when it was not served in time: the waiter leaves the queue
     * without holding up the ones after it. One served just as its wait runs
     * out holds the turn.
     */
    Held take_within(std::chrono::milliseconds max_wait);

    /** @brief Whether calls that make the machine safe are being sent, to this provider or another (#986). */
    bool making_safe() const { return making_safe_ != nullptr && making_safe_->active(); }

    /** @brief How long one exchange may take: its write and its reply each have the provider's timeout (#987). */
    void set_exchange_limit(std::chrono::milliseconds limit) { exchange_limit_ms_ = limit.count(); }

    /** @brief How many wait for the turn now, not counting its holder. For tests. */
    std::size_t waiting() const;

    /** @brief How many times the turn has been taken. For tests. */
    std::uint64_t served() const;

private:
    using Ticket = std::pair<Priority, std::uint64_t>;

    // Joins the queue. Under mutex_.
    Ticket join(Priority priority);
    // Whether `ticket` is served now. Under mutex_.
    bool is_next(const Ticket &ticket) const;
    // Leaves the queue as the holder. Under mutex_.
    void hold(const Ticket &ticket);
    void give_back();
    // The tick loop's progress, when this is its thread; null otherwise.
    LoopProgress *progress_here() const {
        return tick_progress_ != nullptr && tick_progress_->on_loop_thread() ? tick_progress_.get() : nullptr;
    }

    const std::shared_ptr<const MakingSafe> making_safe_;
    const std::shared_ptr<LoopProgress> tick_progress_;
    std::atomic<std::chrono::milliseconds::rep> exchange_limit_ms_{0};
    mutable std::mutex mutex_;
    std::condition_variable served_cv_;
    std::uint64_t next_ticket_ = 0;
    std::set<Ticket> waiting_;  // in the order they are served
    bool held_ = false;
    int late_in_a_row_ = 0;  // served last
    std::uint64_t taken_ = 0;
    // The address ThreadSanitizer knows the turn by: not mutex_'s, which it
    // already tracks, so that a timed wait that fails is not seen as a double
    // lock of mutex_.
    char tsan_tag_ = 0;
};

/**
 * @brief The turns by provider id, kept across a provider's replacement.
 *
 * Every handle made for one id is given the same turn, so an exchange on an
 * old handle and one on its replacement wait for each other. Any other
 * implementation of a provider for that id is given it too (#840).
 */
class ProviderTurns {
public:
    /** @brief The turn for `provider_id`, made on first use. */
    std::shared_ptr<ProviderTurn> for_id(const std::string &provider_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto &turn = turns_[provider_id];
        if (!turn) {
            turn = std::make_shared<ProviderTurn>(making_safe_, tick_progress_);
        }
        return turn;
    }

    /** @brief While the result lives, one timeout ends any provider's session (#986). */
    MakingSafe::Scope make_safe() { return MakingSafe::Scope(making_safe_); }

    /** @brief The tick loop's progress, which every turn tells of that loop's exchanges (#987). */
    const std::shared_ptr<LoopProgress> &tick_progress() const { return tick_progress_; }

private:
    const std::shared_ptr<LoopProgress> tick_progress_ = std::make_shared<LoopProgress>();
    const std::shared_ptr<MakingSafe> making_safe_ = std::make_shared<MakingSafe>();
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<ProviderTurn>> turns_;
};

}  // namespace provider
}  // namespace anolis

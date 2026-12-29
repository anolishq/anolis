#pragma once

/**
 * @file provider_turn.hpp
 * @brief One provider's turn: who may make the next exchange (kernel RFC, D6; #1117).
 *
 * Held for one exchange. First come, first served: waiters are served in the
 * order they arrived, so polling cannot starve a call. #986 extends the order
 * with priorities; there are none yet.
 *
 * Order of locks (D6): the stop lock, then a turn, then state. The kernel's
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

    /** @brief `making_safe` is shared by all of a runtime's turns; without one it is never active. */
    explicit ProviderTurn(std::shared_ptr<const MakingSafe> making_safe = nullptr);
    ~ProviderTurn();
    ProviderTurn(const ProviderTurn &) = delete;
    ProviderTurn &operator=(const ProviderTurn &) = delete;

    /** @brief Wait for the turn, without a bound. */
    Held take();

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

    /** @brief How many wait for the turn now, not counting its holder. For tests. */
    std::size_t waiting() const;

    /** @brief How many times the turn has been taken. For tests. */
    std::uint64_t served() const;

private:
    void give_back();
    // Moves serving_ past tickets whose waiters gave up. Under mutex_.
    void skip_abandoned();

    const std::shared_ptr<const MakingSafe> making_safe_;
    mutable std::mutex mutex_;
    std::condition_variable served_cv_;
    std::uint64_t next_ticket_ = 0;
    std::uint64_t serving_ = 0;
    bool held_ = false;
    std::uint64_t taken_ = 0;
    std::set<std::uint64_t> abandoned_;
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
            turn = std::make_shared<ProviderTurn>(making_safe_);
        }
        return turn;
    }

    /** @brief While the result lives, one timeout ends any provider's session (#986). */
    MakingSafe::Scope make_safe() { return MakingSafe::Scope(making_safe_); }

private:
    const std::shared_ptr<MakingSafe> making_safe_ = std::make_shared<MakingSafe>();
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<ProviderTurn>> turns_;
};

}  // namespace provider
}  // namespace anolis

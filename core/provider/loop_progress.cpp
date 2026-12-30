#include "provider/loop_progress.hpp"

#include <algorithm>

namespace anolis {
namespace provider {

void LoopProgress::watch_this_thread() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        doing_ = Doing::Turning;
        since_ = Clock::now();
        last_turn_.reset();
    }
    thread_.store(std::this_thread::get_id(), std::memory_order_release);
}

void LoopProgress::unwatch() { thread_.store(std::thread::id{}, std::memory_order_release); }

void LoopProgress::turned(Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (last_turn_) {
        longest_interval_ =
            std::max(longest_interval_, std::chrono::duration_cast<std::chrono::milliseconds>(now - *last_turn_));
    }
    last_turn_ = now;
    doing_ = Doing::Turning;
    since_ = now;
}

void LoopProgress::waits_for_turn(std::chrono::milliseconds limit, Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    doing_ = Doing::Waiting;
    since_ = now;
    exchange_limit_ = limit;
}

void LoopProgress::exchange_begins(std::chrono::milliseconds limit, Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    doing_ = Doing::Exchanging;
    since_ = now;
    exchange_limit_ = limit;
}

void LoopProgress::exchange_ends(Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    doing_ = Doing::Turning;
    since_ = now;
}

std::optional<std::chrono::milliseconds> LoopProgress::stalled_for(Clock::time_point now,
                                                                   std::chrono::milliseconds progress_timeout,
                                                                   std::chrono::milliseconds turn_wait) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::chrono::milliseconds allowed = progress_timeout;
    if (doing_ == Doing::Waiting) {
        allowed = std::max(turn_wait, exchange_limit_);
    } else if (doing_ == Doing::Exchanging) {
        allowed = exchange_limit_;
    }
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(now - since_);
    if (spent <= allowed) {
        return std::nullopt;
    }
    return spent;
}

std::chrono::milliseconds LoopProgress::longest_interval() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return longest_interval_;
}

}  // namespace provider
}  // namespace anolis

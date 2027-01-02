#include "provider/provider_turn.hpp"

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ANOLIS_TSAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define ANOLIS_TSAN 1
#endif

#ifdef ANOLIS_TSAN
#include <sanitizer/tsan_interface.h>
#endif

namespace anolis {
namespace provider {

namespace {

#ifdef ANOLIS_TSAN
void annotate_create(void *tag) { __tsan_mutex_create(tag, 0); }
void annotate_destroy(void *tag) { __tsan_mutex_destroy(tag, 0); }
void annotate_pre_lock(void *tag, unsigned flags) { __tsan_mutex_pre_lock(tag, flags); }
void annotate_post_lock(void *tag, unsigned flags) { __tsan_mutex_post_lock(tag, flags, 0); }
void annotate_pre_unlock(void *tag) { __tsan_mutex_pre_unlock(tag, 0); }
void annotate_post_unlock(void *tag) { __tsan_mutex_post_unlock(tag, 0); }
constexpr unsigned kTryLock = __tsan_mutex_try_lock;
constexpr unsigned kTryLockFailed = __tsan_mutex_try_lock_failed;
#else
void annotate_create(void *) {}
void annotate_destroy(void *) {}
void annotate_pre_lock(void *, unsigned) {}
void annotate_post_lock(void *, unsigned) {}
void annotate_pre_unlock(void *) {}
void annotate_post_unlock(void *) {}
constexpr unsigned kTryLock = 0;
constexpr unsigned kTryLockFailed = 0;
#endif

thread_local int late_calls = 0;

}  // namespace

LateCalls::LateCalls() { ++late_calls; }
LateCalls::~LateCalls() { --late_calls; }
bool LateCalls::on_this_thread() { return late_calls > 0; }

ProviderTurn::Held &ProviderTurn::Held::operator=(Held &&other) noexcept {
    if (this != &other) {
        if (turn_ != nullptr) {
            turn_->give_back();
        }
        turn_ = other.turn_;
        other.turn_ = nullptr;
    }
    return *this;
}

ProviderTurn::Held::~Held() {
    if (turn_ != nullptr) {
        turn_->give_back();
    }
}

ProviderTurn::ProviderTurn(std::shared_ptr<const MakingSafe> making_safe, std::shared_ptr<LoopProgress> tick_progress)
    : making_safe_(std::move(making_safe)), tick_progress_(std::move(tick_progress)) {
    annotate_create(&tsan_tag_);
}

ProviderTurn::~ProviderTurn() { annotate_destroy(&tsan_tag_); }

ProviderTurn::Ticket ProviderTurn::join(Priority priority) {
    if (priority == Priority::Rest && LateCalls::on_this_thread()) {
        priority = Priority::Late;
    }
    return *waiting_.emplace(priority, next_ticket_++).first;
}

bool ProviderTurn::is_next(const Ticket &ticket) const {
    if (held_) {
        return false;
    }
    auto next = waiting_.begin();
    if (next->first == Priority::Late && late_in_a_row_ >= 2) {
        // A call and the read after it, then one of the others, so that they do not hold up every poll.
        const auto other = waiting_.lower_bound({Priority::Rest, 0});
        next = other != waiting_.end() ? other : next;
    }
    return *next == ticket;
}

void ProviderTurn::hold(const Ticket &ticket) {
    waiting_.erase(ticket);
    held_ = true;
    late_in_a_row_ = ticket.first == Priority::Late ? late_in_a_row_ + 1 : 0;
    ++taken_;
}

ProviderTurn::Held ProviderTurn::take(Priority priority) {
    LoopProgress *progress = progress_here();
    if (progress != nullptr) {
        progress->waits_for_turn(std::chrono::milliseconds(exchange_limit_ms_));
    }
    annotate_pre_lock(&tsan_tag_, 0);
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const Ticket ticket = join(priority);
        served_cv_.wait(lock, [&] { return is_next(ticket); });
        hold(ticket);
    }
    if (progress != nullptr) {
        progress->exchange_begins(std::chrono::milliseconds(exchange_limit_ms_));
    }
    annotate_post_lock(&tsan_tag_, 0);
    return Held(this);
}

ProviderTurn::Held ProviderTurn::take_within(std::chrono::milliseconds max_wait) {
    LoopProgress *progress = progress_here();
    if (progress != nullptr) {
        progress->waits_for_turn(std::chrono::milliseconds(exchange_limit_ms_));
    }
    annotate_pre_lock(&tsan_tag_, kTryLock);
    bool served = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const Ticket ticket = join(Priority::Rest);
        served = served_cv_.wait_for(lock, max_wait, [&] { return is_next(ticket); });
        if (served) {
            hold(ticket);
        } else {
            // Gave up while another holds the turn or is to be served before it,
            // so nobody waits for this one.
            waiting_.erase(ticket);
        }
    }
    if (!served) {
        if (progress != nullptr) {
            progress->exchange_ends();
        }
        annotate_post_lock(&tsan_tag_, kTryLock | kTryLockFailed);
        return Held();
    }
    if (progress != nullptr) {
        progress->exchange_begins(std::chrono::milliseconds(exchange_limit_ms_));
    }
    annotate_post_lock(&tsan_tag_, kTryLock);
    return Held(this);
}

void ProviderTurn::give_back() {
    if (LoopProgress *progress = progress_here()) {
        progress->exchange_ends();
    }
    annotate_pre_unlock(&tsan_tag_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        held_ = false;
    }
    served_cv_.notify_all();
    annotate_post_unlock(&tsan_tag_);
}

std::size_t ProviderTurn::waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return waiting_.size();
}

std::uint64_t ProviderTurn::served() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return taken_;
}

}  // namespace provider
}  // namespace anolis

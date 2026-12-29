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

}  // namespace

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

ProviderTurn::ProviderTurn(std::shared_ptr<const MakingSafe> making_safe) : making_safe_(std::move(making_safe)) {
    annotate_create(&tsan_tag_);
}

ProviderTurn::~ProviderTurn() { annotate_destroy(&tsan_tag_); }

ProviderTurn::Held ProviderTurn::take() {
    annotate_pre_lock(&tsan_tag_, 0);
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const std::uint64_t ticket = next_ticket_++;
        served_cv_.wait(lock, [&] { return serving_ == ticket; });
        held_ = true;
        ++taken_;
    }
    annotate_post_lock(&tsan_tag_, 0);
    return Held(this);
}

ProviderTurn::Held ProviderTurn::take_within(std::chrono::milliseconds max_wait) {
    annotate_pre_lock(&tsan_tag_, kTryLock);
    bool served = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const std::uint64_t ticket = next_ticket_++;
        served = served_cv_.wait_for(lock, max_wait, [&] { return serving_ == ticket; });
        if (served) {
            held_ = true;
            ++taken_;
        } else {
            // Gave up: the ticket is passed over when its time comes, so the
            // waiters after it are not held up.
            abandoned_.insert(ticket);
        }
    }
    if (!served) {
        annotate_post_lock(&tsan_tag_, kTryLock | kTryLockFailed);
        return Held();
    }
    annotate_post_lock(&tsan_tag_, kTryLock);
    return Held(this);
}

void ProviderTurn::give_back() {
    annotate_pre_unlock(&tsan_tag_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        held_ = false;
        ++serving_;
        skip_abandoned();
    }
    served_cv_.notify_all();
    annotate_post_unlock(&tsan_tag_);
}

void ProviderTurn::skip_abandoned() {
    for (auto it = abandoned_.find(serving_); it != abandoned_.end(); it = abandoned_.find(serving_)) {
        abandoned_.erase(it);
        ++serving_;
    }
}

std::size_t ProviderTurn::waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(next_ticket_ - serving_) - (held_ ? 1U : 0U) - abandoned_.size();
}

std::uint64_t ProviderTurn::served() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return taken_;
}

}  // namespace provider
}  // namespace anolis

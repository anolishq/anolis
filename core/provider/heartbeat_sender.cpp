#include "provider/heartbeat_sender.hpp"

#include <algorithm>
#include <format>
#include <utility>

#include "logging/logger.hpp"

namespace anolis {
namespace provider {

namespace {

using Clock = std::chrono::steady_clock;

// How often the sender looks whether a heartbeat is due, the runtime makes
// progress again, or a restart has published another session.
constexpr std::chrono::milliseconds kLook{50};

double ms(std::chrono::microseconds value) { return static_cast<double>(value.count()) / 1000.0; }

std::chrono::milliseconds since(Clock::time_point then) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - then);
}

}  // namespace

void DurationSamples::add(std::chrono::microseconds value) {
    if (kept_.size() < kKept) {
        kept_.push_back(value);
    } else {
        kept_[next_] = value;
        next_ = (next_ + 1) % kKept;
    }
    largest_ = std::max(largest_, value);
}

std::string DurationSamples::summary() const {
    if (kept_.empty()) {
        return "none";
    }
    auto sorted = kept_;
    std::sort(sorted.begin(), sorted.end());
    const auto at = [&](std::size_t percent) { return sorted[(sorted.size() - 1) * percent / 100]; };
    return std::format("median {:.1f} ms, p99 {:.1f} ms, max {:.1f} ms", ms(at(50)), ms(at(99)), ms(largest_));
}

HeartbeatSender::HeartbeatSender(std::string provider_id, std::chrono::milliseconds heartbeat_timeout, Session session,
                                 Stalled stalled)
    : provider_id_(std::move(provider_id)),
      heartbeat_timeout_(heartbeat_timeout),
      interval_(heartbeat_timeout / 3),
      session_(std::move(session)),
      stalled_(std::move(stalled)),
      may_send_([this] { return !stopping() && !stalled_().has_value(); }) {}

HeartbeatSender::~HeartbeatSender() { stop(); }

void HeartbeatSender::start() {
    if (!thread_.joinable()) {
        thread_ = std::thread(&HeartbeatSender::loop, this);
    }
}

void HeartbeatSender::request_stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
}

void HeartbeatSender::stop() {
    request_stop();
    if (thread_.joinable()) {
        thread_.join();
        log_measurements();
    }
}

bool HeartbeatSender::stopping() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
}

void HeartbeatSender::loop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        lock.unlock();
        step();
        lock.lock();
        wake_.wait_for(lock, std::min(kLook, interval_), [this] { return stopping_; });
    }
}

void HeartbeatSender::step() {
    const auto session = session_();
    if (session == nullptr || !session->is_available() || !session->supports_controller_loss() ||
        refused_.lock() == session) {
        return;
    }
    const auto why = stalled_();
    note_stall(why);
    if (why) {
        return;
    }
    if (asked_.lock() != session) {
        asked_ = session;
        due_ = Clock::now();  // a new session is asked at once
    }
    if (Clock::now() < due_) {
        return;
    }
    if (observed_.lock() != session) {
        observe(session);
    } else {
        beat(*session);
    }
}

void HeartbeatSender::observe(const std::shared_ptr<ProviderSession> &session) {
    const auto reply = session->observe_controller(heartbeat_timeout_, may_send_);
    if (reply) {
        observed_ = session;
        last_written_ = reply.value().written_at;
        due_ = reply.value().written_at + interval_;
        LOG_INFO("[Heartbeat] Provider '" << provider_id_ << "' reports when no heartbeat has come for "
                                          << heartbeat_timeout_.count() << " ms; one is sent every "
                                          << interval_.count() << " ms");
        return;
    }
    // One without a reply is sent again, and one that was not sent as soon as it
    // may be. The provider's own refusal stands for the session.
    if (reply.error().no_reply || reply.error().code == values::Status::DeadlineExceeded) {
        due_ = Clock::now() + interval_;
    }
    if (reply.error().may_have_been_written && !reply.error().no_reply && session->is_available()) {
        refused_ = session;
        LOG_WARN("[Heartbeat] Provider '" << provider_id_ << "' says it supports controller loss but refused to "
                                          << "observe this runtime: " << reply.error().message);
    }
}

void HeartbeatSender::beat(ProviderSession &session) {
    const auto reply = session.heartbeat(may_send_);
    if (!reply) {
        // Sent without an answer yet, or not sent since too many have none. One
        // its check refused goes out as soon as the runtime makes progress.
        if (reply.error().no_reply || reply.error().code == values::Status::DeadlineExceeded) {
            ++missed_;
            due_ = Clock::now() + interval_;
        }
        return;
    }
    const auto &beat = reply.value();
    ++answered_;
    if (last_written_) {
        intervals_.add(std::chrono::duration_cast<std::chrono::microseconds>(beat.written_at - *last_written_));
    }
    queue_waits_.add(beat.queue_wait);
    writes_.add(beat.write);
    replies_.add(beat.reply);
    if (beat.loss) {
        ++losses_;
        std::string when;
        if (last_written_) {
            when += std::format(
                "; the last one before this went out {} ms earlier",
                std::chrono::duration_cast<std::chrono::milliseconds>(beat.written_at - *last_written_).count());
        }
        if (beat.loss->started_at) {
            when += std::format("; it declared the loss {} ms ago",
                                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now() -
                                                                                      *beat.loss->started_at)
                                    .count());
        }
        LOG_WARN("[Heartbeat] Provider '" << provider_id_ << "' had no heartbeat for " << heartbeat_timeout_.count()
                                          << " ms and reports the loss of its controller (loss " << beat.loss->episode
                                          << " of this session)" << when << ". It changed no output.");
    }
    last_written_ = beat.written_at;
    // On the beat, or at once when a wait has made this one late.
    due_ = std::max(due_ + interval_, beat.written_at);
}

void HeartbeatSender::note_stall(const std::optional<std::string> &why) {
    if (why && !stalled_since_) {
        stalled_since_ = Clock::now();
        LOG_WARN("[Heartbeat] No heartbeat goes to provider '" << provider_id_ << "': " << *why);
    } else if (!why && stalled_since_) {
        LOG_INFO("[Heartbeat] Heartbeats to provider '" << provider_id_ << "' go on after "
                                                        << since(*stalled_since_).count() << " ms");
        stalled_since_.reset();
    }
}

void HeartbeatSender::log_measurements() const {
    if (answered_ + missed_ == 0) {
        return;
    }
    LOG_INFO("[Heartbeat] Provider '" << provider_id_ << "': " << answered_ << " heartbeats answered, " << missed_
                                      << " not in time, " << losses_ << " losses reported. Between two: "
                                      << intervals_.summary() << ". Wait for the turn: " << queue_waits_.summary()
                                      << ". Write: " << writes_.summary() << ". Reply: " << replies_.summary());
}

}  // namespace provider
}  // namespace anolis

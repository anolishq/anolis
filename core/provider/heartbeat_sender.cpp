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
        beat(session);
    }
}

void HeartbeatSender::observe(const std::shared_ptr<ProviderSession> &session) {
    const auto sent = session->observe_controller(heartbeat_timeout_, may_send_);
    if (!sent) {
        not_sent(session, sent.error());
        return;
    }
    // Without an answer yet too: the provider has it, and its timer may run. A
    // refusal that comes late is logged by the session.
    observed_ = session;
    last_written_ = sent.value().written_at;
    due_ = sent.value().written_at + interval_;
    LOG_INFO("[Heartbeat] Provider '" << provider_id_ << "' reports when no heartbeat has come for "
                                      << heartbeat_timeout_.count() << " ms; one is sent every " << interval_.count()
                                      << " ms");
}

void HeartbeatSender::beat(const std::shared_ptr<ProviderSession> &session) {
    const auto sent = session->heartbeat(may_send_);
    if (!sent) {
        not_sent(session, sent.error());
        return;
    }
    const auto &beat = sent.value();
    if (last_written_) {
        intervals_.add(std::chrono::duration_cast<std::chrono::microseconds>(beat.written_at - *last_written_));
    }
    queue_waits_.add(beat.queue_wait);
    writes_.add(beat.write);
    if (beat.answered) {
        ++answered_;
        replies_.add(beat.reply);
    } else {
        ++missed_;
    }
    for (const auto &loss : beat.losses) {
        ++losses_;
        std::string when;
        if (loss.started_at) {
            when = std::format(", {} ms ago", std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now() - *loss.started_at)
                                                  .count());
        }
        LOG_WARN("[Heartbeat] Provider '" << provider_id_ << "' had no heartbeat for " << heartbeat_timeout_.count()
                                          << " ms and reports the loss of its controller (loss " << loss.episode
                                          << " of this session" << when << "). It changed no output.");
    }
    last_written_ = beat.written_at;
    // On the beat, or at once when a wait has made this one late.
    due_ = std::max(due_ + interval_, beat.written_at);
}

void HeartbeatSender::not_sent(const std::shared_ptr<ProviderSession> &session, const ExchangeError &error) {
    if (error.may_have_been_written) {
        // The provider answered with an error, or the session ended.
        due_ = Clock::now() + interval_;
        if (session->is_available()) {
            refused_ = session;
            LOG_WARN("[Heartbeat] Provider '" << provider_id_ << "' says it supports controller loss but refused: "
                                              << error.message << ". It gets no more heartbeats.");
        }
    } else if (error.code == values::Status::DeadlineExceeded) {
        ++held_back_;  // too many have no answer
        due_ = Clock::now() + interval_;
    }
    // One its check refused goes out as soon as the runtime makes progress.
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
    if (answered_ + missed_ + held_back_ == 0) {
        return;
    }
    LOG_INFO("[Heartbeat] Provider '" << provider_id_ << "': " << answered_ << " heartbeats answered in time, "
                                      << missed_ << " not, " << held_back_ << " held back, " << losses_
                                      << " losses reported. Between two: " << intervals_.summary()
                                      << ". Wait for the turn: " << queue_waits_.summary()
                                      << ". Write: " << writes_.summary() << ". Reply: " << replies_.summary());
}

}  // namespace provider
}  // namespace anolis

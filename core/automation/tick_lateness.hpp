#pragma once

/**
 * @file tick_lateness.hpp
 * @brief How late the automation tick loop starts its ticks (#1106).
 *
 * Lateness is the time from a tick's nominal time to its start. A tick is
 * missed if it had not started when the next was due; the loop still runs it,
 * late, so a missed tick is not a dropped one.
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace anolis {
namespace automation {

/// What /v0/automation/status and the anolis_automation_health row report.
struct TickLatenessView {
    int64_t period_ms = 0;
    uint64_t window_ticks = 0;  ///< Ticks behind p50_ms, p99_ms and max_ms.
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    uint64_t ticks = 0;         ///< Ticks started this run.
    uint64_t missed_ticks = 0;  ///< Of those, started a period or more late.
    double run_max_ms = 0.0;
    double overdue_ms = 0.0;  ///< How long the next tick has been due; 0 when none is owed.
};

/// Not thread-safe: the owner locks around every method except summarize().
class TickLateness {
public:
    using Clock = std::chrono::steady_clock;

    /// The window holds this much time's worth of ticks at the nominal rate.
    static constexpr std::chrono::milliseconds kWindow{60000};

    /// A copy to summarize once the owner's lock is released.
    struct Snapshot {
        std::chrono::milliseconds period{};
        std::vector<uint32_t> window_us;
        uint64_t ticks = 0;
        uint64_t missed = 0;
        int64_t run_max_us = 0;
        int64_t overdue_us = 0;
    };

    void configure(std::chrono::milliseconds period) {
        period_ = period;
        window_us_.reserve(capacity());
        reset();
    }

    /// Forgets the run. Keeps the window's allocation.
    void reset() {
        window_us_.clear();
        next_slot_ = 0;
        ticks_ = 0;
        missed_ = 0;
        run_max_us_ = 0;
        due_.reset();
    }

    /// A tick with this nominal time starts now. The next is due a period after
    /// the nominal time, however late this one is.
    void started(Clock::time_point nominal, Clock::time_point now) {
        const auto late = std::max(now - nominal, Clock::duration::zero());
        const int64_t late_us = std::chrono::duration_cast<std::chrono::microseconds>(late).count();
        const auto sample = static_cast<uint32_t>(std::min<int64_t>(late_us, std::numeric_limits<uint32_t>::max()));
        if (window_us_.size() < capacity()) {
            window_us_.push_back(sample);
        } else {
            window_us_[next_slot_] = sample;
            next_slot_ = (next_slot_ + 1) % window_us_.size();
        }
        ++ticks_;
        if (late >= period_) {
            ++missed_;
        }
        run_max_us_ = std::max(run_max_us_, late_us);
        due_ = nominal + period_;
    }

    /// The loop owes no tick: the run has ended or is ending.
    void nothing_due() { due_.reset(); }

    /// Nothing until the run has ticked.
    std::optional<Snapshot> snapshot(Clock::time_point now) const {
        if (ticks_ == 0) {
            return std::nullopt;
        }
        Snapshot snap{period_, window_us_, ticks_, missed_, run_max_us_, 0};
        if (due_ && now > *due_) {
            snap.overdue_us = std::chrono::duration_cast<std::chrono::microseconds>(now - *due_).count();
        }
        return snap;
    }

    static TickLatenessView summarize(Snapshot snap) {
        std::vector<uint32_t>& window = snap.window_us;
        std::sort(window.begin(), window.end());
        // Nearest rank: the smallest sample that at least `percent` of them do not exceed.
        const auto percentile_ms = [&window](size_t percent) {
            return window.empty() ? 0.0 : to_ms(window[(window.size() * percent + 99) / 100 - 1]);
        };
        TickLatenessView view;
        view.period_ms = snap.period.count();
        view.window_ticks = window.size();
        view.p50_ms = percentile_ms(50);
        view.p99_ms = percentile_ms(99);
        view.max_ms = percentile_ms(100);
        view.ticks = snap.ticks;
        view.missed_ticks = snap.missed;
        view.run_max_ms = to_ms(snap.run_max_us);
        view.overdue_ms = to_ms(snap.overdue_us);
        return view;
    }

private:
    static double to_ms(int64_t us) { return static_cast<double>(us) / 1000.0; }

    size_t capacity() const { return static_cast<size_t>(kWindow / period_); }

    std::chrono::milliseconds period_{100};
    std::vector<uint32_t> window_us_;  ///< µs, saturating at about 71 minutes; a ring once full.
    size_t next_slot_ = 0;
    uint64_t ticks_ = 0;
    uint64_t missed_ = 0;
    int64_t run_max_us_ = 0;
    std::optional<Clock::time_point> due_;
};

}  // namespace automation
}  // namespace anolis

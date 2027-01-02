// A prototype of the kernel's authority (docs/rfcs/kernel.md, D4): one value,
// changed by a few functions and judged by one. It is not the runtime's code and
// nothing in the runtime includes it. Step 9 writes the real one.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
namespace anolis::kernel {
enum class Mode : uint8_t { Idle, Manual, Auto, Fault };
enum class Phase : uint8_t { None, Before, Commit, After };
enum class Refusal : uint8_t {
    FaultPending,
    BadTransition,
    AfterHooksRunning,
    Overtaken,
    ModeMoved,
    Uncovered,
    Latched,
    IdleMode,
    AutoEnded,
    ManualInAuto,
    Stale
};
struct Transition {
    Phase phase = Phase::None;
    Mode from = Mode::Idle, to = Mode::Idle, committed_from = Mode::Idle;
    bool overtaken = false;  // a FAULT was requested since this transition was
    // Its stop mark is stale (#1196, #1200): a stop has engaged, or one has been
    // cleared, since it was asked for. Dropped once it has committed or been refused.
    bool asked_stale = false;
};
enum class Origin : uint8_t { Operator, Tree, Hook, SafeState };
// Rules a test may break, to show that the check notices.
struct Rules {
    bool tree_rechecks_leaving = true, tree_rechecks_mode = true, tree_rechecks_latch = true;
    bool fault_blocks_commit = true, commit_checks_cover = true, commit_checks_latch = true;
    bool idle_waits_at_commit = true, idle_waits_at_request = true, overtaken_refused = true,
         fault_tolerates_move = true, stale_refused = true, fault_hooks_pass_idle = true, ladder_any_mode = true,
         stop_fault_marks = true;
};
struct Authority {
    Mode mode = Mode::Idle;
    bool stop_latched = false;
    bool auto_covered = true;  // every actuating inventory has an AUTO->FAULT hook
    bool block_manual_in_auto = true;
    std::array<Transition, 3> transitions{};

    static bool valid(Mode f, Mode t) {
        if (t == Mode::Fault) return f != Mode::Fault;
        if (f == Mode::Fault || f == Mode::Auto || f == Mode::Idle) return t == Mode::Manual;
        return t == Mode::Auto || t == Mode::Idle;
    }
    static bool toward_actuation(Mode f, Mode t) {
        return t == Mode::Auto || (t == Mode::Manual && (f == Mode::Fault || f == Mode::Idle));
    }
    static bool pending(const Transition& t) { return t.phase == Phase::Before || t.phase == Phase::Commit; }
    bool fault_pending() const {
        for (auto& t : transitions)
            if (pending(t) && t.to == Mode::Fault) return true;
        return false;
    }
    bool leaving_auto() const {
        for (auto& t : transitions)
            if (pending(t) && t.from == Mode::Auto && t.to != Mode::Auto) return true;
        return false;
    }
    bool leave_auto_hooks_running() const {
        for (auto& t : transitions)
            if (t.phase == Phase::After && t.committed_from == Mode::Auto) return true;
        return false;
    }
    void mark_fault_requested() {
        for (auto& t : transitions)
            if (t.phase != Phase::None) t.overtaken = true;
    }
    std::optional<Refusal> request(int slot, Mode to, const Rules& r) {
        if (to == Mode::Fault)
            mark_fault_requested();
        else if (fault_pending())
            return Refusal::FaultPending;
        if (!valid(mode, to)) return Refusal::BadTransition;
        if (to == Mode::Idle && r.idle_waits_at_request && leave_auto_hooks_running())
            return Refusal::AfterHooksRunning;
        auto& t = transitions[slot];
        t.phase = Phase::Before;
        t.from = mode;
        t.to = to;
        if (to != Mode::Fault) {
            t.overtaken = false;
            t.asked_stale = false;
        }
        return std::nullopt;
    }
    std::optional<Refusal> commit(int slot, const Rules& r) {
        auto& t = transitions[slot];
        auto refuse = [&](Refusal why) {
            t.phase = Phase::None;
            t.asked_stale = false;
            return why;
        };
        // A FAULT that finds FAULT committed, by the stop, returns at once with no
        // after-phase (mode_manager.cpp, "a concurrent FAULT entry").
        if (t.to == Mode::Fault && mode == Mode::Fault) {
            t.phase = Phase::None;
            t.asked_stale = false;
            return std::nullopt;
        }
        if (t.to != Mode::Fault) {
            if (r.fault_blocks_commit && fault_pending()) return refuse(Refusal::FaultPending);
            if (t.to == Mode::Idle && r.idle_waits_at_commit && leave_auto_hooks_running())
                return refuse(Refusal::AfterHooksRunning);
            if (r.overtaken_refused && t.overtaken && toward_actuation(t.from, t.to)) return refuse(Refusal::Overtaken);
            if (mode != t.from) return refuse(Refusal::ModeMoved);
            if (t.to == Mode::Auto && r.commit_checks_cover && !auto_covered) return refuse(Refusal::Uncovered);
            if (t.to == Mode::Auto && r.commit_checks_latch && stop_latched) return refuse(Refusal::Latched);
            if (r.stale_refused && toward_actuation(t.from, t.to) && t.asked_stale) return refuse(Refusal::Stale);
        } else if (!r.fault_tolerates_move && mode != t.from)
            return refuse(Refusal::ModeMoved);
        t.committed_from = mode;
        mode = t.to;
        t.phase = Phase::After;
        t.asked_stale = false;
        return std::nullopt;
    }
    void finish(int slot) { transitions[slot].phase = Phase::None; }

    // The one admission decision. Pure; taken when the lane dispatches.
    // `asked_stale`: the caller's stop mark is stale. A hook leaving AUTO makes
    // safe and is exempt (makes_safe).
    std::optional<Refusal> admit(Origin o, bool actuating, int slot, const Rules& r, bool asked_stale = false) const {
        if (o == Origin::SafeState) return std::nullopt;
        if (o == Origin::Tree &&
            ((r.tree_rechecks_mode && mode != Mode::Auto) || (r.tree_rechecks_leaving && leaving_auto())))
            return Refusal::AutoEnded;
        if (o == Origin::Hook && transitions[slot].overtaken &&
            toward_actuation(transitions[slot].from, transitions[slot].to))
            return Refusal::Overtaken;
        // A hook's call on a change to FAULT passes the IDLE gate (#1207).
        if (mode == Mode::Idle &&
            !(o == Origin::Hook && r.fault_hooks_pass_idle && transitions[slot].to == Mode::Fault))
            return Refusal::IdleMode;
        if (o == Origin::Operator && block_manual_in_auto && mode == Mode::Auto) return Refusal::ManualInAuto;
        if (actuating && stop_latched && r.tree_rechecks_latch) return Refusal::Latched;
        if (actuating && o != Origin::Hook && r.stale_refused && asked_stale) return Refusal::Stale;
        return std::nullopt;
    }
};
}  // namespace anolis::kernel

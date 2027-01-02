// Explores the prototype in authority.hpp over the actions of tla/ModeDispatch.tla
// and checks that model's invariants. See ../README.md.
//
//   g++ -std=c++20 -O2 explore.cpp -o explore && ./explore
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_set>
#include <utility>

#include "authority.hpp"
using namespace anolis::kernel;
enum class Tree : uint8_t { Idle, Node, Wait };
struct World {
    Authority a;
    bool driven = false, laddered = false, fault_lost = false, auto_while_latched = false, stale_acted = false;
    bool tree_stale = false;    // the tick's stop mark is stale
    bool stop_faulted = false;  // the stop has made its own request for FAULT
    bool since[3] = {};
    Tree tree = Tree::Idle;
    std::string key() const {
        std::string k;
        auto p = [&](int v) { k.push_back(char(v)); };
        p(int(a.mode) | driven << 2 | a.stop_latched << 3 | laddered << 4 | !a.auto_covered << 5 | fault_lost << 6);
        p(auto_while_latched | int(tree) << 1 | since[0] << 3 | since[1] << 4 | since[2] << 5);
        p(stale_acted | tree_stale << 1 | stop_faulted << 2);
        for (auto& t : a.transitions) {
            p(int(t.phase) | int(t.from) << 2 | int(t.to) << 4 | t.overtaken << 6);
            p(int(t.committed_from) | t.asked_stale << 2);
        }
        return k;
    }
    // The ordinary callers are alike: a state and the one with them swapped are
    // kept as one, as TLC's SYMMETRY over Ops keeps them.
    std::string canonical() const {
        World swapped = *this;
        std::swap(swapped.a.transitions[0], swapped.a.transitions[1]);
        std::swap(swapped.since[0], swapped.since[1]);
        return std::min(key(), swapped.key());
    }
};
static const char* check(const World& w) {
    bool settled = w.tree == Tree::Idle;
    for (auto& t : w.a.transitions) settled = settled && t.phase == Phase::None;
    settled = settled && (!w.a.stop_latched || w.laddered);  // the stop has finished as well
    if (settled && w.a.mode != Mode::Auto && w.driven) return "SafeWhenSettledOutsideAuto";
    if (w.fault_lost) return "FaultAlwaysCommits";
    if (w.a.mode == Mode::Auto && !w.a.auto_covered) return "NoAutoWhenHookless";
    if (w.auto_while_latched) return "NoAutoEntryWhileLatched";
    if (w.a.stop_latched && w.laddered && w.driven) return "SafeWhileStopHolds";
    if (w.stale_acted) return "NothingFromBeforeAStopActs";
    return nullptr;
}
constexpr int F = 2;
// A stop engaging or being cleared makes every stop mark in use stale: one in use
// at a clear was taken before the stop, or while it held, since a stop does not
// engage while the latch holds here (IActuationLatch::is_stale).
static void stale_marks_in_use(World& w) {
    if (w.tree != Tree::Idle) w.tree_stale = true;
    for (int x = 0; x < 3; ++x)
        if (x != F && Authority::pending(w.a.transitions[x])) w.a.transitions[x].asked_stale = true;
}
// The stop's own set_mode(FAULT) in one step, as in ModeDispatch.tla: counted,
// marking every transition in progress, and committed, or a no-op in FAULT.
static void stop_fault(World& w, const Rules& r) {
    for (int x = 0; x < 3; ++x)
        w.since[x] |= Authority::pending(w.a.transitions[x]) && w.a.transitions[x].from == Mode::Fault;
    if (r.stop_fault_marks) w.a.mark_fault_requested();
    w.a.mode = Mode::Fault;
    w.stop_faulted = true;
}
static std::pair<size_t, const char*> run(bool hook_before, const Rules& r) {
    std::unordered_set<std::string> seen;
    std::deque<World> q;
    const char* bad = nullptr;
    auto push = [&](const World& w) {
        if (!seen.insert(w.canonical()).second) return;
        if (!bad) bad = check(w);
        q.push_back(w);
    };
    for (Mode m : {Mode::Manual, Mode::Auto}) {
        World w;
        w.a.mode = m;
        for (auto& t : w.a.transitions) t.from = t.to = t.committed_from = m;
        push(w);
    }
    while (!q.empty() && !bad) {
        const World s = q.front();
        q.pop_front();
        for (int c = 0; c < 3; ++c) {
            const auto& t = s.a.transitions[c];
            if (t.phase == Phase::None) {
                for (Mode to : {Mode::Idle, Mode::Manual, Mode::Auto, Mode::Fault}) {
                    if ((to == Mode::Fault) != (c == F) || (to == s.a.mode && to != Mode::Fault)) continue;
                    World w = s;
                    if (c == F)
                        for (int x = 0; x < 3; ++x)
                            w.since[x] |=
                                Authority::pending(s.a.transitions[x]) && s.a.transitions[x].from == Mode::Fault;
                    const auto no = w.a.request(c, to, r);
                    if (no && c != F) continue;  // refused, nothing changes
                    if (c != F) w.since[c] = false;
                    push(w);
                }
            } else if (t.phase == Phase::Before || t.phase == Phase::After) {
                World w = s;
                const bool mine = (t.phase == Phase::Before) == hook_before;
                const Mode left = t.phase == Phase::Before ? t.from : t.committed_from;
                if (mine && left == Mode::Auto && t.to != Mode::Auto && !s.a.admit(Origin::Hook, true, c, r))
                    w.driven = false;
                if (t.phase == Phase::Before)
                    w.a.transitions[c].phase = Phase::Commit;
                else
                    w.a.finish(c);
                push(w);
            } else {
                World w = s;
                const auto no = w.a.commit(c, r);
                if (!no && c != F) {
                    w.auto_while_latched |= t.to == Mode::Auto && s.a.stop_latched;
                    w.fault_lost |= s.since[c];
                    w.stale_acted |= Authority::toward_actuation(t.from, t.to) && t.asked_stale;
                }
                if (no && c == F) w.fault_lost = true;
                push(w);
            }
        }
        World w = s;
        if (s.tree == Tree::Idle && s.a.mode == Mode::Auto) {
            w.tree = Tree::Node;
            w.tree_stale = false;
            push(w);
            w = s;
        }
        if (s.tree == Tree::Node) {
            w.tree = Tree::Wait;
            push(w);
        }
        if (s.tree == Tree::Wait) {
            const bool stale = s.tree_stale;
            if (!s.a.admit(Origin::Tree, true, -1, r, stale)) {
                w.driven = true;
                w.stale_acted = w.stale_acted || stale;
            }
            w.tree = Tree::Node;
            push(w);
            w.tree = Tree::Idle;  // the tick ends and drops its mark
            w.tree_stale = false;
            push(w);
        }
        if (s.a.auto_covered && s.a.mode != Mode::Auto) {
            w = s;
            w.a.auto_covered = false;
            push(w);
        }
        if (!s.a.stop_latched) {
            w = s;
            w.a.stop_latched = true;
            stale_marks_in_use(w);  // the stop is counted
            push(w);                // pressed: it requests FAULT once its calls are made
            stop_fault(w, r);       // observed: it enters FAULT at once (#1197)
            push(w);
        }
        if (s.a.stop_latched && !s.laddered) {
            w = s;
            w.laddered = true;
            // The ladder turns the output off in any mode (#1195, #1205); before,
            // with a safe state that drove nothing, only from AUTO.
            if (r.ladder_any_mode || s.a.mode == Mode::Auto) w.driven = false;
            push(w);
        }
        if (s.a.stop_latched && s.laddered && !s.stop_faulted) {
            w = s;
            stop_fault(w, r);  // a pressed stop, its calls made, requests FAULT
            push(w);
        }
        if (s.a.stop_latched && s.laddered && s.stop_faulted) {  // a clear waits for the stop's turn
            w = s;
            w.a.stop_latched = w.laddered = false;
            w.stop_faulted = false;
            stale_marks_in_use(w);  // each was taken before the stop or while it held
            push(w);
        }
    }
    return {seen.size(), bad};
}
// Exits 1 if anything below is not what the README and the RFC say.
int main() {
    const char* const settled = "SafeWhenSettledOutsideAuto";
    bool as_published = true;
    auto is = [](const char* found, const char* expected) {
        return found && expected ? !std::strcmp(found, expected) : found == expected;
    };
    for (bool before : {true, false}) {
        // What TLC finds for tla/ModeDispatch.tla, which has the code's rules
        // since kernel step 9 (#1208), pinned in tla/check.py.
        const std::size_t tlc = before ? 13318879 : 13505847;
        auto [m, bad] = run(before, Rules{});
        std::printf("code rules, hook %-6s: %zu states, %s (TLC pins %zu)\n", before ? "before" : "after", m,
                    bad ? bad : "ok", tlc);
        as_published = as_published && !bad && m == tlc;
    }
    struct Mut {
        const char* name;
        bool Rules::*rule;
        const char* before;  // the invariant that breaks without the rule
        const char* after;
    };
    for (Mut m :
         {Mut{"tree_rechecks_leaving", &Rules::tree_rechecks_leaving, settled, nullptr},
          {"tree_rechecks_mode", &Rules::tree_rechecks_mode, settled, settled},
          {"tree_rechecks_latch", &Rules::tree_rechecks_latch, "SafeWhileStopHolds", "SafeWhileStopHolds"},
          {"fault_blocks_commit", &Rules::fault_blocks_commit, nullptr, nullptr},
          {"commit_checks_cover", &Rules::commit_checks_cover, "NoAutoWhenHookless", "NoAutoWhenHookless"},
          {"commit_checks_latch", &Rules::commit_checks_latch, "NoAutoEntryWhileLatched", "NoAutoEntryWhileLatched"},
          {"idle_waits_at_commit", &Rules::idle_waits_at_commit, nullptr, settled},
          {"overtaken_refused", &Rules::overtaken_refused, "FaultAlwaysCommits", "FaultAlwaysCommits"},
          {"fault_tolerates_move", &Rules::fault_tolerates_move, nullptr, nullptr},
          {"stale_refused", &Rules::stale_refused, "NothingFromBeforeAStopActs", "NothingFromBeforeAStopActs"},
          {"fault_hooks_pass_idle", &Rules::fault_hooks_pass_idle, nullptr, nullptr},
          {"ladder_any_mode", &Rules::ladder_any_mode, "SafeWhileStopHolds", "SafeWhileStopHolds"},
          {"stop_fault_marks", &Rules::stop_fault_marks, "FaultAlwaysCommits", "FaultAlwaysCommits"}}) {
        Rules r;
        r.*(m.rule) = false;
        if (!std::strcmp(m.name, "idle_waits_at_commit")) r.idle_waits_at_request = true;
        auto b = run(true, r).second;
        auto a = run(false, r).second;
        std::printf("drop %-22s: before=%s after=%s\n", m.name, b ? b : "ok", a ? a : "ok");
        as_published = as_published && is(b, m.before) && is(a, m.after);
    }
    if (!as_published) std::puts("not what the README and the RFC say");
    return as_published ? 0 : 1;
}

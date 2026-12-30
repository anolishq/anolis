#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// BehaviorTree.CPP includes
#include <behaviortree_cpp/basic_types.h>

#include "automation/automation_engine.hpp"
#include "automation/bt_services.hpp"
#include "automation/definition_check.hpp"
#include "automation/tick_lateness.hpp"
#include "provider/loop_progress.hpp"

// BehaviorTree.CPP forward declarations
namespace BT {
class Tree;
class BehaviorTreeFactory;
}  // namespace BT

namespace anolis {

// Forward declarations
namespace state {
class StateCache;
}
namespace control {
class CallRouter;
}
namespace provider {
class Provider;
}  // namespace provider
namespace registry {
class ProviderRegistry;
}  // namespace registry
namespace events {
class EventEmitter;
}  // namespace events

namespace automation {

class ModeManager;
class ParameterManager;

/**
 * Automation Health Status
 */
enum class BTStatus {
    BT_IDLE,     // No tree loaded or not running
    BT_RUNNING,  // Tree executing normally
    BT_STALLED,  // Tree returning FAILURE for multiple ticks
    BT_ERROR     // Critical error (e.g., exception during tick)
};

/**
 * Automation Health Information
 */
struct AutomationHealth {
    BTStatus bt_status = BTStatus::BT_IDLE;
    uint64_t last_tick_ms = 0;
    uint64_t ticks_since_progress = 0;
    uint64_t total_ticks = 0;
    std::string last_error;
    uint64_t error_count = 0;
    std::string current_tree;
};

/**
 * BT Runtime
 *
 * Manages Behavior Tree lifecycle for the Anolis automation layer.
 *
 * Architecture constraints:
 * - BT nodes read ONLY via StateCache (no direct provider access)
 * - BT nodes act ONLY via CallRouter (validated control path)
 * - Single-threaded tick loop in dedicated thread
 * - Tick rate configurable (default 10 Hz)
 *
 * The BT engine is a CONSUMER of kernel services (StateCache, CallRouter),
 * not a new subsystem layered beneath them.
 *
 * Implements the neutral `IAutomationEngine` seam (Phase 0); the BT-specific
 * surface (`tick`, `get_health`) is retained for the HTTP layer
 * + tests until Phase 1 (#114) moves the wire onto the neutral `status()` view.
 */
class BTRuntime : public IAutomationEngine {
public:
    /**
     * Construct BT runtime with kernel service dependencies.
     *
     * @param state_cache Reference to state cache (for reading device state)
     * @param call_router Reference to call router (for device calls)
     * @param provider_registry Provider registry (for CallRouter::execute_call)
     * @param mode_manager Mode state machine (for AUTO/MANUAL gating)
     * @param parameter_manager Parameter manager (nullptr if not used)
     */
    BTRuntime(state::StateCache& state_cache, control::CallRouter& call_router,
              registry::ProviderRegistry& provider_registry, ModeManager& mode_manager,
              ParameterManager* parameter_manager = nullptr);

    ~BTRuntime();

    // Non-copyable, non-movable (manages thread)
    BTRuntime(const BTRuntime&) = delete;
    BTRuntime& operator=(const BTRuntime&) = delete;
    BTRuntime(BTRuntime&&) = delete;
    BTRuntime& operator=(BTRuntime&&) = delete;

    /**
     * Load behavior tree from XML file.
     *
     * @param path Path to BehaviorTree.CPP XML file
     * @return true if loaded successfully, false otherwise
     */
    bool load_tree(const std::string& path);

    // ---- IAutomationEngine seam (neutral; no BT types) ----
    std::string_view engine_kind() const override { return "behavior_tree"; }

    /// Atomic staged load: read bytes -> digest -> parse candidate -> build
    /// version -> swap under def_mutex_. A failed load preserves the previous
    /// active definition + version.
    LoadOutcome load(const AutomationDefinitionRef& ref) override;

    /// What check_against_config found (#808).
    struct ConfigCheck {
        std::vector<std::string> refusals;  // one per node, naming it
        int unchecked_ports = 0;            // param/device_handle ports read from the blackboard
    };

    /// Checks the loaded tree against what the config declares (#808): a
    /// literal `param` must name a declared parameter of a type its node
    /// reads, and a literal `device_handle` must name a declared provider and
    /// a device. Ports that read the blackboard are counted, not checked;
    /// that includes a SubTree port, whose literal on the SubTree element is
    /// not followed. --check-config and Runtime::initialize run it, the
    /// latter before any provider starts.
    ConfigCheck check_against_config(const std::vector<std::string>& provider_ids) const;

    /// Every device call and signal read in the loaded tree, one per node, with
    /// what its ports give as literals (#824). A port that reads the
    /// blackboard, a SubTree port included, is unset, and so is one left out.
    std::vector<DeclaredUse> declared_uses() const;

    /// Start using the engine's configured tick rate (set via the BT-specific
    /// start(int) or the construction default).
    bool start(std::string& error) override;

    void stop() override;
    bool is_running() const override;

    /// One coherent neutral status snapshot (read under def_mutex_).
    AutomationStatusView status() const override;

    /// The exact loaded definition snapshot (not a disk re-read).
    std::optional<DefinitionArtifact> definition() const override;

    void set_event_sink(const std::shared_ptr<events::EventEmitter>& emitter) override;

    // ---- BT-specific surface (retained for tests + the not-yet-migrated HTTP
    //      layer; removed in Phase 1 #114 / Phase 4 #117) ----

    /**
     * Start BT tick loop in dedicated thread.
     *
     * @param tick_rate_hz Tick frequency in Hz (e.g., 10 = 100ms period)
     * @return true if started successfully, false if already running or not loaded
     */
    bool start(int tick_rate_hz = 10);

    /**
     * Execute a single BT tick (for testing or manual control).
     *
     * Note: Normally called by tick loop thread, but exposed for unit testing.
     *
     * @return BT::NodeStatus (SUCCESS, FAILURE, RUNNING)
     */
    BT::NodeStatus tick();

    /**
     * Get current automation health status.
     *
     * @return AutomationHealth struct with current health metrics
     */
    AutomationHealth get_health() const;

    /**
     * @brief Set event emitter for fault notifications
     *
     * When set, BTRuntime emits an AutomationFaultEvent on a tick exception.
     * Must be called before start().
     *
     * @param emitter Shared pointer to EventEmitter (can be nullptr to disable)
     */
    void set_event_emitter(const std::shared_ptr<events::EventEmitter>& emitter);

    /**
     * @brief A decoupled sink for engine faults, called as `(locus, message,
     * occurred_at_epoch_ms)` from the tick thread on a tick exception.
     *
     * Keeps BTRuntime independent of the run subsystem: the runtime wires this to
     * the RunJournal's non-blocking enqueue so a fault is journaled durably off
     * the tick thread. The sink MUST NOT block or fsync on the calling thread.
     */
    using FaultSink =
        std::function<void(const std::string& locus, const std::string& message, int64_t occurred_at_epoch_ms)>;
    void set_fault_sink(FaultSink sink);

    /** @brief Where the tick loop says that it turns (#987). Set before start(). */
    void set_progress(std::shared_ptr<provider::LoopProgress> progress) { progress_ = std::move(progress); }

    /**
     * @brief What the tick loop does once the root returns SUCCESS or FAILURE (#596).
     *
     * false (the default, `automation.on_terminal: repeat`) re-ticks the tree
     * from the root, as a control-loop tree needs. true (`stop`) ends the run:
     * no more ticks and so no more calls, and status() reports completed or
     * failed until a new run starts, on entering AUTO or loading a definition.
     */
    void set_stop_on_terminal(bool stop);

    /**
     * @brief How many failed calls in a row fault the runtime, of one device
     * and function or at one CallDevice node
     * (`automation.max_consecutive_call_failures`, default 3; #678, #1177).
     */
    void set_max_consecutive_call_failures(int limit);

    /**
     * @brief Counts one device call's outcome and emits an
     * `automation_call_failed` event for a failure.
     *
     * Two counts of failures in a row are kept. The one by device and function
     * is exact when a function is one output, or all of them at once. The one
     * by node is for a provider whose function picks the output by an argument:
     * there a call that works for one output says nothing about another, and
     * would set the first count back for ever (#1177).
     *
     * @return The fault reason once either count is at the limit, else empty.
     * CallDeviceNode throws it.
     */
    std::string record_call_result(const DeviceCallOutcome& outcome);

    /// True when called on the tick loop thread, e.g. from a mode-change
    /// callback that a tick exception's FAULT transition dispatched.
    bool on_tick_thread() const;

private:
    /**
     * Non-virtual stop implementation (so the destructor and the virtual stop()
     * override share one body without a virtual call during destruction).
     */
    void stop_impl();

    /**
     * Tick loop thread function.
     * Runs continuously at configured rate until stop() is called.
     */
    void tick_loop();

    /**
     * Populate BT blackboard with typed kernel service references.
     * Called before ticking to keep direct
     * tick() and threaded mode consistent.
     */
    void populate_blackboard(BT::Tree& tree);

    /**
     * @brief A new tree built from the loaded definition, for a new AUTO run (#811).
     *
     * Instantiated from the trees the active definition registered at load,
     * so no file is read again; null with `error` set if it cannot be, as
     * after a load refused after parsing. `replaces` is the tree that was
     * active when it was called.
     */
    std::shared_ptr<BT::Tree> fresh_tree(std::shared_ptr<BT::Tree>& replaces, std::string& error);

    /**
     * Clear the tick status, error count, stall count and last error that
     * make status() report `failed` or `blocked`, so they belong to the run
     * they happened in. Called on load() and on entering AUTO. Caller holds
     * health_mutex_.
     */
    void reset_run_status_locked();

    // Kernel service references (non-owning)
    state::StateCache& state_cache_;
    control::CallRouter& call_router_;
    registry::ProviderRegistry& provider_registry_;
    ModeManager& mode_manager_;
    ParameterManager* parameter_manager_;  // nullable

    // Active-definition state, guarded by def_mutex_. The mutex is taken only
    // around the swap (never during file read / XML parse) and around reads in
    // status()/definition()/get_health()/tick(). tree_ is a
    // shared_ptr so an in-flight tick keeps its tree alive across a swap.
    mutable std::mutex def_mutex_;
    std::unique_ptr<BT::BehaviorTreeFactory> factory_;
    std::shared_ptr<BT::Tree> tree_;
    std::string tree_path_;
    bool tree_loaded_ = false;
    std::string loaded_def_bytes_;  ///< Exact bytes that produced tree_ (truthful snapshot).
    std::string main_tree_id_;      ///< The active definition's main tree, for a new AUTO run (#811).
    /// Whether the factory's registered trees are the active definition's; a
    /// load refused after parsing leaves its own registered instead.
    bool registered_is_active_ = false;
    AutomationVersion version_;  ///< Version of the active definition.

    // Threading
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_on_terminal_{false};
    std::atomic<bool> tick_saw_automation_stopped_{false};  ///< A call this tick was refused because AUTO is ending.
    std::atomic<int> max_consecutive_call_failures_{3};
    std::unique_ptr<std::thread> tick_thread_;
    std::atomic<std::thread::id> tick_thread_id_{};  ///< Set by the tick loop itself while it runs.
    int tick_rate_hz_ = 10;

    // Health tracking
    mutable std::mutex health_mutex_;
    uint64_t last_tick_ms_ = 0;
    BT::NodeStatus last_tick_status_ = BT::NodeStatus::IDLE;
    bool run_ended_ = false;  // under stop_on_terminal_, the root returned SUCCESS or FAILURE this run
    uint64_t ticks_since_progress_ = 0;
    uint64_t total_ticks_ = 0;
    std::string last_error_;
    uint64_t error_count_ = 0;
    std::vector<CallFailureView> call_failures_;            // this run's failed device calls (#678)
    std::unordered_map<uint16_t, uint64_t> node_failures_;  // by node UID, failures since its last success (#1177)
    TickLateness tick_lateness_;                            // this run's ticks (#1106)

    // Event emitter (optional, for error notifications)
    std::shared_ptr<events::EventEmitter> event_emitter_;
    FaultSink fault_sink_;
    std::shared_ptr<provider::LoopProgress> progress_;  // set_progress(); null when nothing asks

    std::atomic<uint64_t> next_event_id_{1};
};

}  // namespace automation
}  // namespace anolis

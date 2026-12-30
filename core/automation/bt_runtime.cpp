#include "automation/bt_runtime.hpp"

#include <behaviortree_cpp/blackboard.h>
#include <behaviortree_cpp/bt_factory.h>
#include <openssl/evp.h>
#include <tinyxml2.h>

#include <algorithm>
#include <array>
#include <behaviortree_cpp/scripting/any_types.hpp>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <string_view>
#include <thread>

#include "automation/bt_nodes.hpp"
#include "automation/parameter_manager.hpp"
#include "control/call_router.hpp"
#include "control/mode_manager.hpp"
#include "events/event_emitter.hpp"
#include "logging/logger.hpp"
#include "state/state_cache.hpp"

namespace anolis {
namespace automation {

namespace {

std::string sha256_hex(const std::string &data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    if (EVP_Digest(data.data(), data.size(), md, &md_len, EVP_sha256(), nullptr) != 1) {
        return "";
    }
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(static_cast<size_t>(md_len) * 2);
    for (unsigned int i = 0; i < md_len; ++i) {
        out.push_back(hex[md[i] >> 4]);
        out.push_back(hex[md[i] & 0x0F]);
    }
    return out;
}

std::string file_basename(const std::string &path) {
    auto slash = path.find_last_of("/\\");
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    auto dot = name.find_last_of('.');
    return (dot == std::string::npos) ? name : name.substr(0, dot);
}

// What a node may still carry in other_attributes. BehaviorTree.CPP takes its
// own reserved attributes out before they get there: the pre and post
// conditions of the linked version (so a newer version's, such as 4.11's
// _onlyIf, is run by it and never reaches this check) and _autoremap.
// These three it neither runs nor rejects: _description is the editor's
// note, and _uid and _fullpath are what its own writer puts in a saved tree.
bool allowed_underscore_attribute(const std::string &name) {
    return name == "_description" || name == "_uid" || name == "_fullpath";
}

// BehaviorTree.CPP keeps an underscore attribute it does not know and ignores
// it, so a misspelt guard on a node, or a newer version's condition, did
// nothing and nothing said so (#805). Names the first such attribute, or "".
std::string unknown_underscore_attribute(const BT::Tree &tree) {
    for (const auto &subtree : tree.subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;  // the public, const config()
            for (const auto &[name, value] : visited.config().other_attributes) {
                (void)value;
                if (!name.empty() && name.front() == '_' && !allowed_underscore_attribute(name)) {
                    return std::format(
                        "node '{}' ({}) has attribute '{}', which this runtime does not run. A node may carry "
                        "the pre and post conditions of the linked BehaviorTree.CPP, _description, _uid, "
                        "_fullpath and _autoremap (which acts only on a SubTree)",
                        node->fullPath(), node->registrationName(), name);
                }
            }
        }
    }
    return "";
}

// Inputs (not outputs of the same name) an Anolis node reads with no fallback: what it acts on, and the
// value it checks or watches. An empty one is left as written, so the config
// check and the node treat it as they did; dropped, it would read as absent
// (EmitOnChangeOrInterval with no key fails every tick).
constexpr std::array<std::string_view, 7> kRequiredPorts = {"device_handle", "function_name", "signal_id", "param",
                                                            "value",         "request",       "key"};

// Groot2 saves every port a node's model declares, writing attr="" where the
// author left the field empty (#818). BehaviorTree.CPP reads "" as a value:
// it cannot convert it for a typed port, and an empty argN_str beside an
// argN_num is two value sources. On an Anolis node, an empty port with no
// default, or an empty default, is dropped so it reads as left out; one with
// a non-empty default is refused, since "" there cannot mean the default.
// Returns the refusal, or ""; `text` is what BehaviorTree.CPP is to parse. It
// parses text rather than the file, so the tree comes from the bytes that are
// digested (#571), and reading text it would resolve a relative <include>
// against the working directory: each is made absolute against `dir`, where it
// resolves reading the file. With neither to change, `text` is `bytes`.
std::string text_to_parse(const std::string &bytes, const std::filesystem::path &dir,
                          const BT::BehaviorTreeFactory &factory, std::string &text) {
    text = bytes;
    tinyxml2::XMLDocument doc;
    if (doc.Parse(bytes.c_str(), bytes.size()) != tinyxml2::XML_SUCCESS || doc.RootElement() == nullptr) {
        return "";  // BehaviorTree.CPP reports why when it parses it
    }
    const auto &manifests = factory.manifests();
    bool changed = false;
    std::string refusal;
    std::function<void(tinyxml2::XMLElement &)> visit = [&](tinyxml2::XMLElement &parent) {
        for (auto *element = parent.FirstChildElement(); element != nullptr && refusal.empty();
             element = element->NextSiblingElement()) {
            const std::string type = element->Name();
            const auto manifest = manifests.find(type);
            // BehaviorTree.CPP's own nodes keep an empty attribute as written
            // (Script code="" loads; dropped, it would be refused).
            if (manifest != manifests.end() && !factory.builtinNodes().contains(type)) {
                std::vector<std::string> empty;
                for (const auto *attribute = element->FirstAttribute(); attribute != nullptr;
                     attribute = attribute->Next()) {
                    if (*attribute->Value() == '\0' && manifest->second.ports.contains(attribute->Name())) {
                        empty.emplace_back(attribute->Name());
                    }
                }
                for (const auto &port : empty) {
                    // An output named like a required input (ReadSignal's
                    // `value`) is dropped like any other.
                    const bool required = std::ranges::find(kRequiredPorts, port) != kRequiredPorts.end() &&
                                          manifest->second.ports.at(port).direction() != BT::PortDirection::OUTPUT;
                    if (required) {
                        continue;
                    }
                    const std::string &fallback = manifest->second.ports.at(port).defaultValueString();
                    if (!fallback.empty()) {
                        const char *name = element->Attribute("name");
                        refusal = std::format(
                            "node '{}' ({}, line {}) has {}=\"\", and that port's default is '{}': leave the port "
                            "out to take the default, or give it a value",
                            name != nullptr ? name : type, type, element->GetLineNum(), port, fallback);
                        return;
                    }
                    element->DeleteAttribute(port.c_str());
                    changed = true;
                }
            }
            visit(*element);
        }
    };
    for (auto *tree = doc.RootElement()->FirstChildElement("BehaviorTree"); tree != nullptr && refusal.empty();
         tree = tree->NextSiblingElement("BehaviorTree")) {
        visit(*tree);
    }
    if (!refusal.empty()) {
        return refusal;
    }
    for (auto *include = doc.RootElement()->FirstChildElement("include"); include != nullptr;
         include = include->NextSiblingElement("include")) {
        const char *included = include->Attribute("path");
        if (included != nullptr && include->Attribute("ros_pkg") == nullptr &&
            std::filesystem::path(included).is_relative()) {
            include->SetAttribute("path", (dir / included).string().c_str());
            changed = true;
        }
    }
    if (changed) {
        tinyxml2::XMLPrinter printer;
        doc.Print(&printer);
        text = printer.CStr();
    }
    return "";
}

// A script, or a pre or post condition, that reads a blackboard name nothing
// in the tree sets loaded, and its first tick in AUTO threw (#809). Names the
// first such read, or "". The order nodes run in is not followed: a name set
// anywhere in the tree counts as set, and so does a name a script uses in the
// same assignment that sets it (`x := x + 1`). Every script here built with the tree,
// so it parses: Script, ScriptCondition and Precondition parse theirs when
// the node is built, and BehaviorTree.CPP parses the conditions then too.
std::string script_reading_an_unset_name(const BT::Tree &tree) {
    using BT::Scripting::TokenType;
    struct Read {
        const BT::TreeNode *node;
        std::string name;
    };
    std::set<const BT::Blackboard::Entry *> written;
    std::set<std::string> created;  // by `:=`, or SetBlackboard's literal output_key
    std::vector<Read> reads;
    const auto bare = [](std::string_view name) { return std::string(name.starts_with('@') ? name.substr(1) : name); };

    const auto scan = [&](const BT::TreeNode &node, const std::string &script) {
        const auto tokens = BT::Scripting::tokenize(script);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].type != TokenType::Identifier) {
                continue;
            }
            const std::string name(tokens[i].text);
            const TokenType next = i + 1 < tokens.size() ? tokens[i + 1].type : TokenType::EndOfInput;
            if (next == TokenType::ColonEqual) {
                created.insert(bare(name));
                continue;
            }
            const bool assigns = next == TokenType::Equal || next == TokenType::PlusEqual ||
                                 next == TokenType::MinusEqual || next == TokenType::StarEqual ||
                                 next == TokenType::SlashEqual;
            if (assigns) {
                if (const auto entry = node.config().blackboard->getEntry(name)) {
                    written.insert(entry.get());
                }
            }
            reads.push_back({&node, name});
        }
    };

    for (const auto &subtree : tree.subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;
            const auto &config = visited.config();
            for (const auto &[port, value] : config.output_ports) {
                // SetBlackboard reads output_key as the name of the entry it
                // writes, so only a literal one names it; `{key}` would read
                // the name from `key`.
                const bool set_blackboard_key = visited.registrationName() == "SetBlackboard" && port == "output_key";
                if (set_blackboard_key) {
                    if (!BT::TreeNode::isBlackboardPointer(value)) {
                        created.insert(bare(value));
                    }
                } else if (const auto key = BT::TreeNode::getRemappedKey(port, value)) {
                    if (const auto entry = config.blackboard->getEntry(std::string(key.value()))) {
                        written.insert(entry.get());
                    }
                }
            }
            const std::string &type = visited.registrationName();
            const char *script_port =
                (type == "Script" || type == "ScriptCondition") ? "code" : (type == "Precondition" ? "if" : nullptr);
            if (script_port != nullptr) {
                const auto found = config.input_ports.find(script_port);
                if (found != config.input_ports.end()) {
                    // A script given as `{key}` built only because a SubTree
                    // literal put it in the entry; read that script.
                    if (const auto key = BT::TreeNode::getRemappedKey(script_port, found->second)) {
                        const auto entry = config.blackboard->getEntry(std::string(key.value()));
                        if (entry && entry->value.isString()) {
                            scan(visited, entry->value.cast<std::string>());
                        }
                    } else {
                        scan(visited, found->second);
                    }
                }
            }
            for (const auto &[condition, script] : config.pre_conditions) {
                (void)condition;
                scan(visited, script);
            }
            for (const auto &[condition, script] : config.post_conditions) {
                (void)condition;
                scan(visited, script);
            }
        }
    }

    for (const auto &read : reads) {
        if (created.contains(bare(read.name))) {
            continue;
        }
        // An entry that already holds a value was set when the tree was
        // built: a literal on a SubTree port, or the port's model default.
        const auto entry = read.node->config().blackboard->getEntry(read.name);
        if (entry && (written.contains(entry.get()) || !entry->value.empty())) {
            continue;
        }
        return std::format(
            "node '{}' ({}) reads '{}' in a script or condition, and nothing in the tree sets it: no output "
            "port writes it, no SetBlackboard names it, no SubTree literal gives it a value and no script "
            "creates it with ':='",
            read.node->fullPath(), read.node->registrationName(), read.name);
    }
    return "";
}

// An EmitOnChangeOrInterval `sent` that nothing in the tree writes: not an
// entry some node's output port writes, such as a CallDevice's `success`, nor
// one a script assigns or SetBlackboard's literal output_key names (#812). The
// gate would never see its call's result, so it would send the command again
// every min_spacing_ms, for ever: a misspelt or literal `sent` does that. A
// script or SetBlackboard counts so that a gate whose calls run under
// ForceSuccess can combine their results into one entry.
std::string sent_nothing_writes(const BT::Tree &tree) {
    using BT::Scripting::TokenType;
    std::set<const BT::Blackboard::Entry *> written;
    std::set<std::string> named;  // a name a script or SetBlackboard writes, entry or not yet
    const auto bare = [](std::string_view name) { return std::string(name.starts_with('@') ? name.substr(1) : name); };
    const auto write = [&](const BT::NodeConfig &config, const std::string &name) {
        named.insert(bare(name));
        if (const auto entry = config.blackboard->getEntry(name)) {
            written.insert(entry.get());
        }
    };
    for (const auto &subtree : tree.subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;
            const auto &config = visited.config();
            const std::string &type = visited.registrationName();
            for (const auto &[port, value] : config.output_ports) {
                if (type == "SetBlackboard" && port == "output_key") {
                    if (!BT::TreeNode::isBlackboardPointer(value)) {
                        write(config, value);
                    }
                } else if (const auto key = BT::TreeNode::getRemappedKey(port, value)) {
                    if (const auto entry = config.blackboard->getEntry(std::string(key.value()))) {
                        written.insert(entry.get());
                    }
                }
            }
            if (type == "Script") {
                const auto code = config.input_ports.find("code");
                if (code != config.input_ports.end() && !BT::TreeNode::isBlackboardPointer(code->second)) {
                    const auto tokens = BT::Scripting::tokenize(code->second);
                    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
                        const TokenType next = tokens[i + 1].type;
                        const bool assigns = next == TokenType::ColonEqual || next == TokenType::Equal ||
                                             next == TokenType::PlusEqual || next == TokenType::MinusEqual ||
                                             next == TokenType::StarEqual || next == TokenType::SlashEqual;
                        if (tokens[i].type == TokenType::Identifier && assigns) {
                            write(config, std::string(tokens[i].text));
                        }
                    }
                }
            }
        }
    }
    for (const auto &subtree : tree.subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;
            if (visited.registrationName() != "EmitOnChangeOrInterval") {
                continue;
            }
            const auto &config = visited.config();
            const auto sent = config.input_ports.find("sent");
            if (sent == config.input_ports.end()) {
                continue;
            }
            const auto key = BT::TreeNode::getRemappedKey("sent", sent->second);
            const auto entry = key ? config.blackboard->getEntry(std::string(key.value())) : nullptr;
            const bool is_written = entry ? written.contains(entry.get()) : key && named.contains(bare(key.value()));
            if (!is_written) {
                return "node '" + visited.fullPath() + "' (EmitOnChangeOrInterval) has sent=\"" + sent->second +
                       "\", which nothing in the tree writes: wire it to the success output of the call the gate "
                       "drives, such as success=\"{write_ok}\" on its CallDevice";
            }
        }
    }
    return {};
}

// Which node made a failed call, and with what, for the log and the fault
// reason. A tree can send any text, so the arguments are cut at a character and
// kept on one line.
std::string made_by(const DeviceCallOutcome &outcome) {
    constexpr size_t kShown = 160;
    if (outcome.args.empty()) {
        return "node " + outcome.node;
    }
    size_t cut = std::min(outcome.args.size(), kShown);
    while (cut < outcome.args.size() && cut > 0 && (static_cast<unsigned char>(outcome.args[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    std::string shown = outcome.args.substr(0, cut);
    std::replace_if(shown.begin(), shown.end(), [](unsigned char c) { return c < 0x20 || c == 0x7F; }, ' ');
    if (cut < outcome.args.size()) {
        shown += std::format("... ({} bytes)", outcome.args.size());
    }
    return std::format("node {}, args {}", outcome.node, shown);
}

}  // namespace

BTRuntime::BTRuntime(state::StateCache &state_cache, control::CallRouter &call_router,
                     registry::ProviderRegistry &provider_registry, ModeManager &mode_manager,
                     ParameterManager *parameter_manager)
    : state_cache_(state_cache),
      call_router_(call_router),
      provider_registry_(provider_registry),
      mode_manager_(mode_manager),
      parameter_manager_(parameter_manager),
      factory_(std::make_unique<BT::BehaviorTreeFactory>()) {
    LOG_INFO("[BTRuntime] Initialized");

    // Register custom nodes
    register_nodes(*factory_);

    LOG_INFO("[BTRuntime] Registered custom node types");
}

BTRuntime::~BTRuntime() { stop_impl(); }

void BTRuntime::set_event_sink(const std::shared_ptr<events::EventEmitter> &emitter) { event_emitter_ = emitter; }

void BTRuntime::set_event_emitter(const std::shared_ptr<events::EventEmitter> &emitter) { set_event_sink(emitter); }

void BTRuntime::set_fault_sink(FaultSink sink) { fault_sink_ = std::move(sink); }

void BTRuntime::set_stop_on_terminal(bool stop) { stop_on_terminal_.store(stop, std::memory_order_release); }

void BTRuntime::set_max_consecutive_call_failures(int limit) {
    max_consecutive_call_failures_.store(limit < 1 ? 1 : limit, std::memory_order_release);
}

std::string BTRuntime::record_call_result(const DeviceCallOutcome &outcome) {
    const auto &device_handle = outcome.device_handle;
    const auto &function = outcome.function;
    const auto &error = outcome.error;
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    uint64_t consecutive = 0;
    uint64_t at_node = 0;
    {
        std::lock_guard<std::mutex> lock(health_mutex_);
        auto it = std::find_if(call_failures_.begin(), call_failures_.end(), [&](const CallFailureView &f) {
            return f.device_handle == device_handle && f.function == function;
        });
        if (outcome.success) {
            node_failures_.erase(outcome.node_uid);
            // A success resets the count; the last error stays visible.
            if (it != call_failures_.end()) {
                it->consecutive_failures = 0;
            }
            return "";
        }
        if (it == call_failures_.end()) {
            call_failures_.push_back(CallFailureView{device_handle, function, 0, "", 0});
            it = std::prev(call_failures_.end());
        }
        consecutive = ++it->consecutive_failures;
        it->last_error = error;
        it->last_failure_at_epoch_ms = now_ms;
        at_node = ++node_failures_[outcome.node_uid];
    }

    const std::string by = made_by(outcome);
    LOG_WARN(std::format("[BTRuntime] Automation call {} {} failed ({} in a row; {} in a row at {}): {}", device_handle,
                         function, consecutive, at_node, by, error));
    if (event_emitter_) {
        event_emitter_->emit(events::AutomationCallFailedEvent{next_event_id_.fetch_add(1), device_handle, function,
                                                               error, consecutive, now_ms});
    }

    const auto limit = static_cast<uint64_t>(max_consecutive_call_failures_.load(std::memory_order_acquire));
    if (consecutive < limit && at_node < limit) {
        return "";
    }
    const auto count = consecutive < limit ? at_node : consecutive;
    const std::string times = count == 1 ? "once" : std::format("{} times in a row", count);
    return std::format("automation call {} {} failed {}{}; last error: {}", device_handle, function, times,
                       consecutive < limit ? " at " + by : " (" + by + ")", error);
}

bool BTRuntime::on_tick_thread() const {
    return tick_thread_id_.load(std::memory_order_acquire) == std::this_thread::get_id();
}

LoadOutcome BTRuntime::load(const AutomationDefinitionRef &ref) {
    LoadOutcome outcome;
    const std::string &path = ref.source_path;

    // --- Slow work, done WITHOUT the lock so a swap never holds it during I/O. ---
    std::ifstream file(path, std::ios::binary);
    if (!file.good()) {
        outcome.error = "cannot open automation definition: " + path;
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    std::string text;
    if (const std::string empty = text_to_parse(bytes, std::filesystem::absolute(path).parent_path(), *factory_, text);
        !empty.empty()) {
        outcome.error = "automation definition refused: " + empty;
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }

    // From here the factory's registered trees are this load's: clear the last
    // load's, so their parsed XML is freed, and a new AUTO run instantiates
    // from them only once this load is the active definition (#811).
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        registered_is_active_ = false;
    }
    factory_->clearRegisteredBehaviorTrees();

    std::shared_ptr<BT::Tree> candidate;
    try {
        // digest_scope is "top_level_file" because only the top-level bytes are
        // hashed and kept: an <include> is read from its file here.
        candidate = std::make_shared<BT::Tree>(factory_->createTreeFromText(text));
    } catch (const std::exception &e) {
        outcome.error = std::string("failed to parse automation definition: ") + e.what();
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }
    if (const std::string unknown = unknown_underscore_attribute(*candidate); !unknown.empty()) {
        outcome.error = "automation definition refused: " + unknown;
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }
    if (const std::string unset = script_reading_an_unset_name(*candidate); !unset.empty()) {
        outcome.error = "automation definition refused: " + unset;
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }
    if (const std::string unwritten = sent_nothing_writes(*candidate); !unwritten.empty()) {
        outcome.error = "automation definition refused: " + unwritten;
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }

    // Stage the service context on the unpublished candidate: a tree that
    // remaps a port onto the context key builds fine but makes this throw,
    // and that must fail the load like any other bad definition (#281).
    try {
        populate_blackboard(*candidate);
    } catch (const std::exception &e) {
        outcome.error = std::string("failed to initialise automation definition blackboard: ") + e.what();
        LOG_ERROR("[BTRuntime] " << outcome.error);
        return outcome;  // previous active definition preserved
    }

    AutomationVersion version;
    version.engine_kind = "behavior_tree";
    version.id = file_basename(path);
    version.digest = sha256_hex(bytes);
    version.digest_scope = "top_level_file";

    // --- Atomic swap: take the lock only to publish the new active definition. ---
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        main_tree_id_ = candidate->subtrees.front()->tree_ID;
        registered_is_active_ = true;
        tree_ = std::move(candidate);
        tree_path_ = path;
        loaded_def_bytes_ = std::move(bytes);
        version_ = version;
        tree_loaded_ = true;

        // A new definition starts a new run: a failure of the previous one
        // must not outlive it (#378).
        std::lock_guard<std::mutex> health_lock(health_mutex_);
        reset_run_status_locked();
        tick_lateness_.reset();
    }

    outcome.ok = true;
    outcome.version = version;
    LOG_INFO("[BTRuntime] Loaded automation definition: " << path << " (digest " << version.digest.substr(0, 12)
                                                          << "…)");
    return outcome;
}

bool BTRuntime::load_tree(const std::string &path) { return load(AutomationDefinitionRef{path}).ok; }

std::shared_ptr<BT::Tree> BTRuntime::fresh_tree(std::shared_ptr<BT::Tree> &replaces, std::string &error) {
    std::string main_tree_id;
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        replaces = tree_;
        if (!registered_is_active_) {
            error = "the factory's registered trees are those of a refused load, not the active definition";
            return nullptr;
        }
        main_tree_id = main_tree_id_;
    }
    // Instantiated from the trees the active definition registered when it was
    // loaded and checked: no file, include or not, is read again, and nothing
    // is parsed or kept.
    try {
        auto tree = std::make_shared<BT::Tree>(factory_->createTree(main_tree_id));
        populate_blackboard(*tree);
        return tree;
    } catch (const std::exception &e) {
        error = e.what();
        return nullptr;
    }
}

bool BTRuntime::start(int tick_rate_hz) {
    if (running_) {
        LOG_ERROR("[BTRuntime] Already running");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        if (!tree_loaded_) {
            LOG_ERROR("[BTRuntime] No BT loaded, call load() first");
            return false;
        }
    }

    if (tick_rate_hz <= 0 || tick_rate_hz > 1000) {
        LOG_ERROR("[BTRuntime] Invalid tick rate: " << tick_rate_hz << " (must be 1-1000 Hz)");
        return false;
    }

    tick_rate_hz_ = tick_rate_hz;
    {
        std::lock_guard<std::mutex> lock(health_mutex_);
        tick_lateness_.configure(std::chrono::milliseconds(1000 / tick_rate_hz));
    }
    running_ = true;

    tick_thread_ = std::make_unique<std::thread>(&BTRuntime::tick_loop, this);

    LOG_INFO("[BTRuntime] Started tick loop at " << tick_rate_hz << " Hz");
    return true;
}

bool BTRuntime::start(std::string &error) {
    if (!start(tick_rate_hz_)) {
        error = "automation engine failed to start (already running, no definition loaded, or invalid tick rate)";
        return false;
    }
    return true;
}

void BTRuntime::stop() { stop_impl(); }

void BTRuntime::stop_impl() {
    if (!running_) {
        return;
    }

    LOG_INFO("[BTRuntime] Stopping tick loop...");
    running_ = false;

    if (tick_thread_ && tick_thread_->joinable()) {
        tick_thread_->join();
    }
    tick_thread_.reset();

    LOG_INFO("[BTRuntime] Tick loop stopped");
}

bool BTRuntime::is_running() const { return running_; }

BT::NodeStatus BTRuntime::tick() {
    // Grab the active tree under the lock so a concurrent load() swap can't free
    // it mid-tick (the shared_ptr keeps our copy alive). Parsing/swap happen
    // elsewhere; here we only copy the handle.
    std::shared_ptr<BT::Tree> tree;
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        tree = tree_;
    }

    if (!tree) {
        LOG_ERROR("[BTRuntime] Cannot tick, no tree loaded");
        return BT::NodeStatus::FAILURE;
    }

    populate_blackboard(*tree);
    try {
        return tree->tickOnce();
    } catch (...) {
        // A throwing tick leaves non-reactive control nodes parked on the
        // child that threw, so the next tick would resume there and rethrow
        // even once the cause has cleared. Halt so it starts from the root
        // (#387).
        tree->haltTree();
        throw;
    }
}

void BTRuntime::tick_loop() {
    using namespace std::chrono;

    const auto tick_period = milliseconds(1000 / tick_rate_hz_);
    auto next_tick = steady_clock::now() + tick_period;

    LOG_INFO("[BTRuntime] Tick loop started (period: " << tick_period.count() << "ms)");
    tick_thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
    if (progress_ != nullptr) {
        progress_->watch_this_thread();
    }

    // Which entry to AUTO the current run belongs to, so the loop starts a new
    // run for each (#378), also when the mode left AUTO and came back between
    // two looks at it, or while a tick exception was being handled (#752).
    std::uint64_t run = 0;
    std::uint64_t lateness_run = 0;  // the same for tick_lateness_, whose run starts sooner

    const auto end_lateness_run = [this] {
        std::lock_guard<std::mutex> lock(health_mutex_);
        tick_lateness_.end_run();
    };

    while (running_) {
        if (progress_ != nullptr) {
            progress_->turned();  // whether or not it ticks (#987)
        }

        // Check if we're in AUTO mode
        if (mode_manager_.current_mode() != RuntimeMode::AUTO) {
            // Not in AUTO mode, skip tick
            end_lateness_run();
            std::this_thread::sleep_until(next_tick);
            next_tick += tick_period;
            continue;
        }

        // The run's ticks are owed from here, before any the next check passes over.
        if (const auto entry = mode_manager_.auto_entries(); entry != lateness_run) {
            std::lock_guard<std::mutex> lock(health_mutex_);
            tick_lateness_.begin_run(next_tick - tick_period);
            lateness_run = entry;
        }

        // A transition out of AUTO has begun and the router will refuse this
        // run's calls (#762). Wait it out: if it is vetoed, this is still the
        // same run, and the ticks passed over here were missed (#1106).
        if (mode_manager_.is_leaving_auto()) {
            std::this_thread::sleep_until(next_tick);
            next_tick += tick_period;
            continue;
        }

        if (const auto entry = mode_manager_.auto_entries(); entry != run) {
            // Entering AUTO starts a new run from a tree built afresh from the
            // loaded definition (#811): no node is RUNNING, timers and RunOnce
            // start over, change gates emit on their first tick, and entries
            // the last run wrote to the blackboard are gone. The old tree is
            // halted, so a node that was RUNNING when AUTO was left ends.
            std::shared_ptr<BT::Tree> previous;
            std::string error;
            if (auto fresh = fresh_tree(previous, error)) {
                // A load() since fresh_tree() read the definition published a
                // tree that has never been ticked: keep that one.
                std::lock_guard<std::mutex> lock(def_mutex_);
                if (tree_ == previous) {
                    tree_ = std::move(fresh);
                }
            } else {
                LOG_ERROR("[BTRuntime] Could not rebuild the tree for a new AUTO run (" << error
                                                                                        << "); halting the last one");
            }
            if (previous) {
                previous->haltTree();
            }
            // A failure of the previous run no longer describes this one.
            std::lock_guard<std::mutex> lock(health_mutex_);
            reset_run_status_locked();
            run = entry;
        }

        // Under on_terminal: stop, a run whose root returned SUCCESS or FAILURE
        // has ended: tick nothing, so the tree issues no more calls (#596).
        bool run_ended = false;
        {
            std::lock_guard<std::mutex> lock(health_mutex_);
            run_ended = run_ended_;
        }
        if (run_ended) {
            std::this_thread::sleep_until(next_tick);
            next_tick += tick_period;
            continue;
        }

        // Execute single BT tick
        BT::NodeStatus status = BT::NodeStatus::IDLE;
        // Whether AUTO still lasts, so the ticks this one held up were owed.
        const auto run_goes_on = [&] {
            return mode_manager_.current_mode() == RuntimeMode::AUTO && mode_manager_.auto_entries() == run;
        };
        try {
            tick_saw_automation_stopped_.store(false);
            {
                // next_tick is already the time after this one: this tick's own
                // nominal time is a period before it.
                const auto now = steady_clock::now();
                std::lock_guard<std::mutex> lock(health_mutex_);
                tick_lateness_.started(next_tick - tick_period, now);
            }
            status = tick();

            // Update health tracking
            bool status_changed = false;
            const bool goes_on = run_goes_on();
            {
                std::lock_guard<std::mutex> lock(health_mutex_);
                if (goes_on) {
                    tick_lateness_.returned(steady_clock::now());
                }
                last_tick_ms_ = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
                status_changed = status != last_tick_status_;
                last_tick_status_ = status;
                // A tick cut short because AUTO is ending says nothing about the
                // run. If the transition is vetoed the tree runs again from its
                // root (#762).
                if ((status == BT::NodeStatus::SUCCESS || status == BT::NodeStatus::FAILURE) &&
                    stop_on_terminal_.load(std::memory_order_acquire) && !tick_saw_automation_stopped_.load()) {
                    run_ended_ = true;
                    tick_lateness_.end_run();
                }
                total_ticks_++;

                // Track progress: SUCCESS or RUNNING = making progress
                // FAILURE for multiple ticks = stalled
                if (status == BT::NodeStatus::SUCCESS || status == BT::NodeStatus::RUNNING) {
                    ticks_since_progress_ = 0;
                } else if (status == BT::NodeStatus::FAILURE) {
                    // An ordinary BT FAILURE is NOT an automation fault — it is
                    // unsuccessful execution and surfaces through execution_status
                    // (the >N-tick stall heuristic -> blocked/failed), never as a
                    // fault event.
                    ticks_since_progress_++;
                }
            }

            // Log a terminal result once per change, not once per tick: a
            // control-loop tree under repeat returns SUCCESS every tick (#596).
            if (status_changed && status == BT::NodeStatus::SUCCESS) {
                LOG_INFO("[BTRuntime] BT completed successfully");
            } else if (status_changed && status == BT::NodeStatus::FAILURE) {
                LOG_WARN("[BTRuntime] BT failed");
            }
            // RUNNING status is normal, don't log
        } catch (const std::exception &e) {
            LOG_ERROR("[BTRuntime] Error during tick: " << e.what());

            const int64_t fault_ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            const bool goes_on = run_goes_on();
            {
                // Update error tracking
                std::lock_guard<std::mutex> lock(health_mutex_);
                last_error_ = e.what();
                error_count_++;
                last_tick_status_ = BT::NodeStatus::FAILURE;
                // The FAULT below ends the run, and its hooks run on this thread.
                if (goes_on) {
                    tick_lateness_.returned(steady_clock::now());
                }
                tick_lateness_.end_run();
            }

            // A tick exception IS an engine fault. Emit the canonical neutral
            // fault event (the SSE serializer renders the `automation_fault` frame),
            // and notify the decoupled fault sink so it can be journaled durably
            // off this tick thread (the sink never blocks/fsyncs here).
            if (event_emitter_) {
                events::AutomationFaultEvent fault_event{next_event_id_.fetch_add(1), "tick", e.what(), fault_ms};
                event_emitter_->emit(fault_event);
            }
            if (fault_sink_) {
                fault_sink_("tick", e.what(), fault_ms);
            }

            // Halt autonomous actuation (#279). Emitting an event is observation,
            // not intervention: without this the loop simply ticks again, the
            // runtime stays in AUTO, and outputs stay at whatever the tree last
            // commanded. Nothing else catches it -- the firmware command watchdog
            // is a BUS-liveness watchdog, and the state poller (a separate thread,
            // unaffected by this exception) keeps it fed, so it never trips.
            //
            // Any -> FAULT is always a valid transition and cannot be vetoed, so
            // this both stops further ticking (the AUTO gate at the top of the
            // loop) and fires the declared *->FAULT hooks that drive outputs to
            // their safe state. Called outside health_mutex_, and set_mode
            // releases its own lock before dispatching callbacks.
            const auto mode_before = mode_manager_.current_mode();
            std::string mode_error;
            const bool set_ok = mode_manager_.set_mode(RuntimeMode::FAULT, mode_error);
            const auto mode_after = mode_manager_.current_mode();

            // A FAULT request always ends in FAULT: a before-hook can neither veto
            // it nor abort it by throwing, and an ordinary transition cannot
            // commit during it (#528, #763). So AUTO here is the operator's next
            // run, entered FAULT -> MANUAL -> AUTO since.
            if (!set_ok) {
                LOG_ERROR(
                    "[BTRuntime] FAULT refused after a tick exception; autonomous actuation may still be running: "
                    << mode_error);
            } else if (mode_after == RuntimeMode::AUTO) {
                LOG_WARN("[BTRuntime] AUTO was entered again while a tick exception was handled; starting a new run.");
            } else if (mode_before == RuntimeMode::FAULT) {
                // set_mode() no-ops when already in the target mode, so no hooks
                // ran here, but the request still refuses a recovery from FAULT
                // that is under way (#774).
                LOG_WARN("[BTRuntime] Tick exception while already in FAULT; autonomous actuation already halted.");
            } else {
                LOG_ERROR("[BTRuntime] Halted autonomous actuation after a tick exception; mode is now "
                          << mode_to_string(mode_after) << ".");
            }
        }

        // Sleep until next tick
        std::this_thread::sleep_until(next_tick);
        next_tick += tick_period;
    }

    end_lateness_run();
    if (progress_ != nullptr) {
        progress_->unwatch();
    }
    tick_thread_id_.store(std::thread::id{}, std::memory_order_release);
    LOG_INFO("[BTRuntime] Tick loop exiting");
}

void BTRuntime::reset_run_status_locked() {
    last_tick_status_ = BT::NodeStatus::IDLE;
    run_ended_ = false;
    error_count_ = 0;
    ticks_since_progress_ = 0;
    last_error_.clear();
    call_failures_.clear();
    node_failures_.clear();
}

void BTRuntime::populate_blackboard(BT::Tree &tree) {
    // The top of the blackboard parent chain, which is where the nodes read
    // the context (read_service_context): a node in a SubTree reaches it
    // through its parent chain (#807).
    auto *blackboard = tree.rootBlackboard() ? tree.rootBlackboard()->rootBlackboard() : nullptr;
    if (blackboard == nullptr) {
        LOG_ERROR("[BTRuntime] Cannot populate blackboard, root blackboard is null");
        return;
    }

    BTServiceContext services;
    services.state_cache = &state_cache_;
    services.call_router = &call_router_;
    services.tick_started = call_router_.stop_mark();
    services.provider_registry = &provider_registry_;
    services.parameter_manager = parameter_manager_;
    services.on_call_result = [this](const DeviceCallOutcome &outcome) { return record_call_result(outcome); };
    services.on_automation_stopped = [this] { tick_saw_automation_stopped_.store(true); };
    blackboard->set(kBTServiceContextKey, services);
}

BTRuntime::ConfigCheck BTRuntime::check_against_config(const std::vector<std::string> &provider_ids) const {
    ConfigCheck check;
    std::shared_ptr<BT::Tree> tree;
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        tree = tree_;
    }
    if (!tree) {
        return check;
    }
    // The parameter types each node reads (GetParameter takes double or int64).
    const auto reads = [](const std::string &node_kind, ParameterType type) {
        if (node_kind == "GetParameter") {
            return type == ParameterType::DOUBLE || type == ParameterType::INT64;
        }
        if (node_kind == "GetParameterBool") {
            return type == ParameterType::BOOL;
        }
        return type == ParameterType::INT64;  // GetParameterInt64
    };
    const auto type_name = [](ParameterType type) {
        switch (type) {
            case ParameterType::DOUBLE:
                return "double";
            case ParameterType::INT64:
                return "int64";
            case ParameterType::BOOL:
                return "bool";
            case ParameterType::STRING:
                return "string";
        }
        return "unknown";
    };
    for (const auto &subtree : tree->subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;  // the public, const config()
            const auto &ports = visited.config().input_ports;
            const std::string kind = node->registrationName();
            if (kind == "GetParameter" || kind == "GetParameterBool" || kind == "GetParameterInt64") {
                const auto port = ports.find("param");
                if (port == ports.end()) {
                    continue;
                }
                if (BT::TreeNode::isBlackboardPointer(port->second)) {
                    ++check.unchecked_ports;
                    continue;
                }
                const std::optional<ParameterDef> def =
                    parameter_manager_ != nullptr ? parameter_manager_->get_definition(port->second) : std::nullopt;
                if (!def) {
                    check.refusals.push_back(
                        std::format("node '{}' ({}) reads parameter '{}', which automation.parameters does not declare",
                                    node->fullPath(), kind, port->second));
                } else if (!reads(kind, def->type)) {
                    check.refusals.push_back(
                        std::format("node '{}' ({}) reads parameter '{}', declared {}, which {} "
                                    "does not read",
                                    node->fullPath(), kind, port->second, type_name(def->type), kind));
                }
            } else if (kind == "CallDevice" || kind == "ReadSignal" || kind == "CheckQuality") {
                const auto port = ports.find("device_handle");
                if (port == ports.end()) {
                    continue;
                }
                if (BT::TreeNode::isBlackboardPointer(port->second)) {
                    ++check.unchecked_ports;
                    continue;
                }
                const auto slash = port->second.find('/');
                if (slash == std::string::npos || slash == 0 || slash + 1 == port->second.size()) {
                    check.refusals.push_back(
                        std::format("node '{}' ({}) has device_handle '{}', which is not provider_id/device_id",
                                    node->fullPath(), kind, port->second));
                    continue;
                }
                const std::string provider = port->second.substr(0, slash);
                if (std::find(provider_ids.begin(), provider_ids.end(), provider) == provider_ids.end()) {
                    check.refusals.push_back(
                        std::format("node '{}' ({}) device_handle '{}' names no provider in providers[]",
                                    node->fullPath(), kind, port->second));
                }
            }
        }
    }
    return check;
}

std::vector<DeclaredUse> BTRuntime::declared_uses() const {
    std::vector<DeclaredUse> uses;
    std::shared_ptr<BT::Tree> tree;
    {
        std::lock_guard<std::mutex> lock(def_mutex_);
        tree = tree_;
    }
    if (!tree) {
        return uses;
    }
    for (const auto &subtree : tree->subtrees) {
        for (const auto &node : subtree->nodes) {
            const BT::TreeNode &visited = *node;  // the public, const config()
            const auto &ports = visited.config().input_ports;
            const std::string &kind = visited.registrationName();
            const bool call = kind == "CallDevice";
            if (!call && kind != "ReadSignal" && kind != "CheckQuality") {
                continue;
            }
            const auto literal = [&ports](const std::string &name) -> std::optional<std::string> {
                const auto port = ports.find(name);
                if (port == ports.end() || BT::TreeNode::getRemappedKey(name, port->second)) {
                    return std::nullopt;
                }
                return port->second;
            };
            DeclaredUse use;
            use.kind = call ? DeclaredUse::Kind::Call : DeclaredUse::Kind::Signal;
            use.where = std::format("node '{}' ({})", visited.fullPath(), kind);
            use.device_handle = literal("device_handle");
            const char *name_port = call ? "function_name" : "signal_id";
            use.name = literal(name_port);
            use.device_left_out = !ports.contains("device_handle");
            use.name_left_out = !ports.contains(name_port);
            if (call) {
                // Left out, args means no arguments.
                const auto text = ports.contains("args") ? literal("args") : std::string();
                if (text) {
                    std::map<std::string, values::Value> args;
                    if (!means_no_call_args(*text)) {
                        use.args_error = parse_call_args(*text, args);
                    }
                    if (use.args_error.empty()) {
                        use.args = std::move(args);
                    }
                }
            }
            uses.push_back(std::move(use));
        }
    }
    return uses;
}

AutomationHealth BTRuntime::get_health() const {
    // Lock order: def_mutex_ then health_mutex_ (consistent everywhere both held).
    std::lock_guard<std::mutex> def_lock(def_mutex_);
    std::lock_guard<std::mutex> health_lock(health_mutex_);

    AutomationHealth health;
    health.last_tick_ms = last_tick_ms_;
    health.ticks_since_progress = ticks_since_progress_;
    health.total_ticks = total_ticks_;
    health.last_error = last_error_;
    health.error_count = error_count_;
    health.current_tree = tree_path_;

    // Determine BT status
    if (!tree_loaded_ || !running_) {
        health.bt_status = BTStatus::BT_IDLE;
    } else if (error_count_ > 0 && last_tick_status_ == BT::NodeStatus::FAILURE) {
        health.bt_status = BTStatus::BT_ERROR;
    } else if (ticks_since_progress_ > 10) {
        // If FAILURE for more than 10 ticks (1 second at 10 Hz), consider stalled
        health.bt_status = BTStatus::BT_STALLED;
    } else {
        health.bt_status = BTStatus::BT_RUNNING;
    }

    return health;
}

AutomationStatusView BTRuntime::status() const {
    // Read before taking our locks so ModeManager's lock never nests inside them.
    const bool in_auto = mode_manager_.current_mode() == RuntimeMode::AUTO;

    // One coherent snapshot. Lock order: def_mutex_ then health_mutex_.
    std::unique_lock<std::mutex> def_lock(def_mutex_);
    std::unique_lock<std::mutex> health_lock(health_mutex_);

    AutomationStatusView view;
    view.version = version_;
    view.last_evaluation_at_epoch_ms = last_tick_ms_;
    view.last_error = last_error_;

    // Neutral mapping of the BT status. error_count_ counts tick exceptions
    // only, repeated call failures among them (#678); a tree's own FAILURE is
    // no fault.
    const bool loaded_and_running = tree_loaded_ && running_;
    if (loaded_and_running && error_count_ > 0 && last_tick_status_ == BT::NodeStatus::FAILURE) {
        view.status = AutomationStatus::Failed;
        view.engine_fault = true;
    } else if (loaded_and_running && in_auto && run_ended_) {
        // Under on_terminal: stop the run has ended on its root's result (#596).
        view.status =
            last_tick_status_ == BT::NodeStatus::SUCCESS ? AutomationStatus::Completed : AutomationStatus::Failed;
    } else if (!loaded_and_running || !in_auto) {
        // Outside AUTO the tick thread stays alive but skips every tick, so the
        // tree is loaded and not advancing (#270). A failure above still wins.
        view.status = AutomationStatus::Idle;
    } else if (ticks_since_progress_ > 10) {
        view.status = AutomationStatus::Blocked;
    } else {
        view.status = AutomationStatus::Running;
    }

    // engine_diagnostics is UNSTABLE / non-contractual.
    view.engine_diagnostics = {{"ticks_since_progress", ticks_since_progress_},
                               {"total_ticks", total_ticks_},
                               {"error_count", error_count_},
                               {"stall_suspected", ticks_since_progress_ > 10}};
    view.call_failures = call_failures_;
    auto lateness = tick_lateness_.snapshot(std::chrono::steady_clock::now());
    health_lock.unlock();
    def_lock.unlock();

    // Sorts the window, so not under the lock each tick takes to start.
    if (lateness) {
        view.tick_lateness = TickLateness::summarize(std::move(*lateness));
    }
    return view;
}

std::optional<DefinitionArtifact> BTRuntime::definition() const {
    std::lock_guard<std::mutex> lock(def_mutex_);
    if (!tree_loaded_) {
        return std::nullopt;
    }
    DefinitionArtifact artifact;
    artifact.media_type = "application/xml";
    artifact.digest = version_.digest;
    artifact.bytes = loaded_def_bytes_;
    return artifact;
}

}  // namespace automation
}  // namespace anolis

#include "runs/run_journal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <fstream>
#include <map>
#include <random>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "anolis_build_config.hpp"
#include "build_info.hpp"
#include "logging/logger.hpp"

namespace anolis {
namespace runs {

namespace {

uint64_t now_epoch_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Crockford base32 for a compact, time-sortable, collision-safe id (ULID-style:
// 48-bit ms timestamp + 80 bits of entropy).
std::string make_ulid(uint64_t ts_ms, uint64_t counter) {
    static const char* kEnc = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    static thread_local std::mt19937_64 rng(std::random_device{}());
    std::array<uint8_t, 16> bytes{};
    // 48-bit timestamp (big-endian) in the first 6 bytes.
    for (int i = 5; i >= 0; --i) {
        bytes[static_cast<size_t>(i)] = static_cast<uint8_t>(ts_ms & 0xFF);
        ts_ms >>= 8;
    }
    // 80 bits of entropy, mixed with a per-ms counter so ids minted in the same
    // millisecond never collide.
    uint64_t r1 = rng() ^ (counter * 0x9E3779B97F4A7C15ULL);
    uint64_t r2 = rng();
    for (int i = 0; i < 5; ++i) {
        bytes[6 + static_cast<size_t>(i)] = static_cast<uint8_t>((r1 >> (i * 8)) & 0xFF);
    }
    for (int i = 0; i < 5; ++i) {
        bytes[11 + static_cast<size_t>(i)] = static_cast<uint8_t>((r2 >> (i * 8)) & 0xFF);
    }
    // Encode 16 bytes (128 bits) as 26 base32 chars (130 bits, top 2 padding).
    std::string out(26, '0');
    uint32_t bit_buffer = 0;
    int bits = 0;
    size_t oi = 0;
    for (uint8_t b : bytes) {
        bit_buffer = (bit_buffer << 8) | b;
        bits += 8;
        while (bits >= 5 && oi < out.size()) {
            bits -= 5;
            out[oi++] = kEnc[(bit_buffer >> bits) & 0x1F];
        }
    }
    if (bits > 0 && oi < out.size()) {
        out[oi++] = kEnc[(bit_buffer << (5 - bits)) & 0x1F];
    }
    return out;
}

// True when the file exists, is not empty, and its last byte is not a newline:
// a record cut off mid-write by a killed process (#639). An append must then
// start a new line, or it lands on the torn one and both fail to parse. The
// torn bytes stay, as one malformed line that recovery skips with a warning.
bool ends_without_newline(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.good()) {
        return false;
    }
    const auto size = static_cast<std::streamoff>(in.tellg());
    if (size <= 0) {
        return false;
    }
    in.seekg(size - 1);
    char last = '\n';
    in.get(last);
    return last != '\n';
}

// Flush a file's (or, on POSIX, a directory's) contents to storage, as
// LatchStore's sync_path does.
bool platform_sync(const std::filesystem::path& path, bool directory) {
#ifdef _WIN32
    // Windows cannot open a directory this way; NTFS journals its metadata.
    if (directory) {
        return true;
    }
    int fd = -1;
    if (_wsopen_s(&fd, path.c_str(), _O_RDWR | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0 || fd < 0) {
        return false;
    }
    const bool ok = _commit(fd) == 0;
    _close(fd);
    return ok;
#else
    const int fd = ::open(path.c_str(), (directory ? O_RDONLY | O_DIRECTORY : O_RDWR) | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#endif
}

std::vector<std::string> to_str_vec(const nlohmann::json& arr) {
    std::vector<std::string> out;
    if (arr.is_array()) {
        for (const auto& v : arr) {
            if (v.is_string()) out.push_back(v.get<std::string>());
        }
    }
    return out;
}

// One journal line. Run records and events carry strings from clients and from
// automation faults (an exception's what(), which can hold any bytes). A strict
// dump() throws on a byte sequence that is not valid UTF-8, and on the writer
// thread nothing would catch it (#594); invalid sequences become U+FFFD.
std::string json_line(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace

const char* to_string(RunState state) {
    switch (state) {
        case RunState::Open:
            return "open";
        case RunState::Closed:
            return "closed";
    }
    return "open";
}

const char* to_string(CloseReason reason) {
    switch (reason) {
        case CloseReason::OperatorStop:
            return "operator_stop";
        case CloseReason::Completed:
            return "completed";
        case CloseReason::Failed:
            return "failed";
        case CloseReason::Superseded:
            return "superseded";
        case CloseReason::Abandoned:
            return "abandoned";
    }
    return "operator_stop";
}

std::optional<CloseReason> close_reason_from_string(const std::string& s) {
    if (s == "operator_stop") return CloseReason::OperatorStop;
    if (s == "completed") return CloseReason::Completed;
    if (s == "failed") return CloseReason::Failed;
    if (s == "superseded") return CloseReason::Superseded;
    if (s == "abandoned") return CloseReason::Abandoned;
    return std::nullopt;
}

const char* to_string(RunEventCategory category) {
    switch (category) {
        case RunEventCategory::RunOpened:
            return "run_opened";
        case RunEventCategory::RunClosed:
            return "run_closed";
        case RunEventCategory::ModeChange:
            return "mode_change";
        case RunEventCategory::ParameterChange:
            return "parameter_change";
        case RunEventCategory::AutomationFault:
            return "automation_fault";
        case RunEventCategory::Annotation:
            return "annotation";
    }
    return "annotation";
}

std::optional<RunEventCategory> run_event_category_from_string(const std::string& s) {
    if (s == "run_opened") return RunEventCategory::RunOpened;
    if (s == "run_closed") return RunEventCategory::RunClosed;
    if (s == "mode_change") return RunEventCategory::ModeChange;
    if (s == "parameter_change") return RunEventCategory::ParameterChange;
    if (s == "automation_fault") return RunEventCategory::AutomationFault;
    if (s == "annotation") return RunEventCategory::Annotation;
    return std::nullopt;
}

nlohmann::json to_json(const TagScope& scope) {
    return {{"provider_ids", scope.provider_ids}, {"device_ids", scope.device_ids}, {"signal_ids", scope.signal_ids}};
}

nlohmann::json to_json(const RunEvent& event) {
    return {{"schema_version", event.schema_version},
            {"run_id", event.run_id},
            {"sequence", event.sequence},
            {"category", to_string(event.category)},
            {"type", event.type},
            {"occurred_at_epoch_ms", event.occurred_at_epoch_ms},
            {"recorded_at_epoch_ms", event.recorded_at_epoch_ms},
            {"payload", event.payload}};
}

std::optional<RunEvent> run_event_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("run_id") || !j["run_id"].is_string()) {
        return std::nullopt;
    }
    auto category = run_event_category_from_string(j.value("category", std::string("annotation")));
    if (!category) return std::nullopt;
    RunEvent event;
    event.schema_version = j.value("schema_version", 1U);
    event.run_id = j["run_id"].get<std::string>();
    event.sequence = j.value("sequence", 0ULL);
    event.category = *category;
    event.type = j.value("type", std::string());
    event.occurred_at_epoch_ms = j.value("occurred_at_epoch_ms", 0ULL);
    event.recorded_at_epoch_ms = j.value("recorded_at_epoch_ms", 0ULL);
    if (j.contains("payload") && j["payload"].is_object()) event.payload = j["payload"];
    return event;
}

nlohmann::json to_json(const Run& run) {
    nlohmann::json j = {{"schema_version", run.schema_version},
                        {"run_id", run.run_id},
                        {"state", to_string(run.state)},
                        {"started_at_epoch_ms", run.started_at_epoch_ms},
                        {"runtime_version", run.runtime_version},
                        {"polling_interval_ms", run.polling_interval_ms},
                        {"params", run.params},
                        {"tag_scope", to_json(run.tag_scope)}};
    j["build"] = run.build.has_value() ? anolis::to_json(*run.build) : nlohmann::json();
    j["label"] = run.label.has_value() ? nlohmann::json(*run.label) : nlohmann::json();
    // DEPRECATED(remove-in: 0.21.0): read `label`. Kept for anolis-telemetry-export
    // 0.2.0 and earlier, which read only this name (anolishq/.github#205).
    j["experiment_label"] = j["label"];
    j["close_reason"] = run.close_reason.has_value() ? nlohmann::json(to_string(*run.close_reason)) : nlohmann::json();
    j["ended_at_epoch_ms"] =
        run.ended_at_epoch_ms.has_value() ? nlohmann::json(*run.ended_at_epoch_ms) : nlohmann::json();
    if (run.automation_version.has_value()) {
        const auto& v = *run.automation_version;
        j["automation_version"] = {
            {"engine_kind", v.engine_kind}, {"id", v.id}, {"digest", v.digest}, {"digest_scope", v.digest_scope}};
    } else {
        j["automation_version"] = nlohmann::json();
    }
    return j;
}

bool nested_deeper_than(const nlohmann::json& value, size_t levels) {
    std::vector<const nlohmann::json*> level;
    if (value.is_structured()) level.push_back(&value);
    for (size_t depth = 0; !level.empty(); ++depth) {
        if (depth == levels) return true;
        std::vector<const nlohmann::json*> next;
        for (const auto* outer : level) {
            for (const auto& inner : *outer) {
                if (inner.is_structured()) next.push_back(&inner);
            }
        }
        level = std::move(next);
    }
    return false;
}

bool label_from_open_request(const nlohmann::json& body, std::optional<std::string>& label, std::string& error) {
    const auto text = [&](const char* key) -> std::optional<std::string> {
        if (body.contains(key) && body[key].is_string()) return body[key].get<std::string>();
        return std::nullopt;
    };
    if (body.contains("experiment_label")) {
        error = "experiment_label is no longer accepted; send label";
        return false;
    }
    label = text("label");
    return true;
}

std::optional<Run> run_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("run_id") || !j["run_id"].is_string()) {
        return std::nullopt;
    }
    Run run;
    run.schema_version = j.value("schema_version", 1U);
    run.run_id = j["run_id"].get<std::string>();
    run.state = (j.value("state", std::string("open")) == "closed") ? RunState::Closed : RunState::Open;
    run.started_at_epoch_ms = j.value("started_at_epoch_ms", 0ULL);
    run.runtime_version = j.value("runtime_version", std::string());
    // A build that is not whole is read as none, not as a run that cannot be read.
    if (j.contains("build") && j["build"].is_object()) {
        const auto& b = j["build"];
        const auto text = [&b](const char* key) {
            return b.contains(key) && b[key].is_string() && !b[key].get<std::string>().empty();
        };
        if (text("version") && text("git_sha") && text("build_id") && b.contains("dirty") && b["dirty"].is_boolean()) {
            run.build = BuildInfo{b["version"].get<std::string>(), b["git_sha"].get<std::string>(),
                                  b["build_id"].get<std::string>(), b["dirty"].get<bool>()};
        }
    }
    run.polling_interval_ms = j.value("polling_interval_ms", 0);
    if (j.contains("params") && j["params"].is_object()) run.params = j["params"];
    // A record from before #696 has only experiment_label. Run records stay on
    // disk, so this reader stays until they can be migrated.
    if (j.contains("label") && j["label"].is_string())
        run.label = j["label"].get<std::string>();
    else if (j.contains("experiment_label") && j["experiment_label"].is_string())
        run.label = j["experiment_label"].get<std::string>();
    if (j.contains("close_reason") && j["close_reason"].is_string())
        run.close_reason = close_reason_from_string(j["close_reason"].get<std::string>());
    if (j.contains("ended_at_epoch_ms") && j["ended_at_epoch_ms"].is_number_unsigned())
        run.ended_at_epoch_ms = j["ended_at_epoch_ms"].get<uint64_t>();
    if (j.contains("tag_scope") && j["tag_scope"].is_object()) {
        run.tag_scope.provider_ids = to_str_vec(j["tag_scope"].value("provider_ids", nlohmann::json::array()));
        run.tag_scope.device_ids = to_str_vec(j["tag_scope"].value("device_ids", nlohmann::json::array()));
        run.tag_scope.signal_ids = to_str_vec(j["tag_scope"].value("signal_ids", nlohmann::json::array()));
    }
    if (j.contains("automation_version") && j["automation_version"].is_object()) {
        const auto& v = j["automation_version"];
        AutomationVersionRecord rec;
        rec.engine_kind = v.value("engine_kind", std::string());
        rec.id = v.value("id", std::string());
        rec.digest = v.value("digest", std::string());
        rec.digest_scope = v.value("digest_scope", std::string());
        run.automation_version = rec;
    }
    return run;
}

RunJournal::RunJournal(std::filesystem::path data_dir, std::string runtime_name, int polling_interval_ms, SyncFn sync)
    : data_dir_(std::move(data_dir)),
      runtime_name_(std::move(runtime_name)),
      polling_interval_ms_(polling_interval_ms),
      sync_(std::move(sync)) {
    index_path_ = data_dir_ / "runs" / "index.jsonl";
    if (!sync_) {
        sync_ = platform_sync;
    }
}

RunJournal::~RunJournal() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        writer_stop_ = true;
    }
    queue_cv_.notify_all();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
}

bool RunJournal::initialize(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code ec;
    std::filesystem::create_directories(index_path_.parent_path(), ec);
    if (ec) {
        error = "failed to create run data dir " + index_path_.parent_path().string() + ": " + ec.message();
        return false;
    }

    // Rebuild the in-memory index from the log; later records supersede earlier.
    std::ifstream in(index_path_);
    if (in.good()) {
        std::string line;
        size_t skipped = 0;
        std::map<std::string, size_t> too_deep;  // run id -> its records skipped
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            std::optional<Run> run;
            try {
                const auto record = nlohmann::json::parse(line);
                if (nested_deeper_than(record, kMaxRecordNesting)) {
                    ++too_deep[record.value("run_id", std::string("?"))];
                    continue;
                }
                run = run_from_json(record);
            } catch (const std::exception&) {
                run = std::nullopt;  // torn or malformed line: skip
            }
            if (!run) {
                ++skipped;
                continue;
            }
            if (runs_.find(run->run_id) == runs_.end()) {
                order_.push_back(run->run_id);
            }
            runs_[run->run_id] = *run;
        }
        if (skipped > 0) {
            LOG_WARN("[RunJournal] Skipped " << skipped << " malformed run-log line(s) during recovery");
        }
        for (const auto& [id, count] : too_deep) {
            LOG_WARN("[RunJournal] Skipped " << count << " record(s) of run " << id << ", nested deeper than "
                                             << kMaxNesting << " levels. They stay in " << index_path_.string());
        }
    }

    // Recover: close any run left open by a prior process as abandoned.
    open_run_id_.reset();
    for (const auto& id : order_) {
        Run& run = runs_[id];
        if (run.state == RunState::Open) {
            run.state = RunState::Closed;
            run.close_reason = CloseReason::Abandoned;
            run.ended_at_epoch_ms = now_epoch_ms();
            std::string werr;
            if (!append_record(run, werr)) {
                error = "failed to persist abandoned-run recovery: " + werr;
                return false;
            }
            // A recovery marker closes the event stream too (sequence restored from
            // the existing per-run events file by append_event_locked).
            auto ev = append_event_locked(id, RunEventCategory::RunClosed, "abandoned",
                                          nlohmann::json{{"recovery", true}}, *run.ended_at_epoch_ms);
            if (!ev.ok) {
                LOG_WARN("[RunJournal] Failed to record abandoned run_closed event: " << ev.error);
            }
            next_seq_.erase(id);
            LOG_INFO("[RunJournal] Recovered open run " << id << " as abandoned");
        }
    }

    // Start the background fault writer (idempotent: initialize runs once).
    if (!writer_thread_.joinable()) {
        writer_stop_ = false;
        writer_thread_ = std::thread([this] { writer_loop(); });
    }

    LOG_INFO("[RunJournal] Initialized (" << runs_.size() << " run(s) known) at " << index_path_.string());
    return true;
}

std::string RunJournal::mint_run_id() { return runtime_name_ + "-" + make_ulid(now_epoch_ms(), mint_counter_++); }

bool RunJournal::append_record(const Run& run, std::string& error) {
    std::error_code ec;
    const bool created = !std::filesystem::exists(index_path_, ec);
    const bool torn = ends_without_newline(index_path_);
    std::ofstream out(index_path_, std::ios::app);
    if (!out.good()) {
        error = "cannot open run log for append: " + index_path_.string();
        return false;
    }
    if (torn) {
        out << "\n";
    }
    out << json_line(to_json(run)) << "\n";
    out.close();
    if (out.fail()) {
        error = "failed to write run record to " + index_path_.string();
        return false;
    }
    if (!sync_(index_path_, false)) {
        error = "failed to sync run record to storage: " + index_path_.string();
        return false;
    }
    // A new file's directory entry is durable only once its directory is synced.
    if (created && !sync_(index_path_.parent_path(), true)) {
        error = "failed to sync run data dir " + index_path_.parent_path().string();
        return false;
    }
    return true;
}

std::filesystem::path RunJournal::events_path(const std::string& run_id) const {
    return index_path_.parent_path() / (run_id + ".events.jsonl");
}

RunJournal::AppendEventResult RunJournal::append_event_locked(const std::string& run_id, RunEventCategory category,
                                                              const std::string& type, const nlohmann::json& payload,
                                                              uint64_t occurred_at_epoch_ms) {
    AppendEventResult result;

    // Resolve the per-run sequence. If unknown (e.g. abandoned-run recovery after a
    // restart), restore it from the existing stream so sequences stay monotonic.
    uint64_t seq = 0;
    auto seq_it = next_seq_.find(run_id);
    if (seq_it != next_seq_.end()) {
        seq = seq_it->second;
    } else {
        uint64_t max_seq = 0;
        std::ifstream existing(events_path(run_id));
        std::string line;
        while (std::getline(existing, line)) {
            if (line.empty()) continue;
            try {
                // Not run_event_from_json(): that copies the payload, and an event
                // whose payload is too deep to copy still holds its sequence.
                max_seq = std::max(max_seq, nlohmann::json::parse(line).value("sequence", uint64_t{0}));
            } catch (const std::exception&) {
                continue;  // torn/malformed line: skip it in the max-sequence scan
            }
        }
        seq = max_seq + 1;
    }

    RunEvent event;
    event.run_id = run_id;
    event.sequence = seq;
    event.category = category;
    event.type = type;
    event.occurred_at_epoch_ms = occurred_at_epoch_ms != 0 ? occurred_at_epoch_ms : now_epoch_ms();
    event.recorded_at_epoch_ms = now_epoch_ms();
    event.payload = payload.is_object() ? payload : nlohmann::json::object();

    std::error_code ec;
    const bool created = !std::filesystem::exists(events_path(run_id), ec);
    const bool torn = ends_without_newline(events_path(run_id));
    std::ofstream out(events_path(run_id), std::ios::app);
    if (!out.good()) {
        result.error = "cannot open run event log for append: " + events_path(run_id).string();
        return result;
    }
    if (torn) {
        out << "\n";
    }
    out << json_line(to_json(event)) << "\n";
    out.close();
    if (out.fail()) {
        result.error = "failed to write run event to " + events_path(run_id).string();
        return result;
    }
    // The line is in the file whether or not the sync succeeds, so its sequence
    // is spent either way.
    next_seq_[run_id] = seq + 1;
    if (!sync_(events_path(run_id), false)) {
        result.error = "failed to sync run event to storage: " + events_path(run_id).string();
        return result;
    }
    if (created && !sync_(events_path(run_id).parent_path(), true)) {
        result.error = "failed to sync run data dir " + events_path(run_id).parent_path().string();
        return result;
    }

    result.ok = true;
    result.event = std::move(event);
    return result;
}

RunJournal::AppendEventResult RunJournal::append_event(const std::string& run_id, RunEventCategory category,
                                                       const std::string& type, const nlohmann::json& payload,
                                                       uint64_t occurred_at_epoch_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    write_queued_locked();
    AppendEventResult result;
    auto it = runs_.find(run_id);
    if (it == runs_.end()) {
        result.error = "unknown run: " + run_id;
        return result;
    }
    if (it->second.state == RunState::Closed) {
        result.error = "run is closed (events are immutable): " + run_id;
        return result;
    }
    return append_event_locked(run_id, category, type, payload, occurred_at_epoch_ms);
}

void RunJournal::enqueue_fault(const std::string& locus, const std::string& message, uint64_t occurred_at_epoch_ms) {
    enqueue_event(
        {RunEventCategory::AutomationFault, locus, nlohmann::json{{"message", message}}, occurred_at_epoch_ms});
}

void RunJournal::record_mode_change(const std::string& previous_mode, const std::string& new_mode) {
    enqueue_event({RunEventCategory::ModeChange, "",
                   nlohmann::json{{"previous_mode", previous_mode}, {"new_mode", new_mode}}, now_epoch_ms()});
}

void RunJournal::write_queued() {
    std::lock_guard<std::mutex> lock(mutex_);
    write_queued_locked();
}

void RunJournal::enqueue_event(QueuedEvent event) {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (fault_queue_.size() >= kMaxFaultQueue) {
            events_dropped_.fetch_add(1);
            if (event.category == RunEventCategory::ModeChange) {
                LOG_ERROR("[RunJournal] Dropped a mode change: the event queue is full");
            }
            return;
        }
        fault_queue_.push_back(std::move(event));
    }
    queue_cv_.notify_one();
}

void RunJournal::writer_loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] { return writer_stop_ || !fault_queue_.empty(); });
            if (fault_queue_.empty()) {
                return;
            }
        }
        // Taken out of the queue only under mutex_, so a synchronous write
        // cannot get in ahead of an event that was queued before it. One event
        // at a time, so a reader need not wait for the whole queue.
        std::lock_guard<std::mutex> lock(mutex_);
        write_next_locked();
    }
}

void RunJournal::write_queued_locked() {
    size_t queued = 0;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queued = fault_queue_.size();
    }
    for (; queued > 0; --queued) {
        write_next_locked();
    }
}

void RunJournal::write_next_locked() {
    QueuedEvent item;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (fault_queue_.empty()) {
            return;  // a synchronous write took it
        }
        item = std::move(fault_queue_.front());
        fault_queue_.pop_front();
    }
    // Persist off the queue lock, against whichever run is open now.
    if (!open_run_id_.has_value()) {
        if (item.category == RunEventCategory::AutomationFault) {
            events_dropped_.fetch_add(1);  // no run to attribute the fault to
        }
        return;
    }
    // Nothing above the writer thread would catch an exception, so one event
    // that cannot be written must not end it: log it, count it, keep draining.
    try {
        auto res =
            append_event_locked(*open_run_id_, item.category, item.type, item.payload, item.occurred_at_epoch_ms);
        if (!res.ok) {
            LOG_WARN("[RunJournal] Failed to persist " << to_string(item.category) << ": " << res.error);
        }
    } catch (const std::exception& e) {
        events_dropped_.fetch_add(1);
        LOG_ERROR("[RunJournal] Dropped " << to_string(item.category) << " after an exception: " << e.what());
    } catch (...) {
        events_dropped_.fetch_add(1);
        LOG_ERROR("[RunJournal] Dropped " << to_string(item.category) << " after an unknown exception");
    }
}

std::vector<RunEvent> RunJournal::list_events(const std::string& run_id, size_t limit, size_t offset) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<RunEvent> out;
    std::ifstream in(events_path(run_id));
    if (!in.good()) return out;  // no events file yet => empty page
    std::string line;
    size_t index = 0;
    bool too_deep = false;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::optional<RunEvent> event;
        try {
            const auto record = nlohmann::json::parse(line);
            if (nested_deeper_than(record, kMaxRecordNesting)) {
                too_deep = true;
                continue;
            }
            event = run_event_from_json(record);
        } catch (const std::exception&) {
            event = std::nullopt;  // torn/malformed line: skip
        }
        if (!event) continue;
        if (index++ < offset) continue;
        if (out.size() >= limit) break;
        out.push_back(*event);
    }
    // Once per run, or a client that polls the run fills the log.
    if (too_deep && too_deep_events_logged_.insert(run_id).second) {
        LOG_WARN("[RunJournal] Leaving events of run " << run_id << " out of its list, nested deeper than "
                                                       << kMaxNesting << " levels. They stay in "
                                                       << events_path(run_id).string());
    }
    return out;
}

RunJournal::OpenResult RunJournal::open(const RunOpenSpec& spec, std::optional<AutomationVersionRecord> version) {
    std::lock_guard<std::mutex> lock(mutex_);
    write_queued_locked();
    OpenResult result;
    if (open_run_id_.has_value()) {
        result.already_open = true;
        result.error = "a run is already open: " + *open_run_id_ + " (one open run per runtime)";
        return result;
    }

    Run run;
    run.run_id = mint_run_id();
    run.label = spec.label;
    run.state = RunState::Open;
    run.started_at_epoch_ms = now_epoch_ms();
    run.automation_version = std::move(version);
    run.runtime_version = ANOLIS_VERSION;
    run.build = build_info();
    run.polling_interval_ms = polling_interval_ms_;
    run.params = spec.params;
    run.tag_scope = spec.tag_scope;

    std::string werr;
    if (!append_record(run, werr)) {  // synced to storage before we report success
        result.error = werr;
        return result;
    }

    runs_[run.run_id] = run;
    order_.push_back(run.run_id);
    open_run_id_ = run.run_id;

    // run_opened is the first event in the stream (sequence 1).
    auto ev = append_event_locked(run.run_id, RunEventCategory::RunOpened, "", nlohmann::json::object(),
                                  run.started_at_epoch_ms);
    if (!ev.ok) {
        LOG_WARN("[RunJournal] Failed to record run_opened event: " << ev.error);
    }

    result.ok = true;
    result.run = std::move(run);
    return result;
}

RunJournal::CloseResult RunJournal::close(const std::string& run_id, CloseReason reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    write_queued_locked();
    CloseResult result;
    auto it = runs_.find(run_id);
    if (it == runs_.end()) {
        result.not_found = true;
        result.error = "unknown run: " + run_id;
        return result;
    }
    if (it->second.state == RunState::Closed) {
        result.ok = true;  // idempotent
        result.run = it->second;
        return result;
    }

    Run updated = it->second;
    updated.state = RunState::Closed;
    updated.close_reason = reason;
    updated.ended_at_epoch_ms = now_epoch_ms();

    std::string werr;
    if (!append_record(updated, werr)) {
        result.error = werr;
        return result;
    }

    it->second = updated;

    // run_closed is the final event in the stream; the close reason rides as `type`.
    auto ev = append_event_locked(run_id, RunEventCategory::RunClosed, to_string(reason), nlohmann::json::object(),
                                  updated.ended_at_epoch_ms.value_or(now_epoch_ms()));
    if (!ev.ok) {
        LOG_WARN("[RunJournal] Failed to record run_closed event: " << ev.error);
    }
    next_seq_.erase(run_id);  // closed runs are immutable — no more events

    if (open_run_id_ == run_id) {
        open_run_id_.reset();
    }
    result.ok = true;
    result.run = std::move(updated);
    return result;
}

std::optional<Run> RunJournal::get(const std::string& run_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = runs_.find(run_id);
    if (it == runs_.end()) return std::nullopt;
    return it->second;
}

std::vector<Run> RunJournal::list(size_t limit, size_t offset) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Run> out;
    // Newest-first.
    if (offset >= order_.size()) return out;
    size_t start = order_.size() - offset;  // exclusive index from the end
    for (size_t i = start; i-- > 0 && out.size() < limit;) {
        auto it = runs_.find(order_[i]);
        if (it != runs_.end()) out.push_back(it->second);
    }
    return out;
}

std::optional<std::string> RunJournal::open_run_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_run_id_;
}

}  // namespace runs
}  // namespace anolis

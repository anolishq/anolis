#include "control/latch_store.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace anolis {
namespace control {

namespace {

constexpr int kSchemaVersion = 1;

// Flush a file's (or, on POSIX, a directory's) contents to storage.
bool sync_path(const std::filesystem::path &path, bool directory) {
#ifdef _WIN32
    // Windows cannot open a directory this way, and NTFS journals the rename.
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

// `path` for a message. On Windows string() throws for a name the code page lacks.
std::string shown(const std::filesystem::path &path) {
    try {
        return path.string();
    } catch (const std::exception &) {
        return "(a name that cannot be shown)";
    }
}

// The latch record in `path`, or nullopt with the reason in `why`.
std::optional<nlohmann::json> read_record(const std::filesystem::path &path, std::string &why) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    if (!in.good() && !in.eof()) {
        why = std::format("the latch file {} is present but could not be read", shown(path));
        return std::nullopt;
    }
    auto doc = nlohmann::json::parse(buffer.str(), nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("latched") || !doc["latched"].is_boolean() ||
        !doc["latched"].get<bool>()) {
        why = std::format("the latch file {} is present but not a valid latch record", shown(path));
        return std::nullopt;
    }
    return doc;
}

// JSON holds only UTF-8, and a path need not be that: the bytes that are not
// are replaced here, where dump() would throw.
std::string to_text(const nlohmann::json &doc) {
    return doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool is_utf8(const std::string &bytes) { return nlohmann::json::parse(to_text(bytes)) == nlohmann::json(bytes); }

std::string to_hex(const std::string &bytes) {
    std::string hex;
    for (const unsigned char byte : bytes) {
        hex += std::format("{:02x}", byte);
    }
    return hex;
}

std::optional<std::string> from_hex(const std::string &hex) {
    std::string bytes;
    for (size_t i = 0; i < hex.size(); i += 2) {
        unsigned char byte = 0;
        const char *const end = hex.data() + std::min(i + 2, hex.size());
        const auto read = std::from_chars(hex.data() + i, end, byte, 16);
        if (read.ec != std::errc() || read.ptr != hex.data() + i + 2) {
            return std::nullopt;
        }
        bytes += static_cast<char>(byte);
    }
    return bytes;
}

// Names `dir` in the record. One that is not UTF-8 is there twice: to read, and
// as its bytes in hex, which are what counts (#748).
void record_dir(nlohmann::json &doc, const std::string &dir) {
    doc["config_dir"] = dir;
    if (!is_utf8(dir)) {
        doc["config_dir_bytes"] = to_hex(dir);
    }
}

std::optional<std::string> recorded_dir(const nlohmann::json &doc) {
    const bool in_bytes = doc.contains("config_dir_bytes");
    const char *const key = in_bytes ? "config_dir_bytes" : "config_dir";
    if (!doc.contains(key) || !doc[key].is_string()) {
        return std::nullopt;
    }
    auto dir = std::optional(doc[key].get<std::string>());
    if (in_bytes) {
        dir = from_hex(*dir);
    }
    // No directory has a NUL in its name, and a check would stop at it and find another.
    return dir && dir->find('\0') == std::string::npos ? dir : std::nullopt;
}

// Whether the record was written for a stop found in another file (save).
bool recorded_found(const nlohmann::json &doc) {
    return doc.contains("found") && doc["found"].is_boolean() && doc["found"].get<bool>();
}

// " (<reason>)", or nothing when the record gives none.
std::string recorded_reason(const nlohmann::json &doc) {
    if (!doc.contains("reason") || !doc["reason"].is_string() || doc["reason"].get<std::string>().empty()) {
        return "";
    }
    return std::format(" ({})", doc["reason"].get<std::string>());
}

std::optional<int64_t> recorded_time(const nlohmann::json &doc) {
    if (!doc.contains("latched_at_epoch_ms") || !doc["latched_at_epoch_ms"].is_number_integer()) {
        return std::nullopt;
    }
    return doc["latched_at_epoch_ms"].get<int64_t>();
}

// Write `text` to `path` with write-temp, fsync and rename, then sync the directory.
bool write_durably(const std::filesystem::path &path, const std::string &text, const LatchStore::SyncFn &sync,
                   std::string &error) {
    const auto dir = path.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = std::format("cannot create {}: {}", dir.string(), ec.message());
        return false;
    }
    auto tmp = path;
    tmp += ".tmp";
    // Removed however this ends, unless it has become the file.
    struct Leftover {
        const std::filesystem::path &path;
        bool renamed = false;
        ~Leftover() {
            std::error_code ignored;
            if (!renamed) {
                std::filesystem::remove(path, ignored);
            }
        }
    } leftover{tmp};
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text << '\n';
        out.flush();
        if (!out) {
            error = std::format("cannot write {}", tmp.string());
            return false;
        }
    }
    if (!sync(tmp, false)) {
        error = std::format("cannot sync {}", tmp.string());
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        error = std::format("cannot rename {} to {}: {}", tmp.string(), path.string(), ec.message());
        return false;
    }
    leftover.renamed = true;
    if (!sync(dir, true)) {
        error = std::format("wrote {} but cannot sync {}", path.string(), dir.string());
        return false;
    }
    return true;
}

// When `path` was written, as part of what tells one stop in it from a later one.
std::optional<int64_t> write_time(const std::filesystem::path &path) {
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return std::nullopt;
    }
    return static_cast<int64_t>(written.time_since_epoch().count());
}

// The file's name in a mark. One that is not UTF-8 would read back as another,
// and the clear it stands for would be lost.
std::string mark_name(const std::filesystem::path &path) {
    const auto file = path.filename();
    const auto bytes = [&native = file.native()] {
        return "bytes " + to_hex({reinterpret_cast<const char *>(native.data()), native.size() * sizeof(native[0])});
    };
    try {
        auto name = file.string();
        return is_utf8(name) ? name : bytes();
    } catch (const std::system_error &) {
        return bytes();  // a name the code page lacks, on Windows
    }
}

// Always false; `error` stays empty if there is no memory for the reason.
bool save_threw(std::string &error, const char *what) noexcept {
    try {
        error = std::format("internal error: {}", what);
    } catch (...) {
        error.clear();
    }
    return false;
}

}  // namespace

LatchStore::LatchStore(const std::filesystem::path &data_dir, std::string config_dir, SyncFn sync, ToPathFn to_path)
    : file_(path_for(data_dir, config_dir)),
      config_dir_(std::move(config_dir)),
      sync_(sync ? std::move(sync) : SyncFn(sync_path)),
      to_path_(to_path ? std::move(to_path)
                       : [](const std::string &recorded) -> std::filesystem::path { return recorded; }) {}

std::filesystem::path LatchStore::path_for(const std::filesystem::path &data_dir, const std::string &config_dir) {
    // FNV-1a, 64-bit: stable across builds and platforms, unlike std::hash.
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char c : config_dir) {
        hash ^= c;
        hash *= 0x100000001b3ULL;
    }
    return data_dir / "estop" / std::format("{:016x}.json", hash);
}

std::optional<std::string> LatchStore::missing_store(const std::filesystem::path &data_dir) {
    std::error_code ec;
    const auto dir = std::filesystem::status(data_dir, ec);
    if (dir.type() == std::filesystem::file_type::not_found) {
        return std::format("{} does not exist", data_dir.string());
    }
    if (ec || dir.type() != std::filesystem::file_type::directory) {
        return ec ? std::format("{} cannot be checked: {}", data_dir.string(), ec.message())
                  : std::format("{} is not a directory", data_dir.string());
    }
    const auto marker = std::filesystem::status(data_dir / kStoreMarker, ec);
    if (marker.type() == std::filesystem::file_type::not_found) {
        return std::format("{} has no {} marker", data_dir.string(), kStoreMarker);
    }
    if (ec) {
        return std::format("{} cannot be checked: {}", (data_dir / kStoreMarker).string(), ec.message());
    }
    return std::nullopt;
}

PersistedLatch LatchStore::load() {
    if (unavailable_) {
        PersistedLatch result;
        result.state = PersistedLatch::State::Unreadable;
        result.detail = std::format("the data store is not there: {}", *unavailable_);
        result.own_file = true;  // nothing is written while the store is missing
        return result;
    }
    PersistedLatch result = load_own();
    load_others(result);
    return result;
}

PersistedLatch LatchStore::load_own() const {
    PersistedLatch result;
    std::error_code ec;
    const bool exists = std::filesystem::exists(file_, ec);
    if (ec) {
        result.state = PersistedLatch::State::Unreadable;
        result.detail = std::format("the latch file {} could not be checked: {}", file_.string(), ec.message());
        result.own_file = true;  // it may be there, so it is not written over
        return result;
    }
    if (!exists) {
        return result;
    }
    result.own_file = true;

    const auto doc = read_record(file_, result.detail);
    if (!doc) {
        result.state = PersistedLatch::State::Unreadable;
        return result;
    }

    if (recorded_dir(*doc) != config_dir_) {
        result.state = PersistedLatch::State::Unreadable;
        result.detail =
            std::format("the latch file {} does not name this config directory ({})", file_.string(), config_dir_);
        return result;
    }

    result.state = PersistedLatch::State::Latched;
    result.latched_at_epoch_ms = recorded_time(*doc);
    result.found_only = recorded_found(*doc);
    result.detail = std::format("the latch file {} records a software stop{}", file_.string(), recorded_reason(*doc));
    return result;
}

void LatchStore::load_others(PersistedLatch &result) {
    others_.clear();
    others_uncleared_ = false;
    others_unread_.clear();
    const auto add = [&result](const PersistedLatch &found) {
        if (result.state == PersistedLatch::State::Absent) {
            result.state = found.state;
            result.latched_at_epoch_ms = found.latched_at_epoch_ms;
            result.detail = found.detail;
        } else {
            result.detail += "; " + found.detail;
        }
    };

    const auto cleared = cleared_marks();
    const auto dir = file_.parent_path();
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        return;
    }
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto path = it->path();
        if (path.extension() != ".json" || path.filename() == file_.filename()) {
            continue;
        }
        // Before the record is read: a write in between then counts as later.
        const auto written = write_time(path);
        PersistedLatch found;
        found.state = PersistedLatch::State::Unreadable;
        const auto doc = read_record(path, found.detail);
        std::optional<std::string> mark;
        if (written) {
            // The latch time says which stop this is, where there is one.
            const auto latched_at = doc ? recorded_time(*doc) : std::nullopt;
            mark = latched_at ? std::format("{}@latched {}", mark_name(path), *latched_at)
                              : std::format("{}@written {}", mark_name(path), *written);
        }
        if (mark && std::ranges::find(cleared, *mark) != cleared.end()) {
            result.not_applied.push_back(std::format(
                "the latch file {} was cleared here before; a project that moved still needs it", shown(path)));
            others_.push_back({path, mark});
            continue;
        }
        if (doc) {
            if (const auto recorded = recorded_dir(*doc)) {
                bool there = false;
                bool same = false;
                std::optional<std::string> unchecked;
                try {
                    const auto recorded_path = to_path_(*recorded);
                    std::error_code dir_ec;
                    std::error_code same_ec;
                    there = std::filesystem::exists(recorded_path, dir_ec);
                    same = there && std::filesystem::equivalent(recorded_path, config_dir_, same_ec);
                    if (dir_ec) {
                        unchecked = dir_ec.message();
                    }
                } catch (const std::exception &e) {
                    there = false;
                    unchecked = e.what();
                }
                const auto stop = std::format("the latch file {} records a software stop for {}{}", shown(path),
                                              *recorded, recorded_reason(*doc));
                if (there && !same) {
                    if (!recorded_found(*doc)) {
                        result.not_applied.push_back(stop + ", another project that is still there");
                    }
                    continue;
                }
                // Written because another project was stopped, and that stop
                // speaks for itself. Latching for this file too would let
                // projects latch each other for ever.
                if (recorded_found(*doc) && !same) {
                    result.not_applied.push_back(
                        stop +
                        ", which was latched only for another stop; if that project moved here, it was not cleared");
                    continue;
                }
                found.state = PersistedLatch::State::Latched;
                found.latched_at_epoch_ms = recorded_time(*doc);
                if (same) {
                    found.detail = stop + ", which is this config directory under another name";
                } else if (unchecked) {
                    found.detail = std::format("{}, which could not be checked: {}", stop, *unchecked);
                } else {
                    found.detail = stop + ", which no longer exists";
                }
            } else {
                found.detail = std::format("the latch file {} does not name a config directory", shown(path));
            }
        }
        add(found);
        others_.push_back({path, mark});
        others_uncleared_ = true;
    }
    if (ec) {
        others_unread_ = std::format("the latch directory {} could not be read: {}", dir.string(), ec.message());
        PersistedLatch found;
        found.state = PersistedLatch::State::Unreadable;
        found.detail = others_unread_;
        add(found);
    }
}

std::filesystem::path LatchStore::cleared_file() const {
    auto path = file_;
    return path.replace_extension(".cleared");
}

std::vector<std::string> LatchStore::cleared_marks() const {
    // Anything but this directory's own well-formed list means nothing was
    // cleared, which fails toward held.
    std::ifstream in(cleared_file(), std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    const auto doc = nlohmann::json::parse(buffer.str(), nullptr, false);
    std::vector<std::string> marks;
    if (doc.is_discarded() || !doc.is_object() || recorded_dir(doc) != config_dir_ || !doc.contains("cleared") ||
        !doc["cleared"].is_array()) {
        return marks;
    }
    for (const auto &mark : doc["cleared"]) {
        if (mark.is_string()) {
            marks.push_back(mark.get<std::string>());
        }
    }
    return marks;
}

bool LatchStore::save(int64_t latched_at_epoch_ms, const std::string &reason, std::string &error, bool found) const {
    try {
        if (unavailable_) {
            error = std::format("the data store is not there: {}", *unavailable_);
            return false;
        }
        nlohmann::json doc = {{"schema_version", kSchemaVersion},
                              {"latched", true},
                              {"latched_at_epoch_ms", latched_at_epoch_ms},
                              {"reason", reason}};
        record_dir(doc, config_dir_);
        if (found) {
            doc["found"] = true;
        }
        return write_durably(file_, to_text(doc), sync_, error);
    } catch (const std::exception &e) {
        return save_threw(error, e.what());
    } catch (...) {
        return save_threw(error, "not a std::exception");
    }
}

bool LatchStore::note_others_cleared(std::string &error) {
    if (!others_unread_.empty()) {
        error = others_unread_;
        return false;
    }
    if (!others_uncleared_) {
        return true;
    }
    auto marks = nlohmann::json::array();
    std::string unmarked;
    for (const auto &other : others_) {
        if (other.mark) {
            marks.push_back(*other.mark);
        } else {
            unmarked = std::format("cannot read the write time of {}", shown(other.file));
        }
    }
    nlohmann::json doc = {{"schema_version", kSchemaVersion}, {"cleared", marks}};
    record_dir(doc, config_dir_);
    if (!write_durably(cleared_file(), to_text(doc), sync_, error)) {
        return false;
    }
    if (!unmarked.empty()) {
        error = unmarked;
        return false;
    }
    others_uncleared_ = false;
    return true;
}

bool LatchStore::remove(std::string &error) {
    if (unavailable_) {
        error = std::format("the data store is not there: {}", *unavailable_);
        return false;
    }
    std::string others_error;
    const bool noted = note_others_cleared(others_error);
    const auto fail = [&](const std::string &why) {
        error = noted ? why : why + "; " + others_error;
        return false;
    };
    std::error_code ec;
    const bool removed = std::filesystem::remove(file_, ec);
    if (ec) {
        return fail(std::format("cannot remove {}: {}", file_.string(), ec.message()));
    }
    // With no file on disk there is nothing to make durable.
    if (removed && !sync_(file_.parent_path(), true)) {
        // The file is gone from the namespace; only its durability is in doubt.
        return fail(std::format("removed {} but cannot sync {}", file_.string(), file_.parent_path().string()));
    }
    if (!noted) {
        error = others_error;
    }
    return noted;
}

}  // namespace control
}  // namespace anolis

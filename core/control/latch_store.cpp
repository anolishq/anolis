#include "control/latch_store.hpp"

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

// The latch record in `path`, or nullopt with the reason in `why`.
std::optional<nlohmann::json> read_record(const std::filesystem::path &path, std::string &why) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    if (!in.good() && !in.eof()) {
        why = std::format("the latch file {} is present but could not be read", path.string());
        return std::nullopt;
    }
    auto doc = nlohmann::json::parse(buffer.str(), nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("latched") || !doc["latched"].is_boolean() ||
        !doc["latched"].get<bool>()) {
        why = std::format("the latch file {} is present but not a valid latch record", path.string());
        return std::nullopt;
    }
    return doc;
}

std::optional<std::string> recorded_dir(const nlohmann::json &doc) {
    if (!doc.contains("config_dir") || !doc["config_dir"].is_string()) {
        return std::nullopt;
    }
    return doc["config_dir"].get<std::string>();
}

std::optional<int64_t> recorded_time(const nlohmann::json &doc) {
    if (!doc.contains("latched_at_epoch_ms") || !doc["latched_at_epoch_ms"].is_number_integer()) {
        return std::nullopt;
    }
    return doc["latched_at_epoch_ms"].get<int64_t>();
}

}  // namespace

LatchStore::LatchStore(const std::filesystem::path &data_dir, std::string config_dir)
    : file_(path_for(data_dir, config_dir)), config_dir_(std::move(config_dir)) {}

std::filesystem::path LatchStore::path_for(const std::filesystem::path &data_dir, const std::string &config_dir) {
    // FNV-1a, 64-bit: stable across builds and platforms, unlike std::hash.
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char c : config_dir) {
        hash ^= c;
        hash *= 0x100000001b3ULL;
    }
    return data_dir / "estop" / std::format("{:016x}.json", hash);
}

PersistedLatch LatchStore::load() {
    moved_.clear();
    PersistedLatch result;
    std::error_code ec;
    const bool exists = std::filesystem::exists(file_, ec);
    if (ec) {
        result.state = PersistedLatch::State::Unreadable;
        result.detail = std::format("the latch file {} could not be checked: {}", file_.string(), ec.message());
        return result;
    }
    if (!exists) {
        return load_moved();
    }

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
    result.detail = std::format("the latch file {} records a software stop", file_.string());
    return result;
}

PersistedLatch LatchStore::load_moved() {
    PersistedLatch result;
    const auto dir = file_.parent_path();
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        return result;
    }
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto path = it->path();
        if (path.extension() != ".json") {
            continue;
        }
        PersistedLatch found;
        found.state = PersistedLatch::State::Unreadable;
        if (const auto doc = read_record(path, found.detail)) {
            if (const auto recorded = recorded_dir(*doc)) {
                // A directory that is there, or that this user cannot check,
                // is another project's, and its stop is not this one's.
                std::error_code dir_ec;
                if (std::filesystem::exists(*recorded, dir_ec) || dir_ec) {
                    continue;
                }
                found.state = PersistedLatch::State::Latched;
                found.latched_at_epoch_ms = recorded_time(*doc);
                found.detail = std::format("the latch file {} records a software stop for {}, which no longer exists",
                                           path.string(), *recorded);
            } else {
                found.detail = std::format("the latch file {} does not name a config directory", path.string());
            }
        }
        if (moved_.empty()) {
            result = found;
        } else {
            result.detail += "; " + found.detail;
        }
        moved_.push_back(path);
    }
    if (ec) {
        result.state = PersistedLatch::State::Unreadable;
        result.detail = std::format("the latch directory {} could not be read: {}", dir.string(), ec.message());
    }
    return result;
}

bool LatchStore::save(int64_t latched_at_epoch_ms, const std::string &reason, std::string &error) {
    const auto dir = file_.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = std::format("cannot create {}: {}", dir.string(), ec.message());
        return false;
    }

    const nlohmann::json doc = {{"schema_version", kSchemaVersion},
                                {"latched", true},
                                {"latched_at_epoch_ms", latched_at_epoch_ms},
                                {"config_dir", config_dir_},
                                {"reason", reason}};
    auto tmp = file_;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << doc.dump() << '\n';
        out.flush();
        if (!out) {
            error = std::format("cannot write {}", tmp.string());
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (!sync_path(tmp, false)) {
        error = std::format("cannot sync {}", tmp.string());
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, file_, ec);
    if (ec) {
        error = std::format("cannot rename {} to {}: {}", tmp.string(), file_.string(), ec.message());
        std::filesystem::remove(tmp, ec);
        return false;
    }
    if (!sync_path(dir, true)) {
        error = std::format("wrote {} but cannot sync {}", file_.string(), dir.string());
        return false;
    }
    // This directory's own file now holds the stop. One that cannot be removed
    // stays in moved_ for the clear.
    std::string ignored;
    const auto moved = moved_;  // remove_files() edits moved_
    remove_files(moved, ignored);
    return true;
}

bool LatchStore::remove(std::string &error) {
    auto files = moved_;
    files.push_back(file_);
    return remove_files(files, error);
}

bool LatchStore::remove_files(const std::vector<std::filesystem::path> &files, std::string &error) {
    const auto dir = file_.parent_path();
    bool ok = true;
    bool any_removed = false;
    for (const auto &file : files) {
        std::error_code ec;
        any_removed = std::filesystem::remove(file, ec) || any_removed;
        if (ec) {
            error = std::format("cannot remove {}: {}", file.string(), ec.message());
            ok = false;
        } else {
            std::erase(moved_, file);
        }
    }
    // With nothing removed there is nothing to make durable.
    if (any_removed && !sync_path(dir, true)) {
        // The files are gone from the namespace; only their durability is in doubt.
        error = std::format("removed a latch file but cannot sync {}", dir.string());
        return false;
    }
    return ok;
}

}  // namespace control
}  // namespace anolis

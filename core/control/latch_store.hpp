#pragma once

/**
 * @file latch_store.hpp
 * @brief The software stop's latch on disk, so a restart comes back latched (#482).
 *
 * One file per machine: `<data_dir>/estop/<hash of the config directory>.json`.
 * A project's variants share their config/ directory, separate projects have
 * separate ones, and an install has one. The workbench starts every project it
 * launches with the same working directory, and its template gives every
 * project the same runtime.name, so neither could key it. The directory is
 * stored in the file; a file that names another directory counts as corrupt. One
 * that is not UTF-8 is stored as its bytes in hex too, in `config_dir_bytes`
 * (#748).
 *
 * Moving a project changes its directory, so its file is no longer found by
 * name (#1013). load() therefore reads the other files beside it too, and
 * latches for one whose directory is gone, cannot be checked or is this one
 * under another name, and for one that is not a latch record. Such a file may
 * still be another project's stop, so it is never removed: a clear notes it in
 * `<hash>.cleared`, this project's own list of the stops its operator cleared.
 * A file with a later latch time is a new stop and latches again. A runtime that
 * latches for another file writes its own at once, marked `found`
 * (attach_latch_store), so its latch no longer depends on that file. A file
 * marked `found` latches only its own project: nobody stopped that one. It is
 * reported when its directory is gone, in case that project moved here.
 *
 * A project's own file exists exactly while its latch is engaged. It is written with
 * write-temp, fsync and rename, then the directory is synced, and removed on a
 * clear. Reading fails toward held: a file that is present but cannot be read
 * or parsed means latched.
 */

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace anolis {
namespace control {

/** @brief What a startup read of the latch file found. */
struct PersistedLatch {
    enum class State {
        Absent,      // no file: start unlatched
        Latched,     // a well-formed file: start latched
        Unreadable,  // present but unreadable or corrupt: start latched
    };
    State state = State::Absent;
    std::optional<int64_t> latched_at_epoch_ms;  // from a well-formed file
    std::string detail;                          // why, for the log and the status surface
    bool own_file = false;                       // this directory's own file is there, or could not be checked
    bool found_only = false;                     // own file, written for a stop found in another (see save)
    std::vector<std::string> not_applied;        // stops found and left alone, with why, for the log
};

class LatchStore {
public:
    /// Flushes a file, or with `directory` set a directory, to storage; true on success.
    using SyncFn = std::function<bool(const std::filesystem::path &path, bool directory)>;

    /// Makes a path of the bytes recorded in a file. On Windows that throws for bytes the code page lacks.
    using ToPathFn = std::function<std::filesystem::path(const std::string &recorded)>;

    /**
     * @brief The store for the runtime whose config file lives in `config_dir`.
     *
     * `sync` and `to_path` stand in for the platform's, for tests; left empty,
     * the platform's are used.
     */
    LatchStore(const std::filesystem::path &data_dir, std::string config_dir, SyncFn sync = {}, ToPathFn to_path = {});

    /** @brief `<data_dir>/estop/<16 hex digits of FNV-1a over config_dir>.json`. */
    static std::filesystem::path path_for(const std::filesystem::path &data_dir, const std::string &config_dir);

    const std::filesystem::path &path() const { return file_; }

    /** @brief The file whose presence says that a data directory is the store (#1077). */
    static constexpr const char *kStoreMarker = ".anolis-store";

    /** @brief Why `data_dir` is not the store: missing, or without kStoreMarker. Nothing if it is. */
    static std::optional<std::string> missing_store(const std::filesystem::path &data_dir);

    /**
     * @brief The store is not there, for `why`. load() then reads as unreadable, so the
     * runtime starts latched, and save() and remove() write nothing and fail.
     */
    void mark_unavailable(std::string why) { unavailable_ = std::move(why); }
    const std::optional<std::string> &unavailable() const { return unavailable_; }

    /** @brief Read this directory's file, and the others for a stop left by a project that moved. */
    PersistedLatch load();

    /**
     * @brief Write the latch durably. On failure `error` says why and no file is left half-written.
     * It does not throw: a stop saves its latch before it makes its calls (#748).
     * `found` marks a latch taken over from another file, with no stop on this project itself.
     */
    bool save(int64_t latched_at_epoch_ms, const std::string &reason, std::string &error, bool found = false) const;

    /** @brief Remove the file, and note the others load() latched for as cleared. A missing file is success. */
    bool remove(std::string &error);

private:
    // Another file that load() latched for, or that was cleared before.
    struct Other {
        std::filesystem::path file;
        std::optional<std::string> mark;  // name and latch time, or write time without one; none when it cannot be read
    };

    PersistedLatch load_own() const;
    void load_others(PersistedLatch &result);
    std::filesystem::path cleared_file() const;
    std::vector<std::string> cleared_marks() const;
    bool note_others_cleared(std::string &error);

    std::filesystem::path file_;
    std::string config_dir_;
    SyncFn sync_;
    ToPathFn to_path_;
    std::vector<Other> others_;
    bool others_uncleared_ = false;           // others_ holds one that no clear has noted yet
    std::string others_unread_;               // why the directory could not be listed, if it could not
    std::optional<std::string> unavailable_;  // why the store is not there, when it is not
};

}  // namespace control
}  // namespace anolis

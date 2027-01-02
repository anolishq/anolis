/**
 * @file kept_per_inventory.cpp
 * @brief The check build's comparison of kept answers with fresh ones (#1131).
 */

#include "registry/kept_per_inventory.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "logging/logger.hpp"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace anolis {
namespace registry {
namespace check {

namespace {

// Where the marker and the counts go, if the test harness names a place.
std::optional<std::string> report_dir() {
#ifdef _WIN32
    char *value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "ANOLIS_CHECK_INVENTORY_DIR") != 0 || value == nullptr) {
        return std::nullopt;
    }
    std::string dir(value);
    std::free(value);
    return dir;
#else
    const char *value = std::getenv("ANOLIS_CHECK_INVENTORY_DIR");
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string(value);
#endif
}

long process_id() {
#if defined(_WIN32)
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

// Never destroyed: write_hits runs at exit, after statics made later than its
// registration would already be gone.
std::mutex &hits_mutex() {
    static auto *mutex = new std::mutex;
    return *mutex;
}

std::map<std::string, long> &hits() {
    static auto *counts = new std::map<std::string, long>;
    return *counts;
}

void write_hits() {
    const auto dir = report_dir();
    if (!dir) {
        return;
    }
    std::lock_guard<std::mutex> lock(hits_mutex());
    std::ofstream out(std::filesystem::path(*dir) / ("hits-" + std::to_string(process_id())));
    for (const auto &[kind, count] : hits()) {
        out << kind << ' ' << count << '\n';
    }
}

// The default handler: log, leave a marker for the test harness, abort.
void abort_on_difference(const char *kind, const std::string &kept, const std::string &fresh) {
    LOG_ERROR("[CheckInventory] " << kind << " kept for this inventory differs from one worked out again:\nkept:  "
                                  << kept << "\nfresh: " << fresh);
    if (const auto dir = report_dir()) {
        std::ofstream(std::filesystem::path(*dir) / ("difference-" + std::to_string(process_id())))
            << kind << "\nkept:  " << kept << "\nfresh: " << fresh << '\n';
    }
    std::abort();
}

DifferenceHandler &difference_handler() {
    static auto *handler = new DifferenceHandler(abort_on_difference);
    return *handler;
}

}  // namespace

DifferenceHandler set_difference_handler(DifferenceHandler handler) {
    std::lock_guard<std::mutex> lock(hits_mutex());
    DifferenceHandler previous = difference_handler();
    difference_handler() = std::move(handler);
    return previous;
}

bool enabled() {
#if defined(ANOLIS_CHECK_INVENTORY)
    return true;
#else
    return false;
#endif
}

void count(const char *kind) {
    std::lock_guard<std::mutex> lock(hits_mutex());
    static const bool registered = [] {
        std::atexit(write_hits);
        return true;
    }();
    (void)registered;
    ++hits()[kind];
}

long hits(const char *kind) {
    std::lock_guard<std::mutex> lock(hits_mutex());
    const auto found = hits().find(kind);
    return found == hits().end() ? 0 : found->second;
}

void compare(const char *kind, const std::string &kept, const std::string &fresh) {
    count(kind);
    if (kept == fresh) {
        return;
    }
    DifferenceHandler handler;
    {
        std::lock_guard<std::mutex> lock(hits_mutex());
        handler = difference_handler();
    }
    handler(kind, kept, fresh);
}

}  // namespace check
}  // namespace registry
}  // namespace anolis

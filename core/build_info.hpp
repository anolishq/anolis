#pragma once

/**
 * @file build_info.hpp
 * @brief Which build this runtime is (#577).
 */

#include <nlohmann/json.hpp>
#include <string>

namespace anolis {

/// Two binaries can have the same version and different sources, so a run record
/// and the status name the commit too. Every field is always set.
struct BuildInfo {
    std::string version;   ///< The project version.
    std::string git_sha;   ///< The commit built, or "unknown" when not built from a git checkout.
    std::string build_id;  ///< What made the build: the tag for a release, "local" unless set.
    bool dirty = true;     ///< Tracked files differed from that commit, or there is no commit to compare with.

    bool operator==(const BuildInfo &) const = default;
};

/// This binary's, fixed when it was built.
const BuildInfo &build_info();

nlohmann::json to_json(const BuildInfo &info);

}  // namespace anolis

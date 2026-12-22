#include "build_info.hpp"

#include "anolis_build_config.hpp"
#include "anolis_build_id.hpp"  // written by write_build_id.cmake at every build

namespace anolis {

const BuildInfo &build_info() {
    static const BuildInfo info{ANOLIS_VERSION, ANOLIS_GIT_SHA, ANOLIS_BUILD_ID, ANOLIS_GIT_DIRTY};
    return info;
}

nlohmann::json to_json(const BuildInfo &info) {
    return {{"version", info.version}, {"git_sha", info.git_sha}, {"build_id", info.build_id}, {"dirty", info.dirty}};
}

}  // namespace anolis

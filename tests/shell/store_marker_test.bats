#!/usr/bin/env bats
# The data store marker (anolishq/anolis#1077). install.sh writes
# <data_dir>/.anolis-store and sets runtime.data_dir_must_exist: true only where
# it can vouch for the store, so the runtime holds a stop when that disk is not
# there at a later start. An empty directory under a mount point that is not
# mounted, or one holding only the runs/ a runtime leaves, is never vouched for.
#
# Source install.sh (main() guarded) and run the config phase with chown,
# mountpoint and findmnt mocked. No root, network, systemd or real mounts.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u
    TMP="${BATS_TEST_TMPDIR}"
    chown() { return 0; }
    MOUNTED=""       # the one directory mountpoint -q reports as mounted
    FSTAB_MOUNT=""   # the one directory fstab names as a mount point
    mountpoint() { [[ "$1" == -q && -n "${MOUNTED}" && "$2" == "${MOUNTED}" ]]; }
    findmnt() { [[ -n "${FSTAB_MOUNT}" && "${*: -1}" == "${FSTAB_MOUNT}" ]]; }
    BUNDLE_DIR="${TMP}/bundle"
    PREFIX="${TMP}/prefix"
    INSTALLED_PROFILE="proj"
    local pc="${BUNDLE_DIR}/projects/proj/config"
    mkdir -p "${pc}" "${PREFIX}/config" "${PREFIX}/anolis-data"
    printf 'runtime_profiles:\n  manual: config/anolis-runtime.manual.yaml\ncomponents: {}\n' \
        > "${BUNDLE_DIR}/projects/proj/machine-profile.yaml"
    printf 'runtime:\n  name: rig\nautomation:\n  enabled: false\n' > "${pc}/anolis-runtime.manual.yaml"
    RUNTIME_VARIANT=""
    REPLACE_CONFIG=0
}

dest() { printf '%s' "${PREFIX}/config/runtime.yaml"; }
must() { _yaml_block_value "$(dest)" runtime data_dir_must_exist; }

# A kept config whose data_dir is $1, an absolute path outside the prefix.
keep_with() {
    printf 'runtime:\n  name: kept\n  data_dir: %s\nautomation:\n  enabled: false\n' "$1" > "$(dest)"
}

@test "1077: a fresh install marks the prefix default and turns the key on" {
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ -e "${PREFIX}/anolis-data/.anolis-store" ]
    [ "$(must)" = "true" ]
    [ "$(_yaml_block_value "$(dest)" runtime data_dir)" = "${PREFIX}/anolis-data" ]
}

@test "1077: the prefix default named in fstab and not mounted is not vouched for" {
    FSTAB_MOUNT="${PREFIX}/anolis-data"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${PREFIX}/anolis-data/.anolis-store" ]
    [ -z "$(must)" ]
    [[ "${output}" == *"touch ${PREFIX}/anolis-data/.anolis-store"* ]]
}

@test "1077: the prefix default named in fstab and mounted is marked" {
    FSTAB_MOUNT="${PREFIX}/anolis-data"
    MOUNTED="${PREFIX}/anolis-data"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ -e "${PREFIX}/anolis-data/.anolis-store" ]
    [ "$(must)" = "true" ]
}

@test "1077: a kept config on a mounted disk is marked, and nothing else changes" {
    local disk="${TMP}/mnt/data"
    mkdir -p "${disk}"
    MOUNTED="${disk}"
    keep_with "${disk}"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ -e "${disk}/.anolis-store" ]
    [ "$(must)" = "true" ]
    [ "$(grep -v data_dir_must_exist "$(dest)")" = "$(printf 'runtime:\n  name: kept\n  data_dir: %s\nautomation:\n  enabled: false' "${disk}")" ]
}

@test "1077: an empty directory that is not a mount point is not vouched for" {
    local disk="${TMP}/mnt/data"
    mkdir -p "${disk}"
    keep_with "${disk}"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${disk}/.anolis-store" ]
    [ -z "$(must)" ]
    [[ "${output}" == *"touch ${disk}/.anolis-store"*"runtime.data_dir_must_exist: true"* ]]
}

@test "1077: the bare runs/ a runtime leaves on the wrong disk is not data" {
    local disk="${TMP}/mnt/data"
    mkdir -p "${disk}/runs"
    keep_with "${disk}"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${disk}/.anolis-store" ]
    [ -z "$(must)" ]
}

@test "1077: a store holding a latch is marked" {
    local disk="${TMP}/mnt/data"
    mkdir -p "${disk}/estop"
    printf '{}\n' > "${disk}/estop/0123456789abcdef.json"
    keep_with "${disk}"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ -e "${disk}/.anolis-store" ]
    [ "$(must)" = "true" ]
}

@test "1077: a missing data_dir is neither created nor marked" {
    local disk="${TMP}/mnt/data"
    keep_with "${disk}"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${disk}" ]
    [ -z "$(must)" ]
}

@test "1077: the key already on without a marker is left on, with a warning" {
    local disk="${TMP}/mnt/data"
    mkdir -p "${disk}"
    printf 'runtime:\n  data_dir: %s\n  data_dir_must_exist: true\n' "${disk}" > "$(dest)"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${disk}/.anolis-store" ]
    [ "$(must)" = "true" ]
    [[ "${output}" == *"will start latched"* ]]
}

@test "1077: the key the installer adds does not count as a change of the config" {
    mkdir -p "${PREFIX}/projects"
    cp -a "${BUNDLE_DIR}/projects/proj" "${PREFIX}/projects/proj"
    REPLACE_CONFIG=1
    printf 'runtime:\n  name: rig\n  data_dir: %s\n  data_dir_must_exist: true\nautomation:\n  enabled: false\n' \
        "${PREFIX}/anolis-data" > "$(dest)"
    run _install_changes_config
    [ "$status" -eq 1 ]
}

@test "1077: an operator's data_dir_must_exist: false is kept" {
    printf 'runtime:\n  data_dir: %s\n  data_dir_must_exist: false\n' "${PREFIX}/anolis-data" > "$(dest)"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ "$(must)" = "false" ]
    [ ! -e "${PREFIX}/anolis-data/.anolis-store" ]
    [[ "${output}" == *"is false"*"kept"* ]]
}

@test "1077: a marker that is a symbolic link is not written through" {
    mkdir -p "${TMP}/elsewhere"
    ln -s "${TMP}/elsewhere/planted" "${PREFIX}/anolis-data/.anolis-store"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ ! -e "${TMP}/elsewhere/planted" ]
    [ -z "$(must)" ]
    [[ "${output}" == *"symbolic link"* ]]
}

@test "1077: a key spelled as yaml-cpp's true, such as yes, counts as on" {
    printf 'runtime:\n  data_dir: %s\n  data_dir_must_exist: yes\n' "${PREFIX}/anolis-data" > "$(dest)"
    run phase_config_runtime
    [ "$status" -eq 0 ]
    [ -e "${PREFIX}/anolis-data/.anolis-store" ]
    [ "$(must)" = "yes" ]
    [[ "${output}" != *"kept"* ]]
}

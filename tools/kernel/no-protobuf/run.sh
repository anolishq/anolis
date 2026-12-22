#!/usr/bin/env bash
# Builds the controller and its unit tests without protobuf, from unedited
# sources, and runs them. See ../README.md.
#
#   run.sh <build directory of a configured preset> [<checkout>]
#
# The build directory is read for GoogleTest and nlohmann-json only. The checkout
# is the one this script is in, unless another is named.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
build=$(cd "${1:?usage: run.sh <build directory> [<checkout>]}" && pwd)
root=$(cd "${2:-${here}/../../..}" && pwd)
work=$(mktemp -d)
trap 'rm -rf "${work}"' EXIT
mkdir -p "${work}/include" "${work}/objects"

libraries=$(find "${build}/vcpkg_installed" -name libgmock.a -not -path '*/debug/*' -print -quit)
[[ -n "${libraries}" ]] || { echo "no GoogleTest under ${build}/vcpkg_installed" >&2; exit 2; }
installed=$(dirname "$(dirname "${libraries}")")
# One link each, so that protobuf's own headers are not on the path.
for library in gtest gmock nlohmann; do
    ln -sfn "${installed}/include/${library}" "${work}/include/${library}"
done
printf '#define ANOLIS_ENABLE_AUTOMATION 1\n#define ANOLIS_VERSION "0"\n' >"${work}/include/anolis_build_config.hpp"

controller=(logging/logger events/event_emitter automation/mode_manager automation/parameter_manager
    provider/provider_registry provider/provider_supervisor registry/device_registry state/state_cache
    control/call_router control/safe_state control/stop_chain control/latch_store control/device_loss_latch
    control/reissue_worker runtime/actuation_gate runtime/ownership_validation runtime/poll_hint_check
    runtime/min_rate_check runtime/signal_handler)
# Those of its tests that need nothing else. One that uses the real provider
# session needs protobuf, so it is left out below.
tests=(actuation_gate call_router device_loss_latch device_registry device_registry_concurrency event_emitter latch_store
    mode_manager parameter_types poll_hint_check provider_registry provider_supervisor refusal_order
    reissue_off_provider_lock reissue_worker runtime_ownership_validation safe_state state_cache)

sources=("${root}/tests/unit/main.cpp")
for name in "${controller[@]}"; do sources+=("${root}/core/${name}.cpp"); done
used=0
for name in "${tests[@]}"; do
    file="${root}/tests/unit/${name}_test.cpp"
    if [[ ! -f "${file}" ]]; then
        echo "not in this checkout: ${name}_test.cpp"
        continue
    elif grep -q 'provider/provider_handle.hpp' "${file}"; then
        echo "left out, uses the real provider session: ${name}_test.cpp"
        continue
    fi
    sources+=("${file}")
    used=$((used + 1))
done

compile() {
    g++ -std=c++20 -O1 -I"${here}" -I"${root}/core" -I"${root}/tests/unit" -isystem "${work}/include" \
        -c "$1" -o "${work}/objects/$(basename "$1" .cpp).o"
}
export -f compile
export here root work
# shellcheck disable=SC2016  # $1 is for the inner shell
printf '%s\0' "${sources[@]}" | xargs -0 -P "$(nproc)" -I{} bash -c 'compile "$1"' _ {}
g++ "${work}"/objects/*.o "${installed}/lib/libgmock.a" "${installed}/lib/libgtest.a" -pthread -o "${work}/controller_tests"

echo "${#controller[@]} source files of the controller, ${used} of its test files"
nm -C "${work}/controller_tests" >"${work}/symbols"
if grep -q 'google::protobuf' "${work}/symbols"; then
    echo "protobuf is linked in" >&2
    exit 1
fi
cd "${work}"
status=0
./controller_tests >tests.log 2>/dev/null || status=$?
if [[ "${status}" -ne 0 ]]; then
    # A crash leaves no summary: the last test that started is the one.
    grep -E ': Failure$|^\[  FAILED' tests.log || grep -F '[ RUN' tests.log | tail -1
    echo "the tests exited with ${status}" >&2
    exit "${status}"
fi
grep -E '^\[(=+\] .* ran|  PASSED)' tests.log

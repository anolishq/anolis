#!/usr/bin/env bash
# check-minimum-os.sh — fail when a release binary needs a newer system than
# the docs say (#836).
#
#   check-minimum-os.sh <binary>
#
# The oldest glibc and libstdc++ a release runs on are fixed by the image that
# builds it, so a newer runner image can raise them without a word. This reads
# the symbol versions the binary asks for. To raise the minimum on purpose,
# change the two numbers here and the docs that name them: README.md,
# docs/quickstart-simulator.md and docs/deploy/install-sh.md. It is a breaking
# change.
#
# It sits in .ci/, not tools/: ci.yml skips the lanes that build the binary for
# a pull request that changes only tools/.
set -euo pipefail

MAX_GLIBC=2.38       # Debian 13 has 2.41, Ubuntu 24.04 has 2.39
MAX_GLIBCXX=3.4.32   # GCC 13.2's libstdc++, like the next one
MAX_CXXABI=1.3.14
MAX_GCC=13.0.0       # its libgcc_s

[[ $# -eq 1 && -f "$1" ]] || { echo "usage: $0 <binary>" >&2; exit 64; }

needs=$(LC_ALL=C readelf --version-info --wide "$1")
failed=0
for pair in "GLIBC ${MAX_GLIBC}" "GLIBCXX ${MAX_GLIBCXX}" "CXXABI ${MAX_CXXABI}" "GCC ${MAX_GCC}"; do
    read -r name max <<< "${pair}"
    newest=$(grep -oE "\b${name}_[0-9][0-9.]*" <<< "${needs}" | cut -d_ -f2 | sort -uV | tail -1) || true
    # Every C++ program linked to them asks for all four, so none means that
    # this did not read what it should.
    if [[ -z "${newest}" ]]; then
        echo "check-minimum-os: found no ${name} version in $1" >&2
        failed=1
    elif [[ "$(printf '%s\n' "${newest}" "${max}" | sort -V | tail -1)" != "${max}" ]]; then
        echo "check-minimum-os: $1 needs ${name}_${newest}, and the docs promise that ${max} is enough" >&2
        failed=1
    else
        echo "$1: needs ${name}_${newest} (at most ${max})"
    fi
done
# Names without a number, such as GLIBC_ABI_GNU2_TLS, mark features of a newer
# glibc. GLIBC_ABI_DT_RELR is in 2.36 and later.
if odd=$(grep -oE '\bGLIBC_[A-Z][A-Z0-9_]*' <<< "${needs}" | grep -vx GLIBC_ABI_DT_RELR | sort -u); then
    echo "check-minimum-os: $1 needs ${odd//$'\n'/, }, which an older glibc may lack" >&2
    failed=1
fi
exit "${failed}"

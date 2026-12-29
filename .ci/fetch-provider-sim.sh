#!/usr/bin/env bash
# fetch-provider-sim.sh — download the pinned anolis-provider-sim release (#591).
#
#   fetch-provider-sim.sh <dir>
#
# Reads the provider_sim repository and ref from .ci/dependency-pins.yml,
# downloads that release's linux-x86_64 tarball and SHA256SUMS into <dir>,
# checks the tarball against SHA256SUMS, extracts it into <dir> and prints the
# path of <dir>/bin/anolis-provider-sim on stdout. Everything else goes to
# stderr. The pin must name a release tag. Needs `gh` and, to read the release,
# GH_TOKEN. Used by the compatibility lane in ci.yml, soak.yml and the release's
# contracts and smoke jobs, so they cannot drift.
#
# It sits in .ci/, not tools/: ci.yml's compatibility lane skips a pull request
# that changes only tools/, and that lane is what tests this script.
#
# PIN_FILE overrides the pin file (default: dependency-pins.yml beside this
# script); it exists so the failure modes can be tested.
set -euo pipefail

[[ $# -eq 1 && -n "$1" ]] || { echo "usage: $0 <dir>" >&2; exit 64; }
dir="$1"

pins="${PIN_FILE:-$(dirname "${BASH_SOURCE[0]}")/dependency-pins.yml}"
[[ -f "${pins}" ]] || { echo "fetch-provider-sim: no pin file: ${pins}" >&2; exit 1; }

repo=$(awk '/provider_sim:/{f=1; next} f && /repository:/{print $2; exit}' "${pins}")
ref=$(awk '/provider_sim:/{f=1; next} f && /ref:/{print $2; exit}' "${pins}")
if [[ -z "${repo}" || -z "${ref}" ]]; then
    echo "Failed to resolve provider pin from .ci/dependency-pins.yml" >&2
    exit 1
fi
echo "Using provider pin: ${repo}@${ref}" >&2

mkdir -p "${dir}"
# A download can fail on a network fault, so it is tried three times; --clobber
# replaces whatever a failed attempt wrote. Only a 404 from the API blames the
# pin. gh's own "release not found" does not mean that: `gh release` also looks
# for a draft of that name, and reports finding none even when its request for
# the published release failed.
attempt=1
until gh release download "${ref}" -R "${repo}" -D "${dir}" --clobber \
    --pattern '*-linux-x86_64.tar.gz' --pattern SHA256SUMS >&2; do
    lookup=$(gh api --include --silent "repos/${repo}/releases/tags/${ref}") || true
    if [[ "${lookup%%$'\n'*}" =~ ^HTTP/[0-9.]+\ 404 ]]; then
        echo "::error::No release ${ref} in ${repo}; the provider_sim pin in .ci/dependency-pins.yml must name a release tag" >&2
        exit 1
    fi
    if [[ ${attempt} -eq 3 ]]; then
        echo "::error::Could not download release ${ref} of ${repo} in ${attempt} attempts; gh's errors are above" >&2
        exit 1
    fi
    echo "Download of ${ref} failed (attempt ${attempt} of 3); retrying" >&2
    sleep $((attempt * 5))
    attempt=$((attempt + 1))
done

# Exactly one tarball, so the extract below cannot take a stray match.
shopt -s nullglob
tarballs=("${dir}"/*-linux-x86_64.tar.gz)
shopt -u nullglob
if [[ ${#tarballs[@]} -ne 1 ]]; then
    echo "::error::Expected one *-linux-x86_64.tar.gz in release ${ref} of ${repo}, found ${#tarballs[@]}" >&2
    exit 1
fi

(cd "${dir}" && sha256sum --check --ignore-missing --strict SHA256SUMS >&2)
tar -xzf "${tarballs[0]}" -C "${dir}"

exe="${dir}/bin/anolis-provider-sim"
if [[ ! -x "${exe}" ]]; then
    echo "Provider executable not found: ${exe}" >&2
    exit 1
fi
echo "${exe}"

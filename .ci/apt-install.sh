#!/usr/bin/env bash
# apt-install.sh — install packages on a CI runner, with a limit on the
# download (#1235).
#
#   apt-install.sh <package>...
#
# `apt-get update` once hung for 50 minutes, until the job's limit ended it.
# A try, the index and the packages together, gets 180 seconds, and one that
# fails or runs over is made once more. The longest seen to succeed took 118
# seconds. Two tries, each with up to 10 seconds more to end, take about 380 of
# the step's 480 (timeout-minutes: 8), so the error below comes before that limit.
#
# Only a download is ever stopped, never dpkg, so no package is left half
# configured. What a stopped apt-get leaves does not hinder the second try: its
# locks end with its process, and it resumes partial files. The install comes
# after, from the downloaded files; only the step's timeout-minutes limits it.
#
# APT_LIMIT overrides the 180 seconds; it exists for the tests.
set -euo pipefail

[[ $# -ge 1 ]] || { echo "usage: $0 <package>..." >&2; exit 64; }
limit="${APT_LIMIT:-180}"

# timeout runs under sudo, not around it: sudo runs as root, so a timeout run by
# this user may not signal it. apt-get is timeout's own child, so timeout does
# not return, and the second try does not start, before apt-get has ended.
# A command gets what is left of its try, but at least a second: 0 is no limit.
limited() {
    local left=$((deadline - SECONDS))
    sudo timeout -k 10 "$((left > 0 ? left : 1))" apt-get "$@"
}

download() { limited update && limited install -y --download-only "$@"; }

for attempt in 1 2; do
    rc=0
    deadline=$((SECONDS + limit))
    download "$@" || rc=$?
    case "${rc}" in
        0) break ;;
        124 | 137) why="ran over ${limit} seconds and was stopped" ;;
        *) why="failed (exit ${rc})" ;;
    esac
    if [[ ${attempt} -eq 2 ]]; then
        echo "::error::The package download ${why}, on the second try too; apt-get's output is above"
        exit 1
    fi
    echo "::warning::The package download ${why}; trying once more"
done

sudo apt-get install -y --no-download "$@"

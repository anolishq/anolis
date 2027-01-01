#!/usr/bin/env bash
# apt-install.sh — install packages on a CI runner, with a limit on the
# download (#1235).
#
#   apt-install.sh <package>...
#
# `apt-get update` once hung for 50 minutes, until the job's limit ended it.
# Each command that downloads gets 150 seconds, and a download that fails or
# runs over is tried once more. The longest seen to succeed took 103 seconds.
#
# Only a download is ever stopped, never dpkg, so no package is left half
# configured. What a stopped apt-get leaves does not hinder the second try: its
# locks end with its process, and it resumes partial files. The install comes
# after, from the downloaded files; only the step's timeout-minutes limits it.
#
# APT_LIMIT overrides the 150 seconds; it exists for the tests.
set -euo pipefail

[[ $# -ge 1 ]] || { echo "usage: $0 <package>..." >&2; exit 64; }
limit="${APT_LIMIT:-150}"

# timeout runs under sudo, not around it: sudo runs as root, so a timeout run by
# this user may not signal it. apt-get is timeout's own child, so timeout does
# not return, and the second try does not start, before apt-get has ended.
limited() { sudo timeout -k 10 "${limit}" apt-get "$@"; }

download() { limited update && limited install -y --download-only "$@"; }

for attempt in 1 2; do
    rc=0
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

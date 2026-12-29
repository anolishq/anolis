#!/usr/bin/env bash
# Fail a pull request that changes core/, tools/ or schemas/ and does not
# touch CHANGELOG.md, unless it carries the no-changelog label (#931).
#
# Usage: require-changelog-entry.sh [commit]
#
# Reads what <commit> changes against its first parent. The default, HEAD, is
# the merge commit GitHub makes for a pull request, and its first parent is
# the base branch. A checkout of one commit has no parent and fails.
#
# Needs PR_AUTHOR and PR_NUMBER, plus GH_TOKEN (pull-requests: read) and
# GH_REPO to read the labels. It reads them when it runs, not from the event:
# a re-run job gets the event of the first run, without a label added since.
set -euo pipefail

: "${PR_AUTHOR:?PR_AUTHOR is required}"
: "${PR_NUMBER:?PR_NUMBER is required}"

commit="${1:-HEAD}"
label="no-changelog"

changed() { git diff --name-only "${commit}^1" "${commit}" -- "$@"; }

# The account that opened the pull request. No person can have this login:
# GitHub does not allow brackets in a user name.
if [[ "${PR_AUTHOR}" == "renovate[bot]" ]]; then
    echo "No changelog entry needed: Renovate opened this pull request"
    exit 0
fi

files=$(changed :/core/ :/tools/ :/schemas/)
if [[ -z "${files}" ]]; then
    echo "No changelog entry needed: nothing under core/, tools/ or schemas/ changed"
    exit 0
fi

changelog=$(changed :/CHANGELOG.md)
if [[ -n "${changelog}" ]]; then
    echo "CHANGELOG.md is changed"
    exit 0
fi

if ! labels=$(gh api "repos/${GH_REPO:?GH_REPO is required}/pulls/${PR_NUMBER}" --jq '.labels[].name'); then
    echo "::error::Could not read the labels of #${PR_NUMBER}. Re-run this job."
    exit 1
fi
if grep -Fxq -- "${label}" <<< "${labels}"; then
    echo "No changelog entry needed: the pull request has the ${label} label"
    exit 0
fi

echo "Changed without a changelog entry:"
printf '  %s\n' "${files//$'\n'/$'\n'  }"
echo "::error::This pull request changes core/, tools/ or schemas/ but not CHANGELOG.md. Add an entry under [Unreleased]. If nothing a user can see changes, add the ${label} label instead (or ask a maintainer for it), wait for the run to finish and choose 'Re-run failed jobs'."
exit 1

#!/usr/bin/env bash
# Refuse a release unless Extended Checks and Hardening passed on its commit.
#
# Neither workflow runs on pull requests: they run on each push to main, every
# night and on demand. A tag is released only when both have a successful run
# at the tagged commit. Each workflow is reported as passed, still running,
# failed or missing; any but passed fails the job, after both are reported.
#
# A push to main that changes only paths-ignored files (docs, Markdown,
# tools/...) starts neither workflow, so a tag on that commit has no run. Run
# both on the tag, then re-run the release once they pass:
#   gh workflow run extended.yml --ref <tag>
#   gh workflow run hardening.yml --ref <tag>
#
# Needs GH_TOKEN (actions: read), GH_REPO and SHA (the full commit id).
set -euo pipefail

: "${GH_REPO:?GH_REPO is required}"
: "${SHA:?SHA is required}"

workflows=("extended.yml:Extended Checks" "hardening.yml:Hardening")
failed=0

for entry in "${workflows[@]}"; do
    file="${entry%%:*}"
    name="${entry#*:}"

    # A failed query fails the gate: no answer is not a pass.
    if ! runs=$(gh api "repos/${GH_REPO}/actions/workflows/${file}/runs?head_sha=${SHA}&per_page=100"); then
        echo "::error::${name}: the runs at ${SHA} could not be listed"
        failed=1
        continue
    fi

    passed=$(jq -r '[.workflow_runs[] | select(.status == "completed" and .conclusion == "success")] | first | .html_url // empty' <<< "${runs}")
    running=$(jq -r '[.workflow_runs[] | select(.status != "completed")] | first | .html_url // empty' <<< "${runs}")
    latest=$(jq -r '.workflow_runs | first | if . then "\(.conclusion) \(.html_url)" else empty end' <<< "${runs}")

    if [[ -n "${passed}" ]]; then
        echo "${name}: passed at ${SHA} (${passed})"
    elif [[ -n "${running}" ]]; then
        echo "::error::${name}: still running at ${SHA} (${running}). Re-run this release once it passes."
        failed=1
    elif [[ -n "${latest}" ]]; then
        echo "::error::${name}: failed at ${SHA}, latest run ${latest}. Fix it and tag a new commit, or re-run it and then this release."
        failed=1
    else
        echo "::error::${name}: no run at ${SHA}. A push changing only ignored paths starts none: run 'gh workflow run ${file} --ref ${GITHUB_REF_NAME:-<tag>}', then re-run this release once it passes."
        failed=1
    fi
done

exit "${failed}"

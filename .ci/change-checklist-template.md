# Change Completion Checklist

Use this checklist in implementation PRs for build/dependency/CI policy changes.

## Required

- [ ] Scope implemented exactly as proposed
- [ ] Exit criteria verified
- [ ] Required docs updated
- [ ] Required CI lanes green on target path
- [ ] Rollback path validated
- [ ] Follow-on preconditions confirmed

## Replacing a legacy path (when applicable)

- [ ] Old path removed in this change, or kept and marked
  `DEPRECATED(remove-in: X.Y.Z)` where the organization's deprecation rule
  requires it ("Deprecation and breaking changes" in `anolishq/.github`'s
  `CONTRIBUTING.md`)
- [ ] Changelog entry starts with **Breaking** if anything was removed

## Traceability

- [ ] Related pins updated (`.ci/dependency-pins.yml`)
- [ ] Rationale/changelog notes included

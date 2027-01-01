# Dependency, Build, and CI Governance

Anolis uses:

- **vcpkg** (manifest mode) for C++ dependencies
- **uv** (`pyproject.toml` `dev` extra, locked by `uv.lock`, installed with `uv sync --locked --extra dev`) for Python tooling/tests

This document defines governance for dependency pinning, CI lanes, presets, and cross-repo compatibility.

## vcpkg Policy

1. **Single baseline source**: `vcpkg-configuration.json` is canonical.
2. **No `builtin-baseline`** in manifests.
3. **Lockfile pinning not planned**: the baseline SHA is the lock (org decision in anolishq/.github#93).
4. **Determinism source**: pinned baseline + reviewed `vcpkg.json` changes.

## Cross-Repo Pinning and Compatibility

Anolis tracks provider/runtime compatibility in `.ci/dependency-pins.yml`, the
refs the compatibility lanes consume.

Rules:

1. Compatibility lane must consume pinned refs, never floating `main`.
2. Pin changes require rationale and date.
3. The `provider_sim` ref must be a release tag. The lane downloads that
   release's `linux-x86_64` tarball and checks it against the release's
   `SHA256SUMS`; it does not build the provider.

## Version Numbering Policy (Cross-Repo)

- `anolis`, `anolis-provider-sim`, `fluxgraph`, and `anolis-protocol` version independently using **SemVer** (`MAJOR.MINOR.PATCH`).
- Public contract/build-surface changes require version-bump decision + changelog note.
- For anolis, a change is breaking when it changes a default, removes or
  changes something the documentation, the published schemas or the OpenAPI
  file state, or makes an existing config, behaviour tree, install or client
  behave differently. That holds even where no document described the old
  behaviour. Newly refusing a value or request that used to work is breaking,
  in a schema as in the runtime.
- These are fixes, not breaking changes:
  - making the runtime do what a document already said;
  - correcting a document to say what the runtime already does;
  - refusing a value or request that a document already ruled out;
  - refusing one that is unsafe, even if a document allowed it.
- Before 1.0, breaking bumps MINOR (0.1.x to 0.2.0) and anything else bumps
  PATCH, new features and fields included. From 1.0, breaking bumps MAJOR,
  features bump MINOR and fixes bump PATCH.
- Each release's upgrade notes name what changed for existing users, new
  refusals included.
- Releases 0.2.0 to 0.18.0 used a broader rule without those exceptions. The
  changelog entries that cite this document mean that rule.
- The changelog entry comes in the same pull request as the change. CI fails a
  pull request that touches `core/`, `tools/` or `schemas/` and not
  `CHANGELOG.md`. If nothing a user can see changes (a refactor, a comment, a
  test), add the `no-changelog` label, or ask a maintainer for it. If the check
  has already failed, add the label, wait for the run to finish and choose
  "Re-run failed jobs": that runs only the jobs that failed and `ok`. The check
  does not read the entry, so whether it is complete is for review. It passes
  every pull request Renovate opens. When Renovate updates something a user can
  notice, such as the anolis-telemetry-export version that `install.sh` installs,
  add the entry by hand.

### What anolis 1.0.0 requires

anolis stays 0.x until all three are released or ship in 1.0.0 itself:

1. The control kernel is extracted from the runtime: steps 1 to 15 of the
   [kernel RFC](rfcs/kernel.md)
   ([#1009](https://github.com/anolishq/anolis/issues/1009)).
2. Stage 3 of the [controller-loss RFC](rfcs/controller-loss.md) is in
   ([#989](https://github.com/anolishq/anolis/issues/989)), with
   `safety.on_shutdown`. Its default changes what an orderly stop does in
   every project, so it lands before 1.0.
3. The HTTP API is frozen as `/v1`.

Stage 5 is not required. Once providers have adopted controller-loss, the
default of `controller_loss.policy` moves from `observe` to `preferred`. If
that happens after 1.0, it is a major release.

The other repositories keep their own version lines. `anolis-protocol` stays
1.x, since the controller-loss messages are additive. Providers and provider
SDKs reach 1.0 separately, after they adopt controller-loss
([#991](https://github.com/anolishq/anolis/issues/991)).

## CI Lane Tiers

- **Required PR lanes**: the `ok` job in the CI workflow gates the changelog entry, formatting, Python lint/type, UI/runtime contracts
  (runtime HTTP, machine profile, telemetry), shell tests, observability, docs, version-sync, clang-tidy on changed lines,
  the provider-compat lane (which runs the Python integration and scenario tests, excluding those marked stress or slow, and the recorded behaviour), ThreadSanitizer, and core build/test matrix lanes (Linux x64 strict and no-automation, Linux ARM64 strict, Windows x64 strict). Windows x64
  no-automation runs on `main` only; a CI failure on `main` opens a `ci-main` issue like the extended lanes do.
- **Merge queue**: PRs merge to `main` through a merge queue, set by anolishq/.github's
  `scripts/apply-branch-protection.sh`. A PR need not be up to date with `main`: the queue tests it merged onto the
  latest `main`, runs the CI workflow on that (`merge_group`), and merges once `ok` passes. Clang-tidy and the
  `main`-only lanes do not run in the queue, and neither does the changelog check, which needs a pull request. The TLA+ model
  check runs in the queue only when the change touches what it reads; on `main` it always runs. Queue a PR with
  auto-merge (`gh pr merge --auto`); the queue squashes.
- **Advisory lanes**: optional non-blocking lanes may be added as needed.
- **Extended lanes** (outside the required `ok` gate): sanitizer (ASan/UBSan), coverage, valgrind and fuzz run
  through `extended.yml` and `hardening.yml` on each push to `main` (path-filtered), nightly at 01:30 UTC and on
  `workflow_dispatch`, not on pull requests. Runs on `main` are never cancelled.
  When one of them fails on a push to or the nightly run of `main`, the run opens an issue labelled `ci-main` titled
  `main: <workflow> failed`, or comments on the one already open; close it once `main` is green again.
- **Release gate**: `release.yml` builds and publishes nothing for a `v*` tag until Extended Checks and Hardening
  both have a successful run at the tagged commit; its first job names each one that is missing, failed or still
  running. Tag after both have passed on the commit. If one is still running, re-run the release once it passes. A
  push that changed only ignored paths starts neither, so that commit has no run: run
  `gh workflow run extended.yml --ref <tag>` and `gh workflow run hardening.yml --ref <tag>`, then re-run the
  release's failed jobs once both pass.
- **Upgrade walk**: `install-walk.yml`'s `walk next` jobs upgrade a host from the latest release to the runtime the
  commit builds, and back, on x86_64 and arm64. A pull request runs them only when it changes `tools/install.sh`,
  `tests/e2e/` or that workflow, so before a tag run `gh workflow run install-walk.yml --ref main` and tag once it
  passes on that commit. After a release, move `released`, and the project and
  configs beside it, in `tests/e2e/install-walk.sh`.
- **Release binary checks**: the CI lanes that build what a release ships, and the release jobs, run
  `.ci/check-minimum-os.sh` and `.ci/check-hardening.sh` on the binary before packing it. The hardening comes from the
  defaults of the build image's GCC, so a build elsewhere, on Debian for example, can lack some of it.
- **Periodic lanes**: weekly: the restart-churn soak (Sundays), dependency-scan and metrics (Mondays); metrics also runs
  on every push to `main`.

Promotion rule:

- Advisory lane can be promoted to required only after **10 consecutive green default-branch runs** and an explicit promotion PR.

## Replacing a Legacy Path

A legacy build, test or CI path is replaced in one change: the organization's
deprecation rule ("Deprecation and breaking changes" in `anolishq/.github`'s
`CONTRIBUTING.md`) applies, and an old path is kept only where it says.

## Preset Baseline and Exception Policy

Shared preset naming baseline:

- `dev-debug`, `dev-release`, `ci-linux-release`, `ci-windows-release`
- Specialized where supported: `ci-asan`, `ci-ubsan`, `ci-tsan`, `ci-coverage`
- Architecture extension: `ci-linux-arm64-release` (base) and `ci-linux-arm64-release-strict`, which the ARM64 CI and release lanes run.
- Repo-specific extensions: `*-strict` and `*-no-automation` variants (core build/test matrix), `ci-linux-compat`
  (provider compatibility lane), `ci-fuzz` (hardening fuzz lane).

Rules:

1. CI jobs should call named presets directly.
2. CI-only deviations must be explicit and documented.
3. Repo-specific extension presets are allowed if documented (for example feature-specific lanes).
4. Every preset must have an active owner/use-case (CI lane, script default, or documented workflow); remove unreferenced presets.

Contributor quick check:

```bash
cmake --list-presets
ctest --list-presets
```

On Windows local development, use `dev-windows-*` presets (MSVC toolchain).

## Pin Bump Process (Compatibility Lane)

When updating runtime/provider compatibility pins:

1. Update `.ci/dependency-pins.yml` (`provider_sim.ref`, `updated_utc`, `rationale`).
2. Run `anolis-provider-compat` lane against the new pin.
3. Merge only when required lanes and compatibility lane are green.

## Current C++ Dependencies

| Package              | Purpose                                 |
| :------------------- | :-------------------------------------- |
| **protobuf**         | Serialization format for ADPP protocol. |
| **yaml-cpp**         | Parsing runtime/provider YAML config.   |
| **cpp-httplib**      | Embedded HTTP server and HTTP client.   |
| **nlohmann-json**    | JSON handling.                          |
| **behaviortree-cpp** | Automation engine.                      |
| **gtest**            | Unit testing framework.                 |
| **openssl**          | TLS for cpp-httplib; SHA-256 hashing.   |

## Update Workflow (Summary)

1. Update dependency refs/policies in one PR.
2. Validate required lanes and compatibility lane.
3. Add a changelog note.
4. Merge only after lane tier and rollout rules are satisfied.

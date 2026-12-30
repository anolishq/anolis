# Contract Validation

Contract checks run automatically in CI on pushes to `main` and on pull requests
that target `main`, unless the change touches only docs, Markdown files or images.
Checks that need a runtime binary also skip changes confined to `tools/`,
`tests/shell/`, `observability/` and `tests/observability/`.
To run any validator locally, invoke it directly from the repo root.

## Runtime config contracts

Requires a local runtime binary (`build/dev-release/core/anolis-runtime`):

```bash
python3 tests/contracts/runtime-config/validate-runtime-configs.py --runtime-bin build/dev-release/core/anolis-runtime
```

Enforces:

1. JSON Schema conformance across the runtime YAML configs matching `examples/**/anolis-runtime*.yaml`
2. Runtime loader acceptance via `anolis-runtime --check-config` on each file
3. Contract fixture sets (`valid`, `invalid/schema`, `invalid/runtime`)

## Machine profile contracts

```bash
python3 tests/contracts/machine-profile/validate-machine-profiles.py
```

Enforces:

1. Machine profile schema conformance
2. Referenced file existence
3. Referenced runtime profile compatibility

## Telemetry timeseries contracts

```bash
python3 tests/contracts/telemetry-timeseries/validate-telemetry-timeseries.py
```

Enforces:

1. `anolis_signal` telemetry row schema conformance
2. Fixture coverage for typed value fields and quality-only rows
3. Invalid fixture rejection

## Runtime HTTP contracts

```bash
# Structural + example checks (no binary needed)
python3 tests/contracts/runtime-http/validate-runtime-http-openapi.py
python3 tests/contracts/runtime-http/validate-runtime-http-examples.py
```

Enforces:

1. OpenAPI document shape and required `/v0` endpoint coverage
2. Internal `$ref` resolution
3. SSE media type on `/v0/events`
4. Example payload conformance from `tests/contracts/runtime-http/examples/manifest.yaml`

## Runtime HTTP live conformance

Requires both a runtime binary and a provider-sim binary:

```bash
python3 tests/contracts/runtime-http/validate-runtime-http-conformance.py \
  --runtime-bin build/dev-release/core/anolis-runtime \
  --provider-bin ../anolis-provider-sim/build/dev-release/anolis-provider-sim
```

Starts a live runtime fixture and validates responses against the OpenAPI schema,
including negative cases (400, 404, 503).

## Docs link check

Dead links in `docs/` and root markdown files are checked by the `docs` job
in `ci.yml` via `lycheeverse/lychee-action` (offline mode). No local tooling needed.

## Focused C++ tests

```bash
ctest --test-dir build/dev-release --output-on-failure -R "ConfigTest|RuntimeOwnershipValidationTest"
```

Covers runtime YAML parsing, restart-policy validation, automation config
handling, and ownership-claim invariants.

## Controller benchmark

```bash
cmake --preset dev-release -DANOLIS_BUILD_BENCHMARKS=ON
cmake --build --preset dev-release --target controller_benchmark
build/dev-release/tests/benchmark/controller_benchmark
```

Prints what a call, a refused call, a read and a poll cost the controller itself,
in allocations, bytes and time, with 1, 16 and 64 devices and no I/O. Compare the
times only between runs on the same idle machine.

With `--check` it fails when an operation makes more or fewer allocations than
`tests/benchmark/controller_benchmark.cpp` expects. The strict Linux lane runs
that, and the counts hold for its toolchain. A change that moves one updates it in
the same PR.

## Recorded behaviour

```bash
uv run pytest tests/recording --runtime build/ci-linux-release/core/anolis-runtime
```

Takes a scripted machine through fixed runs, in about 13 s, and compares the HTTP
replies, the events a client sees and what the provider is asked for with the
files in `tests/recording/golden/`. CI runs it on Linux only. It needs the runtime
and the `scripted_provider` target from the same build, and no provider-sim.

The same command also checks, in about 7 s, what a failed `POST /v0/call` says
about whether the call may have run, against the provider's own log. In about
13 s more it checks that run data nested too deeply is refused or skipped.

A change that means to alter behaviour runs it once more with `--record` and
commits the new files, so the review shows what changed for a client.

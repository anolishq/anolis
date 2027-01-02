# Runtime HTTP Baseline

Status: Locked.

## Purpose

Freeze implemented `/v0` HTTP behavior so OpenAPI, examples, and conformance tests stay aligned with runtime handlers.

## Canonical Artifacts

1. Route registration: `core/http/server.cpp`
2. Handlers: `core/http/handlers/*.cpp`
3. OpenAPI contract: `schemas/http/runtime-http.openapi.v0.yaml`
4. Example fixtures: `tests/contracts/runtime-http/examples/`
5. Validators:
   - `tests/contracts/runtime-http/validate-runtime-http-openapi.py`
   - `tests/contracts/runtime-http/validate-runtime-http-examples.py`
   - `tests/contracts/runtime-http/validate-runtime-http-conformance.py`

## Locked Behavior Summary

### Route Inventory

1. `GET /v0/runtime/status`
2. `GET /v0/providers/health`
3. `GET /v0/devices`
4. `GET /v0/devices/{provider_id}/{device_id}/capabilities`
5. `GET /v0/state`
6. `GET /v0/state/{provider_id}/{device_id}`
7. `POST /v0/call`
8. `GET /v0/mode`
9. `POST /v0/mode`
10. `GET /v0/parameters`
11. `POST /v0/parameters`
12. `GET /v0/automation/tree`
13. `GET /v0/automation/status`
14. `GET /v0/events` (SSE)
15. `OPTIONS /v0/call`
16. `OPTIONS /v0/.*`
17. `POST /v0/estop`
18. `POST /v0/estop/clear`
19. `GET /v0/telemetry/status`
20. `POST /v0/runs`
21. `GET /v0/runs`
22. `GET /v0/runs/{run_id}`
23. `POST /v0/runs/{run_id}/close`
24. `POST /v0/runs/{run_id}/events`
25. `GET /v0/runs/{run_id}/events`

### Semantics Anchors

1. `/v0/call` requires `function_id` (no function-name dispatch in request body). Its `200` response always carries `results`, empty when the provider returned none. Every error reply the handler sends carries `may_have_run`, `false` only when the call did not reach the provider.
2. `/v0/state` returns only devices with cached state entries.
3. `/v0/state/{provider_id}/{device_id}` supports repeated `signal_id` filter params.
4. `/v0/providers/health` always returns a `supervision` object.
5. `/v0/providers/health` device entries always carry `type_version` and
   `descriptor_tags`, passed through verbatim from the provider's inventory
   descriptor — the runtime interprets no key in them. Both are present but
   empty (`""` / `{}`) when the provider declared no identity, and for devices
   the provider reports but the registry does not carry, since no descriptor
   exists for those. Bounded on ingest: at most 32 tags (the first 32 by
   key), keys longer than 128 bytes dropped, and values truncated to 128
   **bytes** on a UTF-8 character boundary, so a truncated value is still
   valid UTF-8.
6. `/v0/events` currently emits:
   - `state_update`, `device_availability`, `mode_change`, `parameter_change`, `automation_fault`, `automation_call_failed`, `device_removed`, `stop_chain_change`, `stop_chain_mismatch`.
   - The OpenAPI check (`validate-runtime-http-openapi.py`) fails when the event names in the `/v0/events` description are not exactly those `core/http/handlers/state_handlers.cpp` sends.
   - A quality change arrives as a `state_update` carrying the new `quality`, also when the value stays the same.
7. `/v0/automation/status` always carries `preflight`: what in the
   automation definition does not fit the machine. At most 64 findings are listed;
   `finding_count` counts all. It is worked out per request from the inventory
   in force, waits for no provider, and never refuses `AUTO`.
8. The `200` of `POST /v0/mode` always carries `failed_actions`: this
   request's own hook calls that did not succeed, those refused or held by the
   e-stop latch included. It is `[]` when there are none, which does not show that
   the outputs are off.
9. The `200` of `POST /v0/estop` always carries `failed_actions`: the `FAULT` hook
   calls this stop made that did not succeed. It is `[]` when there are none. A
   hook call that the stop's own plan makes too is in `actions` only, where each call of
   the plan has one entry, also when it is sent again after a hook's. Every
   entry that did not succeed, there, in `actions` and in `failed_actions` of
   `startup_safe_state` and `estop.background_calls`, carries `may_have_run`, with the
   meaning it has in the error reply of `POST /v0/call`.
10. `estop.background_calls` of `/v0/runtime/status` is present once a stop made calls
   that no reply waits for. `of` and `state` can get new values, so a client
   must accept one it does not know. `left_to_reassert` in it is present only when a
   device was left to the re-assert of its return.
11. `called_later` of the `200` of `POST /v0/estop` is present when this stop calls
   devices only after the reply. Their calls are in `actions` and `failed_actions` as not
   made, and their outcome is in `estop.background_calls`.

## Validation Gates

1. OpenAPI structural validation:
   - `python3 tests/contracts/runtime-http/validate-runtime-http-openapi.py`
2. Example payload validation:
   - `python3 tests/contracts/runtime-http/validate-runtime-http-examples.py`
3. Live runtime conformance smoke:
   - `python3 tests/contracts/runtime-http/validate-runtime-http-conformance.py --runtime-bin <...> --provider-bin <...>`

All three also run from an extracted runtime-http bundle. The structural check
skips the event names there, since the runtime's source is not in the bundle.

## Drift Notes and Change Rule

1. Runtime implementation is authoritative when docs/spec disagree.
2. Contract changes require synchronized updates to:
   - handler behavior
   - OpenAPI
   - examples/manifest
   - validators/tests
   - this baseline
3. Keep `/v0/events` schema depth conservative; tighten only with matching runtime evidence.

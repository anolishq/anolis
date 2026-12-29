# Getting Started

## Prerequisites

- **Windows**: Visual Studio 2026 with C++ desktop development, CMake 4.2+
- **Linux**: GCC 13+, CMake 3.20+
- **vcpkg**: dependency management
- **Python 3**: test tooling
- **Git**: source control

## Install Dependencies

Linux (Debian/Ubuntu):

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build git curl zip unzip tar pkg-config python3 python3-pip
```

Windows (PowerShell):

```powershell
winget install Kitware.CMake
winget install Ninja-build.Ninja
winget install Git.Git
winget install Python.Python.3.12
```

Install Visual Studio 2026 (or Build Tools) with the `Desktop development with C++` workload.

Install vcpkg (Linux/macOS):

```bash
git clone https://github.com/microsoft/vcpkg.git "$HOME/vcpkg"
"$HOME/vcpkg/bootstrap-vcpkg.sh"
echo 'export VCPKG_ROOT="$HOME/vcpkg"' >> ~/.bashrc
export VCPKG_ROOT="$HOME/vcpkg"
test -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
```

Install vcpkg (Windows):

```powershell
git clone https://github.com/microsoft/vcpkg.git $env:USERPROFILE\vcpkg
& "$env:USERPROFILE\vcpkg\bootstrap-vcpkg.bat"
[Environment]::SetEnvironmentVariable("VCPKG_ROOT", "$env:USERPROFILE\vcpkg", "User")
$env:VCPKG_ROOT = [Environment]::GetEnvironmentVariable("VCPKG_ROOT", "User")
Test-Path "$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake"
```

## Quick Start (Preset-First)

Linux/macOS:

```bash
git clone https://github.com/anolishq/anolis.git
cd anolis
cmake --preset dev-release
cmake --build --preset dev-release --parallel
ctest --preset dev-release
./build/dev-release/core/anolis-runtime --config ./examples/anolis-runtime.yaml
```

Before launching, verify `providers[].command` paths in `examples/anolis-runtime.yaml` match your local platform/build outputs.

Windows (PowerShell):

```powershell
git clone https://github.com/anolishq/anolis.git
Set-Location anolis
cmake --preset dev-windows-release
cmake --build --preset dev-windows-release --parallel
ctest --preset dev-windows-release
.\build\dev-windows-release\core\Release\anolis-runtime.exe --config .\examples\anolis-runtime.yaml
```

For commissioning-managed systems, use
[`anolis-workbench`](https://github.com/anolishq/anolis-workbench) to prepare
runtime YAML and launch flows.

Use presets directly when needed:

```bash
cmake --list-presets
ctest --list-presets
```

## Runtime API Smoke Check

```bash
# List devices
curl -s http://127.0.0.1:8080/v0/devices | jq

# Read state
curl -s http://127.0.0.1:8080/v0/state/sim0/motorctl0 | jq
```

See [http-api.md](http-api.md) for full API details.

## Deploying to a real machine

This guide builds and runs from source. To provision an actual machine — a Pi on
a bench, with systemd and a pinned set of components — see
[deploy/README.md](deploy/README.md). Everything there routes through one engine,
`install.sh`, whether you reach it from the shell, the CLI wrapper, or the
workbench UI.

## Automation Quickstart

[`examples/automation/`](https://github.com/anolishq/anolis/tree/main/examples/automation)
is a complete example on the simulator: point `command` in its
`anolis-runtime.yaml` at your provider build and start the runtime on it from the
repository root. To enable automation in `examples/anolis-runtime.yaml` instead:

<!-- validate: runtime-config fragment -->

```yaml
automation:
  enabled: true
  behavior_tree: automation/temperature-ramp.xml
  parameters:
    - name: temp_setpoint
      type: double
      default: 25.0
      min: 10.0
      max: 50.0
```

If your machine has actuating outputs, you must also declare safe-state
`mode_transition_hooks` or the runtime will refuse `MANUAL -> AUTO`. This tree
heats `tempctl0`, so copy the hook and the `safety` block from
`examples/automation/anolis-runtime.yaml` — see
[automation.md](automation.md) and [safety.md](safety.md#manual-to-auto).

**Declare `safety.safe_state` as well.** These are two different declarations
for two different triggers: the hook above runs on an *autonomous* fault, while
`safety.safe_state` is what `POST /v0/estop` runs. Only the hook is required to
enter AUTO, so it is possible to satisfy the gate and still have a machine whose
software stop has no safe state of its own: it runs only the hook you just added,
when it matches the mode the stop was pressed in (in IDLE, only an
`after_transition` hook runs), and reports `safe_state_achieved: false`.
See [safety.md](safety.md#stop-categories-what-software-can-and-cannot-be).

Update a parameter at runtime:

```bash
curl -s -X POST http://127.0.0.1:8080/v0/parameters \
  -H "Content-Type: application/json" \
  -d '{"name": "temp_setpoint", "value": 30.0}' | jq
```

Switch to AUTO mode. The runtime starts in `IDLE`, and `AUTO` is reachable
only from `MANUAL`, so switch to `MANUAL` first:

```bash
curl -s -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode": "MANUAL"}' | jq
curl -s -X POST http://127.0.0.1:8080/v0/mode \
  -H "Content-Type: application/json" \
  -d '{"mode": "AUTO"}' | jq
```

## Next Steps

- For provider integration and safety contracts: [providers.md](providers.md)
- For runtime config details: [configuration.md](configuration.md)
- For contributor workflow: [CONTRIBUTING.md](https://github.com/anolishq/anolis/blob/main/CONTRIBUTING.md)

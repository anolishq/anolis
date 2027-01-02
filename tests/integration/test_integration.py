"""Pytest entrypoints for integration suites."""

from __future__ import annotations

import signal
import subprocess
import sys
from pathlib import Path

import pytest

from tests.integration import (
    authoring_guide_suite,
    blocked_write_suite,
    http_auth_suite,
    hung_provider_health_suite,
    process_cleanup_suite,
    provider_config_suite,
    signal_fault_injection_suite,
    signal_handling_suite,
    simulation_devices_suite,
    simulator_example_suite,
)
from tests.integration.automation_suite import (
    AUTOMATION_CHECKS,
    AutomationTester,
    assert_automation_disabled_returns_unavailable,
    assert_preflight_names_a_wrong_function,
    get_automation_status,
)
from tests.integration.concurrency_stress_suite import StressTestRunner
from tests.integration.controller_loss_suite import CONTROLLER_LOSS_CHECKS, ControllerLossTester
from tests.integration.core_suite import CORE_CHECKS, CoreFeatureTester
from tests.integration.device_loss_suite import DEVICE_LOSS_CHECKS, DeviceLossTester
from tests.integration.estop_suite import (
    ESTOP_CHECKS,
    FAULT_HOOK_CHECKS,
    STARTUP_CHECKS,
    EstopTester,
    FaultHookEstopTester,
    StartupSafeStateTester,
    check_missing_store_starts_latched,
)
from tests.integration.http_suite import HTTP_CHECKS, HttpGatewayTester
from tests.integration.provider_supervision_suite import SUPERVISION_CHECKS, SupervisionTester


@pytest.mark.integration
@pytest.mark.timeout(300)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    CORE_CHECKS,
    ids=[name for name, _ in CORE_CHECKS],
)
def test_core_suite(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = CoreFeatureTester(runtime_exe, provider_exe, timeout=integration_timeout, port=unique_port)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(300)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    HTTP_CHECKS,
    ids=[name for name, _ in HTTP_CHECKS],
)
def test_http_suite(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = HttpGatewayTester(runtime_exe, provider_exe, port=unique_port, timeout=integration_timeout)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    DEVICE_LOSS_CHECKS,
    ids=[name for name, _ in DEVICE_LOSS_CHECKS],
)
def test_device_loss_suite(
    runtime_exe: Path,
    provider_exe: Path,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = DeviceLossTester(runtime_exe, provider_exe, port=unique_port)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize(
    ("_check_name", "check_fn", "timeouts"),
    CONTROLLER_LOSS_CHECKS,
    ids=[name for name, _, _ in CONTROLLER_LOSS_CHECKS],
)
def test_controller_loss_suite(
    runtime_exe: Path,
    provider_exe: Path,
    unique_port: int,
    tmp_path: Path,
    _check_name: str,
    check_fn,
    timeouts: dict[str, int],
) -> None:
    tester = ControllerLossTester(runtime_exe, provider_exe, port=unique_port, directory=tmp_path, **timeouts)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.skipif(sys.platform == "win32", reason="freezes a provider with SIGSTOP")
def test_health_does_not_wait_for_a_frozen_provider(runtime_exe: Path, provider_exe: Path, unique_port: int) -> None:
    hung_provider_health_suite.check(runtime_exe, provider_exe, unique_port)


@pytest.mark.integration
@pytest.mark.timeout(360)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    ESTOP_CHECKS,
    ids=[name for name, _ in ESTOP_CHECKS],
)
def test_estop_suite(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = EstopTester(runtime_exe, provider_exe, port=unique_port, timeout=integration_timeout)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize(
    ("_check_name", "on_startup", "hook_function", "check_fn"),
    STARTUP_CHECKS,
    ids=[name for name, _, _, _ in STARTUP_CHECKS],
)
def test_startup_safe_state(
    runtime_exe: Path,
    provider_exe: Path,
    unique_port: int,
    _check_name: str,
    on_startup: str | None,
    hook_function: str | None,
    check_fn,
) -> None:
    tester = StartupSafeStateTester(
        runtime_exe, provider_exe, port=unique_port, on_startup=on_startup, hook_function=hook_function
    )
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize(
    ("_check_name", "tester_kwargs", "check_fn"),
    FAULT_HOOK_CHECKS,
    ids=[name for name, _, _ in FAULT_HOOK_CHECKS],
)
def test_estop_fault_hooks(
    runtime_exe: Path,
    provider_exe: Path,
    unique_port: int,
    _check_name: str,
    tester_kwargs: dict,
    check_fn,
) -> None:
    tester = FaultHookEstopTester(runtime_exe, provider_exe, port=unique_port, **tester_kwargs)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize("empty_mount_point", [False, True], ids=["missing", "empty-mount-point"])
def test_missing_data_store_starts_latched(
    runtime_exe: Path, provider_exe: Path, unique_port: int, tmp_path: Path, empty_mount_point: bool
) -> None:
    check_missing_store_starts_latched(runtime_exe, provider_exe, unique_port, tmp_path, empty_mount_point)


@pytest.mark.integration
@pytest.mark.timeout(360)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    AUTOMATION_CHECKS,
    ids=[name for name, _ in AUTOMATION_CHECKS],
)
def test_automation_suite(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = AutomationTester(runtime_exe, provider_exe, port=unique_port, timeout=integration_timeout)
    try:
        tester.start_runtime()
        check_fn(tester)
    finally:
        tester.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(360)
def test_automation_disabled_mode_api(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
) -> None:
    assert_automation_disabled_returns_unavailable(
        runtime_exe,
        provider_exe,
        port=unique_port,
        timeout=integration_timeout,
    )


@pytest.mark.integration
@pytest.mark.timeout(360)
def test_automation_preflight_names_a_wrong_function(
    runtime_exe: Path, provider_exe: Path, integration_timeout: float, unique_port: int, tmp_path: Path
) -> None:
    assert_preflight_names_a_wrong_function(runtime_exe, provider_exe, unique_port, tmp_path, integration_timeout)


@pytest.mark.integration
@pytest.mark.timeout(360)
def test_auto_refused_without_safe_state_hooks(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
) -> None:
    # Refuse-hookless gate: automation with actuating outputs but no
    # mode_transition_hooks must not be able to enter AUTO, while manual control
    # stays available.
    tester = AutomationTester(
        runtime_exe,
        provider_exe,
        port=unique_port,
        timeout=integration_timeout,
        with_safe_state_hooks=False,
    )
    try:
        tester.start_runtime()
        tester.set_mode("MANUAL")
        tester._wait_for_mode("MANUAL")

        result = tester.set_mode("AUTO")
        assert result.get("status", {}).get("code") == "FAILED_PRECONDITION", result
        assert "mode_transition_hooks" in str(result), result

        # The runtime stays in MANUAL and manual actuation still works.
        assert tester.get_mode().get("mode") == "MANUAL"
        assert tester.manual_actuation_ok()
    finally:
        tester.cleanup()


@pytest.fixture
def simulator_example(
    runtime_exe: Path, provider_exe: Path, unique_port: int, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    simulator_example_suite.lay_out(tmp_path, provider_exe, unique_port)
    monkeypatch.chdir(tmp_path)
    example = simulator_example_suite.SimulatorExample(runtime_exe, provider_exe, http_port=unique_port)
    try:
        yield example
    finally:
        example.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize("check", simulator_example_suite.CHECKS)
def test_simulator_example(simulator_example: simulator_example_suite.SimulatorExample, check) -> None:
    check(simulator_example)


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize("function", ["set_setpoint", "set_mode"])
def test_simulator_example_check_catches_a_broken_tree(
    simulator_example: simulator_example_suite.SimulatorExample, tmp_path: Path, function: str
) -> None:
    simulator_example_suite.break_function(tmp_path, function)
    with pytest.raises(AssertionError, match="not reached: 30 C in closed mode"):
        simulator_example_suite.check_follows_parameter(simulator_example)


@pytest.mark.integration
@pytest.mark.timeout(60)
def test_simulator_example_checks_clean(
    simulator_example: simulator_example_suite.SimulatorExample, runtime_exe: Path
) -> None:
    for command in (
        ["./bin/anolis-provider-sim", "--check-config", "examples/automation/provider-sim.yaml"],
        [str(runtime_exe), "--check-config", str(simulator_example_suite.CONFIG)],
    ):
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        assert result.returncode == 0, result.stdout
        assert "Config valid" in result.stdout
        assert "[WARN]" not in result.stdout and "[ERROR]" not in result.stdout, result.stdout


@pytest.mark.integration
@pytest.mark.timeout(60)
def test_simulator_example_names_only_what_the_simulator_has(
    simulator_example: simulator_example_suite.SimulatorExample,
) -> None:
    simulator_example.begin()
    preflight = get_automation_status(simulator_example.base_url)["preflight"]
    assert preflight["findings"] == [] and preflight["finding_count"] == 0, preflight
    # One set_setpoint takes its arguments from the tree; the other calls spell them out.
    assert preflight["not_checked"] == {"calls": 0, "call_arguments": 1, "signals": 0}, preflight
    assert preflight["checked"]["calls"] == preflight["checked"]["call_arguments"] + 1 > 1, preflight
    assert preflight["checked"]["signals"] > 0, preflight


@pytest.mark.integration
@pytest.mark.timeout(60)
def test_snippets_that_name_the_example_tree_load(
    simulator_example: simulator_example_suite.SimulatorExample, runtime_exe: Path, tmp_path: Path
) -> None:
    failures = {}
    for config in simulator_example_suite.configs_from_snippets(tmp_path):
        command = [str(runtime_exe), "--check-config", str(config)]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        if result.returncode != 0:
            failures[config.name] = result.stdout.splitlines()[-1]
    assert not failures


@pytest.fixture
def guide_tree(
    runtime_exe: Path, provider_exe: Path, unique_port: int, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    simulator_example_suite.lay_out(tmp_path, provider_exe, unique_port)
    monkeypatch.chdir(tmp_path)
    runtime = authoring_guide_suite.GuideTree(runtime_exe, provider_exe, http_port=unique_port)
    try:
        yield runtime
    finally:
        runtime.cleanup()


@pytest.mark.integration
@pytest.mark.timeout(180)
@pytest.mark.parametrize(
    ("name", "check"), [(name, check) for name, checks in authoring_guide_suite.CHECKS.items() for check in checks]
)
def test_authoring_guide_tree(
    guide_tree: authoring_guide_suite.GuideTree, runtime_exe: Path, tmp_path: Path, name: str, check
) -> None:
    authoring_guide_suite.lay_out_page(tmp_path, authoring_guide_suite.PAGE.read_text(encoding="utf-8"), name)
    command = [str(runtime_exe), "--check-config", str(simulator_example_suite.CONFIG)]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
    assert result.returncode == 0, result.stdout
    check(guide_tree)


@pytest.mark.integration
@pytest.mark.parametrize("extra", authoring_guide_suite.UNRECOGNISED)
def test_authoring_guide_refuses_an_unrecognised_snippet(extra: str) -> None:
    page = authoring_guide_suite.PAGE.read_text(encoding="utf-8")
    authoring_guide_suite.trees(page)
    snippet, reason = authoring_guide_suite.UNRECOGNISED[extra]
    with pytest.raises(AssertionError, match=reason):
        authoring_guide_suite.trees(f"{page}\n{snippet}\n")


@pytest.mark.integration
@pytest.mark.timeout(360)
@pytest.mark.parametrize(
    ("_check_name", "check_fn"),
    SUPERVISION_CHECKS,
    ids=[name for name, _ in SUPERVISION_CHECKS],
)
def test_provider_supervision_suite(
    runtime_exe: Path,
    provider_exe: Path,
    integration_timeout: float,
    unique_port: int,
    _check_name: str,
    check_fn,
) -> None:
    tester = SupervisionTester(runtime_exe, provider_exe, integration_timeout, port=unique_port)
    check_fn(tester)


@pytest.mark.integration
@pytest.mark.timeout(360)
@pytest.mark.parametrize(
    "check",
    [
        provider_config_suite.test_missing_config_required,
        provider_config_suite.test_default_config_loads,
        provider_config_suite.test_multi_device_config,
        provider_config_suite.test_minimal_config,
        provider_config_suite.test_invalid_yaml_handling,
        provider_config_suite.test_unknown_device_type,
        provider_config_suite.test_fixture_configs_use_supported_simulation_keys,
    ],
)
def test_provider_config_suite(runtime_exe: Path, provider_exe: Path, unique_port: int, check) -> None:
    check(runtime_exe, provider_exe, unique_port)


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.parametrize(
    "check",
    [
        http_auth_suite.test_loopback_requires_token_by_default,
        http_auth_suite.test_explicit_exemption_still_exempts_and_warns,
        http_auth_suite.test_cross_origin_browser_client_with_auth,
        http_auth_suite.test_tokens_stay_private_when_influxdb_rejects_writes,
        http_auth_suite.test_tokens_stay_private_when_influxdb_fails,
        http_auth_suite.test_tokens_stay_private_when_influxdb_hangs_up,
    ],
)
def test_http_auth_suite(runtime_exe: Path, provider_exe: Path, unique_port: int, check) -> None:
    check(runtime_exe, provider_exe, unique_port)


@pytest.mark.integration
@pytest.mark.timeout(300)
@pytest.mark.parametrize(
    "check",
    [
        process_cleanup_suite.test_scoped_cleanup,
        process_cleanup_suite.test_cleanup_on_exception,
        process_cleanup_suite.test_double_cleanup,
        process_cleanup_suite.test_graceful_vs_force_kill,
    ],
)
def test_process_cleanup_suite(runtime_exe: Path, provider_exe: Path, unique_port: int, check) -> None:
    check(runtime_exe, provider_exe, unique_port)


@pytest.mark.integration
@pytest.mark.timeout(120)
@pytest.mark.skipif(not hasattr(signal, "SIGSTOP"), reason="freezes a provider with SIGSTOP")
@pytest.mark.parametrize("during", [False, True], ids=["stop_after_the_write", "stop_during_the_write"])
def test_a_large_call_to_a_frozen_provider(
    runtime_exe: Path, provider_exe: Path, unique_port: int, during: bool
) -> None:
    blocked_write_suite.check(runtime_exe, provider_exe, unique_port, stop_during_the_write=during)


@pytest.mark.integration
@pytest.mark.timeout(240)
@pytest.mark.parametrize(
    ("sig", "name"),
    [
        (signal.SIGINT, "SIGINT"),
        (signal.SIGTERM, "SIGTERM"),
    ],
    ids=["sigint", "sigterm"],
)
def test_signal_handling_suite(runtime_exe: Path, provider_exe: Path, unique_port: int, sig, name) -> None:
    signal_handling_suite.test_signal_handling(str(runtime_exe), str(provider_exe), sig, name, unique_port)


@pytest.mark.integration
@pytest.mark.timeout(60)
@pytest.mark.parametrize("sig", [signal.SIGINT, signal.SIGTERM], ids=["sigint", "sigterm"])
def test_stop_during_startup(runtime_exe: Path, provider_exe: Path, unique_port: int, tmp_path: Path, sig) -> None:
    signal_handling_suite.test_stop_during_startup(runtime_exe, provider_exe, sig, unique_port, tmp_path)


@pytest.mark.integration
@pytest.mark.timeout(300)
@pytest.mark.parametrize(
    "check",
    [
        simulation_devices_suite.test_device_discovery,
        simulation_devices_suite.test_relayio0,
        simulation_devices_suite.test_analogsensor0,
        simulation_devices_suite.test_fault_injection_clear,
        simulation_devices_suite.test_fault_injection_device_unavailable,
        simulation_devices_suite.test_fault_injection_call_latency,
        simulation_devices_suite.test_fault_injection_call_failure,
    ],
)
def test_simulation_devices_suite(runtime_factory, unique_port: int, check) -> None:
    fixture = runtime_factory(port=unique_port)
    check(fixture.base_url)


@pytest.mark.integration
@pytest.mark.timeout(180)
def test_signal_fault_injection_suite(runtime_factory, unique_port: int) -> None:
    fixture = runtime_factory(port=unique_port)
    signal_fault_injection_suite.test_signal_fault_injection(fixture.base_url)


@pytest.mark.integration
@pytest.mark.stress
@pytest.mark.slow
@pytest.mark.timeout(900)
def test_concurrency_stress_suite(runtime_exe: Path, provider_exe: Path, unique_port: int) -> None:
    runner = StressTestRunner(runtime_exe, provider_exe, num_clients=10, http_port=unique_port)
    runner.setup()
    runner.run_stress_test(num_restarts=100)

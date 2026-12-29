"""The machine the recording runs against: what its provider says, and the config.

Everything the provider answers is ADPP in protobuf's JSON form, which is what
scripted_provider reads.
"""

from __future__ import annotations

import copy
import json
import os
from pathlib import Path
from typing import Any

PROVIDER_ID = "rig"
TREE = Path(__file__).resolve().parent / "tree.xml"


def value(kind: str, held: Any) -> dict[str, Any]:
    """An ADPP Value. 64-bit integers are strings in protobuf's JSON form."""
    field = {
        "bool": "boolValue",
        "int64": "int64Value",
        "uint64": "uint64Value",
        "double": "doubleValue",
        "string": "stringValue",
        "bytes": "bytesValue",
    }[kind]
    return {"type": f"VALUE_TYPE_{kind.upper()}", field: str(held) if kind in ("int64", "uint64") else held}


def _signal(signal_id: str, kind: str, *, polled: bool = True, unit: str = "") -> dict[str, Any]:
    spec: dict[str, Any] = {"signalId": signal_id, "name": signal_id, "valueType": f"VALUE_TYPE_{kind.upper()}"}
    if polled:
        spec["pollHintHz"] = 10.0  # only hinted signals are polled
    if unit:
        spec["unit"] = unit
    return spec


def _arg(name: str, kind: str, *, required: bool = True, **limits: Any) -> dict[str, Any]:
    return {"name": name, "type": f"VALUE_TYPE_{kind.upper()}", "required": required, **limits}


def _function(function_id: int, name: str, category: str, args: list[dict[str, Any]], **policy: Any) -> dict[str, Any]:
    return {
        "functionId": function_id,
        "name": name,
        "description": f"{name} of the recorded machine",
        "policy": {"category": f"CATEGORY_{category}", **policy},
        "args": args,
    }


def _device(device_id: str, type_id: str, signals: list[Any], functions: list[Any]) -> dict[str, Any]:
    return {
        "device": {
            "deviceId": device_id,
            "providerName": "scripted-provider",
            "typeId": type_id,
            "typeVersion": "1",
            "label": f"The {type_id}",
            "address": f"script://{device_id}",
            "tags": {"line": "a"},
        },
        "capabilities": {"signals": signals, "functions": functions},
    }


DEVICES = [
    _device(
        "heater0",
        "heater",
        [
            _signal("temp", "double", unit="C"),
            _signal("on", "bool"),
            _signal("count", "int64"),
            _signal("total", "uint64"),
            _signal("label", "string"),
            _signal("raw", "bytes"),
            _signal("serial", "string", polled=False),
        ],
        [
            _function(1, "set_duty", "ACTUATE", [_arg("duty", "uint64", minUint64="0", maxUint64="100", unit="%")]),
            _function(
                2,
                "configure",
                "CONFIG",
                [
                    _arg("gain", "double", minDouble=0.0, maxDouble=2.0),
                    _arg("mode", "string", allowedValues=["slow", "fast"]),
                    _arg("offset", "int64", required=False, minInt64="-10", maxInt64="10"),
                    _arg("hold", "bool", required=False),
                ],
            ),
            _function(3, "read_id", "READ", []),
            _function(4, "service", "ACTUATE", [], allowedModes=["MANUAL"]),
            _function(5, "pulse", "ACTUATE", [_arg("level", "int64")], minIntervalMs=600000),
            _function(6, "broken", "CONFIG", []),
        ],
    ),
    _device(
        "pump0",
        "pump",
        [_signal("speed", "double", unit="rpm")],
        [_function(1, "set_speed", "ACTUATE", [_arg("rpm", "double", minDouble=0.0, maxDouble=500.0)])],
    ),
    _device("estop0", "estop", [_signal("open", "bool")], []),
]


def reading(signal_id: str, kind: str, held: Any, quality: str = "OK") -> dict[str, Any]:
    return {"signalId": signal_id, "value": value(kind, held), "quality": f"QUALITY_{quality}"}


SCRIPT: dict[str, Any] = {
    "devices": DEVICES,
    "reads": {
        "heater0": {
            "deviceId": "heater0",
            "values": [
                reading("temp", "double", 21.5),
                reading("on", "bool", False),
                reading("count", "int64", -3),
                reading("total", "uint64", 18446744073709551615),
                reading("label", "string", "idle \u00b0C"),
                reading("raw", "bytes", "AP9/"),
            ],
        },
        "pump0": {"deviceId": "pump0", "values": [reading("speed", "double", 0.0)]},
        "estop0": {"deviceId": "estop0", "values": [reading("open", "bool", False)]},
    },
    "calls": {
        "heater0/read_id": {"results": {"id": value("string", "H-0042"), "revision": value("uint64", 7)}},
        "heater0/broken": {"status": {"code": "CODE_INTERNAL", "message": "the part is broken"}},
    },
    "health": {
        "provider": {"state": "STATE_DEGRADED", "message": "bearing worn"},
        "devices": [
            {"deviceId": "heater0", "state": "STATE_OK", "metrics": {"retries": "2"}},
            {"deviceId": "pump0", "state": "STATE_FAULT", "message": "bearing worn"},
            {"deviceId": "estop0", "state": "STATE_OK"},
            {"deviceId": "valve0", "state": "STATE_UNREACHABLE", "message": "did not answer"},
        ],
    },
}


class Script:
    """The provider's script on disk. Each change replaces the file whole."""

    def __init__(self, path: Path):
        self.path = path
        self.content = copy.deepcopy(SCRIPT)
        self.write()

    def write(self) -> None:
        fresh = self.path.with_suffix(".new")
        fresh.write_text(json.dumps(self.content), encoding="utf-8")
        os.replace(fresh, self.path)

    def read_as(self, device: str, *values: dict[str, Any]) -> None:
        self.content["reads"][device] = {"deviceId": device, "values": list(values)}
        self.write()

    def fail_reads(self, device: str, code: str, message: str) -> None:
        self.content["reads"][device] = {"status": {"code": f"CODE_{code}", "message": message}}
        self.write()

    def restore_reads(self, device: str) -> None:
        self.content["reads"][device] = copy.deepcopy(SCRIPT["reads"][device])
        self.write()


def _hook(device: str, function: str, args: dict[str, Any], **when: Any) -> dict[str, Any]:
    handle = f"{PROVIDER_ID}/{device}"
    return {**when, "calls": [{"device_handle": handle, "function_name": function, "args": args}]}


# Only for the life that records it: a reading older than 1 s counts as a stop,
# which on a busy host can happen at any time.
STOP_CHAIN = {"status": {"signal": f"{PROVIDER_ID}/estop0/open"}, "devices": [f"{PROVIDER_ID}/heater0"]}


def config(
    provider: Path,
    script: Path,
    log: Path,
    port: int,
    data_dir: Path,
    *,
    stop_chain: bool = False,
    hooks: bool = True,
    influx_url: str = "",
) -> dict[str, Any]:
    settings: dict[str, Any] = {
        "runtime": {"name": "recording", "data_dir": data_dir.as_posix()},
        "http": {"enabled": True, "bind": "127.0.0.1", "port": port},
        "providers": [
            {
                "id": PROVIDER_ID,
                "command": provider.as_posix(),
                "args": ["--script", script.as_posix(), "--log", log.as_posix()],
                "timeout_ms": 5000,
                # A restart stays "recovering" for as long as a run takes.
                "restart_policy": {
                    "enabled": True,
                    "max_attempts": 3,
                    "backoff_ms": [100, 100, 100],
                    "success_reset_ms": 600_000,
                },
            }
        ],
        "polling": {"interval_ms": 100},
        "logging": {"level": "info"},
        "automation": {
            "enabled": True,
            "behavior_tree": TREE.as_posix(),
            "tick_rate_hz": 20,
            "manual_gating_policy": "BLOCK",
            "parameters": [
                {"name": "speed", "type": "double", "default": 120.0, "min": 0.0, "max": 500.0},
                {"name": "batch", "type": "int64", "default": 3},
                {"name": "marker", "type": "int64", "default": 0},  # set by the recorder, see its end()
                {"name": "enabled", "type": "bool", "default": True},
                {"name": "recipe", "type": "string", "default": "a", "allowed_values": ["a", "b"]},
            ],
            "mode_transition_hooks": {
                "before_transition": [_hook("pump0", "set_speed", {"rpm": 1.0}, to="FAULT", fail_on_error=False)],
                "after_transition": [
                    _hook("pump0", "set_speed", {"rpm": 2.0}, **{"from": "AUTO", "to": "MANUAL"}, fail_on_error=False)
                ],
            },
        },
        "safety": {
            "safe_state": {
                "setpoints": [
                    {
                        "device_handle": f"{PROVIDER_ID}/heater0",
                        "function_name": "set_duty",
                        "args": {"duty": 0},
                    }
                ],
                "zero_is_safe": True,
            },
        },
    }
    if not hooks:
        del settings["automation"]["mode_transition_hooks"]
    if influx_url:
        settings["telemetry"] = {
            "enabled": True,
            "health_interval_ms": 100,
            "influxdb": {"url": influx_url, "org": "test", "bucket": "test", "flush_interval_ms": 100},
        }
    if stop_chain:
        settings["safety"]["stop_chain"] = STOP_CHAIN
    return settings

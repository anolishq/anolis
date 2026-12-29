"""Bearer auth on loopback, through a running runtime.

With http.auth_enabled true, a request from this host needs the token unless
http.auth_exempt_loopback is set to true explicitly.
"""

from __future__ import annotations

import signal
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

import requests

from tests.support.runtime_fixture import RuntimeFixture

FAKE_TOKEN = "fake-test-token-not-a-secret"
FAKE_INFLUX_TOKEN = "fake-influx-token-not-a-secret"
STATUS = "/v0/runtime/status"


UI_ORIGIN = "http://ui.example.test"
OTHER_ORIGIN = "https://evil.example"
CORS_HEADERS = (
    "Access-Control-Allow-Origin",
    "Access-Control-Allow-Methods",
    "Access-Control-Allow-Headers",
    "Access-Control-Allow-Credentials",
)


def _config(provider_path: Path, port: int, *, exempt: bool | None, origins: list[str] | None = None) -> dict:
    fixture_config = Path(__file__).parent / "fixtures" / "provider-sim-default.yaml"
    http: dict = {
        "enabled": True,
        "bind": "127.0.0.1",
        "port": port,
        "auth_enabled": True,
        "auth_token": FAKE_TOKEN,
    }
    if exempt is not None:
        http["auth_exempt_loopback"] = exempt
    if origins is not None:
        http["cors_allowed_origins"] = origins
    return {
        "runtime": {},
        "http": http,
        "providers": [
            {
                "id": "sim0",
                "command": str(provider_path).replace("\\", "/"),
                "args": ["--config", str(fixture_config).replace("\\", "/")],
                "timeout_ms": 5000,
            }
        ],
        "polling": {"interval_ms": 500},
        "telemetry": {"enabled": False},
    }


def _bearer(token: str) -> dict[str, str]:
    return {"Authorization": f"Bearer {token}"}


def _start(
    runtime_path: Path,
    provider_path: Path,
    port: int,
    *,
    exempt: bool | None = None,
    origins: list[str] | None = None,
    config: dict | None = None,
) -> RuntimeFixture:
    fixture = RuntimeFixture(
        runtime_path,
        provider_path,
        http_port=port,
        config_dict=config or _config(provider_path, port, exempt=exempt, origins=origins),
    )
    assert fixture.start(), "Runtime failed to start"
    deadline = time.time() + 30.0
    while time.time() < deadline:
        assert fixture.is_running(), "Runtime exited:\n" + _output(fixture)
        try:
            if requests.get(f"{fixture.base_url}{STATUS}", headers=_bearer(FAKE_TOKEN), timeout=1.0).status_code == 200:
                return fixture
        except requests.exceptions.RequestException:
            pass
        time.sleep(0.2)
    fixture.cleanup()
    raise AssertionError("Runtime HTTP never answered 200 with the token")


def _output(fixture: RuntimeFixture) -> str:
    capture = fixture.get_output_capture()
    return capture.get_all_output() if capture is not None else "(no output capture)"


def test_loopback_requires_token_by_default(runtime_path: Path, provider_path: Path, port: int) -> None:
    fixture = _start(runtime_path, provider_path, port, exempt=None)
    try:
        url = f"{fixture.base_url}{STATUS}"
        no_token = requests.get(url, timeout=5.0)
        assert no_token.status_code == 401, f"loopback without a token: {no_token.status_code} {no_token.text}"
        assert no_token.headers.get("WWW-Authenticate") == "Bearer"

        wrong = requests.get(url, headers=_bearer("wrong-token"), timeout=5.0)
        assert wrong.status_code == 401, f"loopback with a wrong token: {wrong.status_code}"

        good = requests.get(url, headers=_bearer(FAKE_TOKEN), timeout=5.0)
        assert good.status_code == 200, f"loopback with the token: {good.status_code} {good.text}"

        output = _output(fixture)
        assert "auth_exempt_loopback" not in output, output
        assert FAKE_TOKEN not in output, "token leaked into the runtime log"
    finally:
        fixture.cleanup()


def test_explicit_exemption_still_exempts_and_warns(runtime_path: Path, provider_path: Path, port: int) -> None:
    fixture = _start(runtime_path, provider_path, port, exempt=True)
    try:
        resp = requests.get(f"{fixture.base_url}{STATUS}", timeout=5.0)
        assert resp.status_code == 200, f"exempt loopback without a token: {resp.status_code} {resp.text}"

        capture = fixture.get_output_capture()
        assert capture is not None, "no output capture"
        # A reply can arrive before the reader thread has taken the line.
        warned = capture.wait_for_pattern(r"WARN.*auth_exempt_loopback")
        output = _output(fixture)
        assert warned, "expected a startup WARN naming auth_exempt_loopback:\n" + output
        assert FAKE_TOKEN not in output, "token leaked into the runtime log"
    finally:
        fixture.cleanup()


def _header_lines(resp: requests.Response, name: str) -> list[str]:
    """Each line of a response header as sent; `resp.headers` joins repeats."""
    return list(resp.raw.headers.getlist(name))


def test_cross_origin_browser_client_with_auth(runtime_path: Path, provider_path: Path, port: int) -> None:
    """#460: a page on an allowed origin calls the authenticated runtime as a browser would."""
    fixture = _start(runtime_path, provider_path, port, exempt=None, origins=[UI_ORIGIN])
    try:
        base = fixture.base_url

        # The preflight carries no token and must not be refused for it.
        preflight = requests.options(
            f"{base}/v0/call",
            headers={
                "Origin": UI_ORIGIN,
                "Access-Control-Request-Method": "POST",
                "Access-Control-Request-Headers": "authorization, content-type",
            },
            timeout=5.0,
        )
        assert preflight.status_code == 204, f"preflight: {preflight.status_code} {preflight.text}"
        # requests reads no body on a 204; Content-Length is what was sent.
        assert preflight.headers.get("Content-Length") == "0", preflight.headers
        assert _header_lines(preflight, "Access-Control-Allow-Origin") == [UI_ORIGIN]
        assert len(_header_lines(preflight, "Access-Control-Allow-Methods")) == 1
        allow_headers = _header_lines(preflight, "Access-Control-Allow-Headers")
        assert len(allow_headers) == 1, allow_headers
        assert "authorization" in [h.strip().lower() for h in allow_headers[0].split(",")], allow_headers

        # The request the preflight allowed.
        good = requests.get(
            f"{base}/v0/devices",
            headers={"Origin": UI_ORIGIN, "Authorization": f"Bearer {FAKE_TOKEN}"},
            timeout=5.0,
        )
        assert good.status_code == 200, f"authenticated cross-origin GET: {good.status_code} {good.text}"
        assert "devices" in good.json()
        assert _header_lines(good, "Access-Control-Allow-Origin") == [UI_ORIGIN]

        # A refusal the page can read.
        refused = requests.get(f"{base}/v0/devices", headers={"Origin": UI_ORIGIN}, timeout=5.0)
        assert refused.status_code == 401, f"cross-origin GET without a token: {refused.status_code}"
        assert _header_lines(refused, "Access-Control-Allow-Origin") == [UI_ORIGIN]

        # Another origin's preflight is still refused, with nothing to act on.
        other = requests.options(
            f"{base}/v0/call",
            headers={"Origin": OTHER_ORIGIN, "Access-Control-Request-Method": "POST"},
            timeout=5.0,
        )
        assert other.status_code == 401, f"preflight from another origin: {other.status_code} {other.text}"
        assert other.json() == {"error": "unauthorized"}
        for name in CORS_HEADERS:
            assert name not in other.headers, f"{name}: {other.headers[name]}"

        # An OPTIONS that is not a preflight still needs the token.
        bare = requests.options(f"{base}/v0/call", headers={"Origin": UI_ORIGIN}, timeout=5.0)
        assert bare.status_code == 401, f"OPTIONS without Access-Control-Request-Method: {bare.status_code}"
    finally:
        fixture.cleanup()


class _FailingInflux:
    """An InfluxDB that answers every write with `status`, or hangs up when it is None."""

    def __init__(self, status: int | None):
        self.tokens: list[str | None] = []
        influx = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self) -> None:
                self.rfile.read(int(self.headers.get("Content-Length", 0)))
                influx.tokens.append(self.headers.get("Authorization"))
                if status is None:
                    self.close_connection = True
                    return
                body = b'{"code":"error","message":"refused by the test"}'
                self.send_response(status)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, format: str, *args: object) -> None:
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()


def _tokens_stay_private(
    runtime_path: Path, provider_path: Path, port: int, status: int | None, failure_logged: str
) -> None:
    influx = _FailingInflux(status)
    config = _config(provider_path, port, exempt=None)
    config["logging"] = {"level": "debug"}
    config["telemetry"] = {
        "enabled": True,
        "influxdb": {"url": influx.url, "token": FAKE_INFLUX_TOKEN, "flush_interval_ms": 200},
    }
    fixture = _start(runtime_path, provider_path, port, config=config)
    try:
        for headers in ({}, _bearer("wrong-token")):
            assert requests.get(f"{fixture.base_url}{STATUS}", headers=headers, timeout=5.0).status_code == 401

        capture = fixture.get_output_capture()
        assert capture is not None, "no output capture"
        assert capture.wait_for_marker(failure_logged, timeout=15), "no write failure logged:\n" + _output(fixture)
        assert influx.tokens[0] == f"Token {FAKE_INFLUX_TOKEN}", "the write did not carry the token"

        for path in (STATUS, "/v0/telemetry/status"):
            reply = requests.get(f"{fixture.base_url}{path}", headers=_bearer(FAKE_TOKEN), timeout=5.0)
            assert reply.status_code == 200, f"{path}: {reply.status_code} {reply.text}"
            for token in (FAKE_TOKEN, FAKE_INFLUX_TOKEN):
                assert token not in reply.text, f"token leaked into {path}"

        info = fixture.process_info
        assert info is not None, "no process info"
        if sys.platform == "win32":
            info.process.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            info.process.send_signal(signal.SIGTERM)
        assert capture.wait_for_marker("Shutdown complete", timeout=15), "no shutdown logged:\n" + _output(fixture)

        output = _output(fixture)
        for token in (FAKE_TOKEN, FAKE_INFLUX_TOKEN):
            assert token not in output, "token leaked into the runtime log"
    finally:
        fixture.cleanup()
        influx.close()


def test_tokens_stay_private_when_influxdb_rejects_writes(runtime_path: Path, provider_path: Path, port: int) -> None:
    """#96: neither token reaches the log, at any level, or a reply, from startup to shutdown."""
    _tokens_stay_private(runtime_path, provider_path, port, 401, "Write rejected (HTTP 401)")


def test_tokens_stay_private_when_influxdb_fails(runtime_path: Path, provider_path: Path, port: int) -> None:
    _tokens_stay_private(runtime_path, provider_path, port, 500, "[InfluxSink] HTTP error 500")


def test_tokens_stay_private_when_influxdb_hangs_up(runtime_path: Path, provider_path: Path, port: int) -> None:
    _tokens_stay_private(runtime_path, provider_path, port, None, "[InfluxSink] Connection error")

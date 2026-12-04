#!/usr/bin/env python3
"""Drives the server examples that wait for a peer, so they can run as tests.

- stdio <exe>: stdio_server and simple_stdio_server. Sends the handshake, lists the tools and
  calls `echo` over stdin, then closes stdin and expects a clean exit.
- dual <exe>: dual_transport_server. Talks to it over Streamable HTTP and over stdio at the
  same time, then closes stdin.
- http-auth <exe>: http_server_auth. Serves it a throwaway certificate and checks the
  protected resource metadata, the 401 challenge without and with an unknown token, and a
  tool call with the example's read token.

Standard library only; http-auth also needs the `openssl` command.
"""

from __future__ import annotations

import argparse
import json
import queue
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

PROTOCOL_VERSION = "2025-11-25"
TIMEOUT_SECONDS = 30
INITIALIZE = {"protocolVersion": PROTOCOL_VERSION, "capabilities": {}, "clientInfo": {"name": "example-smoke-test", "version": "1.0.0"}}


class SmokeError(Exception):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SmokeError(message)


def request(request_id: int, method: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    return {"jsonrpc": "2.0", "id": request_id, "method": method, "params": params or {}}


def tool_names(response: Dict[str, Any]) -> List[str]:
    return [tool["name"] for tool in response["result"]["tools"]]


def first_text(response: Dict[str, Any]) -> str:
    require("result" in response, f"expected a result, got {response}")
    return str(response["result"]["content"][0]["text"])


class Process:
    """A started example; stdout and stderr are read line by line on background threads."""

    def __init__(self, arguments: List[str]) -> None:
        self.process = subprocess.Popen(arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        self.stdout_lines: "queue.Queue[str]" = queue.Queue()
        self.stderr_lines: "queue.Queue[str]" = queue.Queue()
        self.seen: List[str] = []
        for stream, target in ((self.process.stdout, self.stdout_lines), (self.process.stderr, self.stderr_lines)):
            threading.Thread(target=self._pump, args=(stream, target), daemon=True).start()

    @staticmethod
    def _pump(stream: Any, target: "queue.Queue[str]") -> None:
        for line in stream:
            target.put(line.rstrip("\n"))

    def send(self, message: Dict[str, Any]) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(json.dumps(message) + "\n")
        self.process.stdin.flush()

    def _next_line(self, source: "queue.Queue[str]", deadline: float, waiting_for: str) -> str:
        try:
            line = source.get(timeout=max(0.0, deadline - time.monotonic()))
        except queue.Empty:
            raise SmokeError(f"timed out waiting for {waiting_for}; output so far:\n" + "\n".join(self.seen)) from None
        self.seen.append(line)
        return line

    def response(self, request_id: int) -> Dict[str, Any]:
        """The JSON-RPC response with `request_id` from stdout; other messages are skipped."""
        deadline = time.monotonic() + TIMEOUT_SECONDS
        while True:
            line = self._next_line(self.stdout_lines, deadline, f"response {request_id}")
            try:
                message = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(message, dict) and message.get("id") == request_id and "method" not in message:
                return message

    def line_containing(self, source: "queue.Queue[str]", text: str) -> str:
        deadline = time.monotonic() + TIMEOUT_SECONDS
        while True:
            line = self._next_line(source, deadline, repr(text))
            if text in line:
                return line

    def finish(self, close_with: Optional[str] = None) -> None:
        """Ends stdin (optionally after one last line) and expects exit code 0."""
        assert self.process.stdin is not None
        try:
            if close_with is not None:
                self.process.stdin.write(close_with)
            self.process.stdin.close()
            code = self.process.wait(timeout=TIMEOUT_SECONDS)
        except subprocess.TimeoutExpired:
            raise SmokeError("the example did not exit after stdin was closed") from None
        require(code == 0, f"the example exited with {code}")

    def kill(self) -> None:
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=10)


def stdio_session(process: Process, first_id: int) -> None:
    process.send(request(first_id, "initialize", INITIALIZE))
    initialized = process.response(first_id)
    require(initialized.get("result", {}).get("protocolVersion") == PROTOCOL_VERSION, f"unexpected initialize result: {initialized}")
    process.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    process.send(request(first_id + 1, "tools/list"))
    require("echo" in tool_names(process.response(first_id + 1)), "tools/list over stdio did not name the echo tool")
    process.send(request(first_id + 2, "tools/call", {"name": "echo", "arguments": {"text": "over stdio"}}))
    require("over stdio" in first_text(process.response(first_id + 2)), "echo over stdio did not return its input")


def run_stdio(executable: str) -> None:
    process = Process([executable])
    try:
        stdio_session(process, 1)
        process.finish()
    finally:
        process.kill()


class HttpSession:
    """A legacy (initialize-based) Streamable HTTP session from the standard library."""

    def __init__(self, endpoint: str, token: Optional[str] = None, context: Optional[ssl.SSLContext] = None) -> None:
        self.endpoint = endpoint
        self.token = token
        self.context = context
        self.session_id: Optional[str] = None

    def post(self, message: Dict[str, Any]) -> Tuple[int, Dict[str, str], Optional[Dict[str, Any]]]:
        http_request = urllib.request.Request(self.endpoint, data=json.dumps(message).encode(), method="POST")
        http_request.add_header("Content-Type", "application/json")
        http_request.add_header("Accept", "application/json, text/event-stream")
        if message.get("method") != "initialize":
            http_request.add_header("MCP-Protocol-Version", PROTOCOL_VERSION)
        if self.session_id is not None:
            http_request.add_header("MCP-Session-Id", self.session_id)
        if self.token is not None:
            http_request.add_header("Authorization", f"Bearer {self.token}")
        try:
            with urllib.request.urlopen(http_request, timeout=TIMEOUT_SECONDS, context=self.context) as response:
                status, headers, body = response.status, dict(response.headers), response.read().decode()
        except urllib.error.HTTPError as error:
            status, headers, body = error.code, dict(error.headers), error.read().decode()
        headers = {name.lower(): value for name, value in headers.items()}
        if "mcp-session-id" in headers:
            self.session_id = headers["mcp-session-id"]
        return status, headers, self._json_rpc(headers.get("content-type", ""), body, message.get("id"))

    @staticmethod
    def _json_rpc(content_type: str, body: str, request_id: Any) -> Optional[Dict[str, Any]]:
        if not body.strip():
            return None
        if "text/event-stream" not in content_type:
            try:
                return json.loads(body)
            except json.JSONDecodeError:
                return None
        for line in body.splitlines():
            if line.startswith("data:"):
                message = json.loads(line[len("data:") :].strip())
                if isinstance(message, dict) and message.get("id") == request_id:
                    return message
        return None

    def open(self) -> None:
        status, _, initialized = self.post(request(1, "initialize", INITIALIZE))
        require(status == 200 and initialized is not None and "result" in initialized, f"initialize over HTTP failed: HTTP {status} {initialized}")
        require(self.session_id is not None, "the server did not issue an MCP-Session-Id")
        status, _, _ = self.post({"jsonrpc": "2.0", "method": "notifications/initialized"})
        require(status == 202, f"notifications/initialized over HTTP returned HTTP {status}")

    def call(self, request_id: int, method: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        status, _, response = self.post(request(request_id, method, params))
        require(status == 200 and response is not None, f"{method} over HTTP failed: HTTP {status} {response}")
        return response  # type: ignore[return-value]


def run_dual(executable: str) -> None:
    process = Process([executable, "0"])
    try:
        started = process.line_containing(process.stderr_lines, "HTTP server started on")
        port = int(started.rsplit(":", 1)[1].split("/", 1)[0])
        require(port != 0, f"the example did not print its bound port: {started}")

        http = HttpSession(f"http://127.0.0.1:{port}/mcp")
        http.open()
        require("echo" in tool_names(http.call(2, "tools/list")), "tools/list over HTTP did not name the echo tool")
        require("over http" in first_text(http.call(3, "tools/call", {"name": "echo", "arguments": {"text": "over http"}})), "echo over HTTP did not return its input")

        # The same process serves stdio while the HTTP session is open.
        stdio_session(process, 10)
        require("echo" in tool_names(http.call(4, "tools/list")), "the HTTP session stopped working after the stdio session")

        process.finish()
        process.line_containing(process.stderr_lines, "CombinedServerRunner example complete.")
    finally:
        process.kill()


def make_certificate(directory: Path) -> Tuple[Path, Path]:
    require(shutil.which("openssl") is not None, "the openssl command is required")
    key_path, certificate_path, config_path = directory / "key.pem", directory / "cert.pem", directory / "openssl.cnf"
    config_path.write_text(
        "[req]\ndistinguished_name=dn\nx509_extensions=ext\nprompt=no\n"
        "[dn]\nCN=127.0.0.1\n"
        "[ext]\nsubjectAltName=IP:127.0.0.1,DNS:localhost\nbasicConstraints=critical,CA:TRUE\nkeyUsage=critical,digitalSignature,keyCertSign\n"
    )
    completed = subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key_path), "-out", str(certificate_path), "-days", "2", "-config", str(config_path)],
        capture_output=True,
        check=False,
    )
    require(completed.returncode == 0, f"openssl failed: {completed.stderr.decode(errors='replace')}")
    return certificate_path, key_path


def run_http_auth(executable: str) -> None:
    directory = Path(tempfile.mkdtemp(prefix="http-server-auth-"))
    process: Optional[Process] = None
    try:
        certificate_path, key_path = make_certificate(directory)
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            probe.bind(("127.0.0.1", 0))
            port = int(probe.getsockname()[1])
        process = Process([executable, "--port", str(port), "--tls-cert", str(certificate_path), "--tls-key", str(key_path)])
        process.line_containing(process.stdout_lines, "http_server_auth running at")

        origin = f"https://127.0.0.1:{port}"
        endpoint = f"{origin}/mcp"
        context = ssl.create_default_context(cafile=str(certificate_path))

        with urllib.request.urlopen(f"{origin}/.well-known/oauth-protected-resource/mcp", timeout=TIMEOUT_SECONDS, context=context) as response:
            metadata = json.loads(response.read())
        require(metadata.get("resource") == endpoint, f"protected resource metadata names {metadata.get('resource')!r}, expected {endpoint!r}")
        require(metadata.get("authorization_servers") == ["https://auth.example.test"], f"unexpected authorization servers: {metadata}")

        status, headers, _ = HttpSession(endpoint, context=context).post(request(1, "initialize", INITIALIZE))
        challenge = headers.get("www-authenticate", "")
        require(status == 401, f"a request without a token must get 401, got HTTP {status}")
        require("Bearer" in challenge and "resource_metadata=" in challenge, f"the 401 challenge does not point at the resource metadata: {challenge!r}")

        status, headers, _ = HttpSession(endpoint, token="not-a-token", context=context).post(request(1, "initialize", INITIALIZE))
        require(status == 401 and "invalid_token" in headers.get("www-authenticate", ""), f"an unknown token must get 401 invalid_token, got HTTP {status} {headers.get('www-authenticate')!r}")

        session = HttpSession(endpoint, token="dev-token-read", context=context)
        session.open()
        require("who_am_i" in tool_names(session.call(2, "tools/list")), "tools/list did not name who_am_i")
        identity = first_text(session.call(3, "tools/call", {"name": "who_am_i", "arguments": {}}))
        require("dev-token-read" in identity or "example-user" in identity, f"who_am_i did not describe the token's principal: {identity!r}")

        process.finish(close_with="\n")
    finally:
        if process is not None:
            process.kill()
        shutil.rmtree(directory, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=["stdio", "dual", "http-auth"])
    parser.add_argument("executable")
    options = parser.parse_args()
    try:
        {"stdio": run_stdio, "dual": run_dual, "http-auth": run_http_auth}[options.mode](options.executable)
    except (SmokeError, urllib.error.URLError, OSError, KeyError, IndexError, ValueError) as error:
        print(f"{options.mode} {options.executable}: FAILED: {error}", file=sys.stderr)
        return 1
    print(f"{options.mode}: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())

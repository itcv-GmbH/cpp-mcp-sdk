"""Shared helpers for the extension interop scripts (lane L3, Python reference SDK v2).

Process hygiene: every child is started through `ManagedProcess`, whose output is drained on a
background thread and which is stopped (stdin EOF, then SIGTERM, then SIGKILL) by `stop()`.
`managed_processes()` stops every registered child on every exit path, and
`install_termination_handlers()` turns SIGTERM/SIGINT (a CTest timeout) into an exception so
those exit paths run.
"""

from __future__ import annotations

import contextlib
import datetime
import ipaddress
import json
import re
import signal
import socket
import ssl
import subprocess
import threading
import time
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import httpx2

PROTOCOL_VERSION = "2026-07-28"
LEGACY_PROTOCOL_VERSION = "2025-11-25"
READY_TIMEOUT_SECONDS = 30.0
CLIENT_TIMEOUT_SECONDS = 90.0


class ProcessTerminated(BaseException):
    """Raised in the main thread when the script receives SIGTERM or SIGINT."""


def install_termination_handlers() -> None:
    def raise_terminated(signum: int, _frame: Any) -> None:
        raise ProcessTerminated(f"received signal {signum}")

    signal.signal(signal.SIGTERM, raise_terminated)
    signal.signal(signal.SIGINT, raise_terminated)


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class ManagedProcess:
    """A child process with drained output and a bounded, escalating stop."""

    def __init__(self, argv: list[str], name: str) -> None:
        self.name = name
        self.argv = argv
        self.process = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        self._lines: list[str] = []
        self._closed = False
        self._condition = threading.Condition()
        self._reader = threading.Thread(target=self._drain, name=f"drain-{name}", daemon=True)
        self._reader.start()

    def _drain(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            with self._condition:
                self._lines.append(line)
                self._condition.notify_all()
        with self._condition:
            self._closed = True
            self._condition.notify_all()

    def output(self) -> str:
        with self._condition:
            return "".join(self._lines)

    def wait_for_line(self, pattern: re.Pattern[str], timeout: float = READY_TIMEOUT_SECONDS) -> re.Match[str]:
        """Waits for an output line matching `pattern`; fails if the process exits first."""
        deadline = time.monotonic() + timeout
        index = 0
        with self._condition:
            while True:
                while index < len(self._lines):
                    match = pattern.search(self._lines[index])
                    index += 1
                    if match is not None:
                        return match
                if self._closed:
                    raise RuntimeError(
                        f"{self.name} exited before printing {pattern.pattern!r} "
                        f"(exit={self.process.poll()}):\n{''.join(self._lines)}"
                    )
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(f"{self.name} did not print {pattern.pattern!r} in {timeout}s:\n{''.join(self._lines)}")
                self._condition.wait(min(remaining, 0.2))

    def stop(self, timeout: float = 5.0) -> int | None:
        if self.process.poll() is None:
            with contextlib.suppress(OSError):
                if self.process.stdin is not None:
                    self.process.stdin.close()
            try:
                self.process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                try:
                    self.process.wait(timeout=timeout)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=timeout)
        self._reader.join(timeout)
        return self.process.returncode


class ProcessGroup:
    """Owns every child of one scenario; `stop_all()` is idempotent."""

    def __init__(self) -> None:
        self._processes: list[ManagedProcess] = []

    def start(self, argv: list[str], name: str) -> ManagedProcess:
        process = ManagedProcess(argv, name)
        self._processes.append(process)
        return process

    def stop_all(self) -> None:
        for process in reversed(self._processes):
            process.stop()
        self._processes.clear()


@contextlib.contextmanager
def managed_processes() -> Iterator[ProcessGroup]:
    group = ProcessGroup()
    try:
        yield group
    finally:
        group.stop_all()


def run_fixture(argv: list[str], *, timeout: float = CLIENT_TIMEOUT_SECONDS) -> subprocess.CompletedProcess[str]:
    """Runs a finite C++ client fixture; subprocess.run kills it when the timeout expires."""
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, check=False, stdin=subprocess.DEVNULL)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def _jsonrpc_result(response: httpx2.Response, request_id: int) -> dict[str, Any]:
    require(response.status_code == 200, f"raw request {request_id} got HTTP {response.status_code}: {response.text!r}")
    if response.headers.get("content-type", "").startswith("text/event-stream"):
        messages = [json.loads(line[5:]) for line in response.text.splitlines() if line.startswith("data:") and line[5:].strip()]
    else:
        messages = [response.json()]
    for message in messages:
        if message.get("id") == request_id and "result" in message:
            return message["result"]
    raise AssertionError(f"raw request {request_id} returned no result: {response.text!r}")


class RawLegacySession:
    """A hand-written legacy (initialize) session: shows what a server does on the wire,
    independent of either SDK's client, so a failing scenario can name the side at fault."""

    def __init__(self, endpoint: str, capabilities: dict[str, Any] | None = None) -> None:
        self._endpoint = endpoint
        self._headers = {"Accept": "application/json, text/event-stream", "MCP-Protocol-Version": LEGACY_PROTOCOL_VERSION}
        params = {
            "protocolVersion": LEGACY_PROTOCOL_VERSION,
            "capabilities": capabilities or {},
            "clientInfo": {"name": "raw-wire-probe", "version": "1.0.0"},
        }
        response = self._post({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": params})
        self.initialize_result = _jsonrpc_result(response, 1)
        session_id = response.headers.get("mcp-session-id")
        if session_id:
            self._headers["Mcp-Session-Id"] = session_id
        initialized = self._post({"jsonrpc": "2.0", "method": "notifications/initialized"})
        require(initialized.status_code in (200, 202), f"notifications/initialized got HTTP {initialized.status_code}")

    def _post(self, payload: dict[str, Any]) -> httpx2.Response:
        return httpx2.post(self._endpoint, json=payload, headers=self._headers, timeout=10.0)

    def call_tool(self, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        payload = {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": name, "arguments": arguments}}
        return _jsonrpc_result(self._post(payload), 2)


@dataclass(frozen=True)
class TlsMaterial:
    ca_file: Path
    certificate_chain_file: Path
    private_key_file: Path

    def client_context(self) -> ssl.SSLContext:
        return ssl.create_default_context(cafile=str(self.ca_file))


def make_tls_material(directory: Path) -> TlsMaterial:
    """A throwaway CA and a server certificate for 127.0.0.1 and localhost."""
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

    now = datetime.datetime.now(datetime.timezone.utc)
    ca_key = ec.generate_private_key(ec.SECP256R1())
    ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "mcp-sdk interop test CA")])
    ca_certificate = (
        x509.CertificateBuilder()
        .subject_name(ca_name)
        .issuer_name(ca_name)
        .public_key(ca_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(hours=1))
        .not_valid_after(now + datetime.timedelta(days=1))
        .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
        .add_extension(
            x509.KeyUsage(
                digital_signature=False,
                content_commitment=False,
                key_encipherment=False,
                data_encipherment=False,
                key_agreement=False,
                key_cert_sign=True,
                crl_sign=True,
                encipher_only=False,
                decipher_only=False,
            ),
            critical=True,
        )
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(ca_key.public_key()), critical=False)
        .sign(ca_key, hashes.SHA256())
    )

    server_key = ec.generate_private_key(ec.SECP256R1())
    server_certificate = (
        x509.CertificateBuilder()
        .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "127.0.0.1")]))
        .issuer_name(ca_name)
        .public_key(server_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(hours=1))
        .not_valid_after(now + datetime.timedelta(days=1))
        .add_extension(
            x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address("127.0.0.1")), x509.DNSName("localhost")]),
            critical=False,
        )
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(
            x509.AuthorityKeyIdentifier.from_issuer_public_key(ca_key.public_key()),
            critical=False,
        )
        .sign(ca_key, hashes.SHA256())
    )

    material = TlsMaterial(
        ca_file=directory / "ca.pem",
        certificate_chain_file=directory / "server-chain.pem",
        private_key_file=directory / "server-key.pem",
    )
    pem = serialization.Encoding.PEM
    material.ca_file.write_bytes(ca_certificate.public_bytes(pem))
    material.certificate_chain_file.write_bytes(server_certificate.public_bytes(pem) + ca_certificate.public_bytes(pem))
    material.private_key_file.write_bytes(
        server_key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    )
    return material


class MemoryTokenStorage:
    """In-memory `mcp.client.auth.TokenStorage` for the Python OAuth providers."""

    def __init__(self) -> None:
        self.tokens: Any = None
        self.client_info: Any = None

    async def get_tokens(self) -> Any:
        return self.tokens

    async def set_tokens(self, tokens: Any) -> None:
        self.tokens = tokens

    async def get_client_info(self) -> Any:
        return self.client_info

    async def set_client_info(self, client_info: Any) -> None:
        self.client_info = client_info

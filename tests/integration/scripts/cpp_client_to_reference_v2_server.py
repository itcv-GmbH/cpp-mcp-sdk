#!/usr/bin/env python3
import argparse
import json
import socket
import subprocess
import sys
import time
from pathlib import Path

import httpx2


PROTOCOL_VERSION = "2026-07-28"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run the stateless C++ client against the Python v2 reference server"
    )
    parser.add_argument("--cpp-client", required=True)
    parser.add_argument("--reference-server-script", required=True)
    return parser.parse_args()


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def modern_discover_payload() -> dict[str, object]:
    return {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "server/discover",
        "params": {
            "_meta": {
                "io.modelcontextprotocol/protocolVersion": PROTOCOL_VERSION,
                "io.modelcontextprotocol/clientCapabilities": {},
                "io.modelcontextprotocol/clientInfo": {
                    "name": "readiness-probe",
                    "version": "1.0.0",
                },
            }
        },
    }


def read_process_output(process: subprocess.Popen[str]) -> str:
    if process.stdout is None:
        return ""
    return process.stdout.read()


def stop_server(process: subprocess.Popen[str]) -> None:
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)

def stop_server_and_read_output(process: subprocess.Popen[str]) -> str:
    stop_server(process)
    return read_process_output(process)


def wait_for_server_ready(
    endpoint: str, process: subprocess.Popen[str], timeout_seconds: float = 25.0
) -> None:
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(
                "Python v2 server exited before readiness "
                f"(exit={process.returncode}).\n{read_process_output(process)}"
            )
        try:
            response = httpx2.post(endpoint, json={}, timeout=1.0)
            if response.status_code in (400, 401, 403, 405):
                return
        except Exception:
            pass
        time.sleep(0.1)

    output = stop_server_and_read_output(process)
    raise TimeoutError(
        f"Timed out waiting for Python v2 server at {endpoint}.\n{output}"
    )


def assert_unauthorized_discover(endpoint: str) -> None:
    response = httpx2.post(
        endpoint,
        json=modern_discover_payload(),
        headers={
            "MCP-Protocol-Version": PROTOCOL_VERSION,
            "Mcp-Method": "server/discover",
        },
        timeout=5.0,
    )
    if response.status_code != 401:
        raise RuntimeError(
            "Expected unauthenticated server/discover to return 401. "
            f"status={response.status_code} body={response.text!r}"
        )
    if "bearer" not in response.headers.get("WWW-Authenticate", "").lower():
        raise RuntimeError("Unauthenticated server/discover omitted Bearer challenge")


def run() -> int:
    args = parse_args()
    cpp_client = str(Path(args.cpp_client).resolve())
    reference_server_script = str(Path(args.reference_server_script).resolve())
    token = "integration-token"
    host = "127.0.0.1"
    path = "/mcp"
    port = find_free_port()
    endpoint = f"http://{host}:{port}{path}"

    server_process = subprocess.Popen(
        [
            sys.executable,
            reference_server_script,
            "--host",
            host,
            "--port",
            str(port),
            "--path",
            path,
            "--token",
            token,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    try:
        wait_for_server_ready(endpoint, server_process)
        assert_unauthorized_discover(endpoint)
        completed = subprocess.run(
            [cpp_client, "--endpoint", endpoint, "--token", token],
            capture_output=True,
            text=True,
            check=False,
        )
        if completed.returncode != 0:
            raise RuntimeError(
                "C++ modern client failed Python v2 interoperability flow.\n"
                f"exit: {completed.returncode}\n"
                f"stdout:\n{completed.stdout}\n"
                f"stderr:\n{completed.stderr}"
            )
        return 0
    finally:
        stop_server(server_process)


if __name__ == "__main__":
    exit_code = run()
    print(json.dumps({"result": "ok", "script": "cpp_client_to_reference_v2_server"}))
    raise SystemExit(exit_code)

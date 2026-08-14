#!/usr/bin/env python3
import argparse
import asyncio
import json
import socket
import subprocess
import time
from pathlib import Path
from typing import Any

import httpx2
from mcp import Client, types
from mcp.client.streamable_http import streamable_http_client


PROTOCOL_VERSION = "2026-07-28"
CLIENT_NAME = "python-modern-reference-client"
SERVER_NAME = "cpp-modern-integration-server"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run the Python v2 reference client against the stateless C++ server"
    )
    parser.add_argument(
        "--cpp-server", required=True, help="Path to the C++ modern server fixture"
    )
    return parser.parse_args()


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def start_cpp_server(executable: str, port: int, token: str) -> subprocess.Popen[str]:
    return subprocess.Popen(
        [
            executable,
            "--bind",
            "127.0.0.1",
            "--port",
            str(port),
            "--path",
            "/mcp",
            "--token",
            token,
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )


def stop_process(process: subprocess.Popen[str]) -> None:
    if process.stdin is not None and not process.stdin.closed:
        process.stdin.close()

    try:
        process.wait(timeout=5)
        return
    except subprocess.TimeoutExpired:
        process.terminate()

    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)


def read_process_output(process: subprocess.Popen[str]) -> str:
    if process.stdout is None:
        return ""
    return process.stdout.read()


def stop_process_and_read_output(process: subprocess.Popen[str]) -> str:
    stop_process(process)
    return read_process_output(process)


def wait_for_server_ready(
    endpoint: str, process: subprocess.Popen[str], timeout_seconds: float = 20.0
) -> None:
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(
                "C++ modern server exited before becoming ready "
                f"(exit={process.returncode}).\n{read_process_output(process)}"
            )

        try:
            response = httpx2.post(endpoint, json={}, timeout=1.0)
            if response.status_code in (400, 401, 403, 405):
                return
        except Exception:
            pass

        time.sleep(0.1)

    output = stop_process_and_read_output(process)
    raise TimeoutError(
        f"Timed out waiting for C++ modern server at {endpoint}.\n{output}"
    )


def content_to_texts(content_items: Any) -> list[str]:
    return [str(getattr(item, "text", item)) for item in content_items]


def prompt_messages_to_texts(prompt_result: Any) -> list[str]:
    texts: list[str] = []
    for message in prompt_result.messages:
        texts.append(str(getattr(message.content, "text", message.content)))
    return texts


def assert_complete_result(result: Any, operation: str) -> None:
    if result.result_type != "complete":
        raise AssertionError(
            f"{operation} did not return resultType=complete: {result.result_type!r}"
        )
    server_info = result.meta.get("io.modelcontextprotocol/serverInfo") if result.meta else None
    if not isinstance(server_info, dict) or server_info.get("name") != SERVER_NAME:
        raise AssertionError(
            f"{operation} did not echo the C++ server identity in result _meta: {result.meta!r}"
        )


async def expect_unauthorized_discover(endpoint: str) -> None:
    payload = {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "server/discover",
        "params": {
            "_meta": {
                "io.modelcontextprotocol/protocolVersion": PROTOCOL_VERSION,
                "io.modelcontextprotocol/clientCapabilities": {},
                "io.modelcontextprotocol/clientInfo": {
                    "name": CLIENT_NAME,
                    "version": "2.0.0",
                },
            }
        },
    }
    headers = {
        "MCP-Protocol-Version": PROTOCOL_VERSION,
        "Mcp-Method": "server/discover",
    }
    async with httpx2.AsyncClient(timeout=10.0) as http_client:
        response = await http_client.post(endpoint, json=payload, headers=headers)

    if response.status_code != 401:
        raise AssertionError(
            "Expected unauthenticated server/discover to return HTTP 401, "
            f"got {response.status_code}: {response.text!r}"
        )
    if "bearer" not in response.headers.get("WWW-Authenticate", "").lower():
        raise AssertionError("Unauthenticated server/discover omitted Bearer challenge")


async def run_authenticated_flow(endpoint: str, token: str) -> None:
    headers = {"Authorization": f"Bearer {token}"}
    client_info = types.Implementation(name=CLIENT_NAME, version="2.0.0")

    async with httpx2.AsyncClient(headers=headers, timeout=10.0) as http_client:
        transport = streamable_http_client(endpoint, http_client=http_client)
        async with Client(
            transport,
            mode="auto",
            client_info=client_info,
            cache=None,
        ) as client:
            if client.protocol_version != PROTOCOL_VERSION:
                raise AssertionError(
                    f"Expected negotiated protocol {PROTOCOL_VERSION}, got {client.protocol_version!r}"
                )
            if client.server_info is None or client.server_info.name != SERVER_NAME:
                raise AssertionError(
                    f"Unexpected server/discover identity: {client.server_info!r}"
                )

            tools_result = await client.list_tools(cache_mode="bypass")
            assert_complete_result(tools_result, "tools/list")
            if tools_result.ttl_ms != 250 or tools_result.cache_scope != "private":
                raise AssertionError(
                    "tools/list did not preserve C++ cache hints: "
                    f"ttlMs={tools_result.ttl_ms!r} cacheScope={tools_result.cache_scope!r}"
                )
            tool_names = [tool.name for tool in tools_result.tools]
            if "cpp_modern_echo" not in tool_names:
                raise AssertionError(f"cpp_modern_echo not found: {tool_names}")

            call_result = await client.call_tool(
                "cpp_modern_echo", {"text": "from-python-v2"}
            )
            assert_complete_result(call_result, "tools/call")
            if call_result.is_error:
                raise AssertionError(f"cpp_modern_echo returned an error: {call_result}")
            tool_texts = content_to_texts(call_result.content)
            if not any("from-python-v2" in text for text in tool_texts):
                raise AssertionError(f"Unexpected tool content: {tool_texts}")

            resources_result = await client.list_resources(cache_mode="bypass")
            assert_complete_result(resources_result, "resources/list")
            resource_uris = [str(resource.uri) for resource in resources_result.resources]
            if "resource://cpp-modern-server/info" not in resource_uris:
                raise AssertionError(f"Modern resource URI missing: {resource_uris}")

            read_result = await client.read_resource(
                "resource://cpp-modern-server/info", cache_mode="bypass"
            )
            assert_complete_result(read_result, "resources/read")
            resource_texts = content_to_texts(read_result.contents)
            if not any("cpp modern integration resource" in text for text in resource_texts):
                raise AssertionError(f"Unexpected resource content: {resource_texts}")

            prompts_result = await client.list_prompts(cache_mode="bypass")
            assert_complete_result(prompts_result, "prompts/list")
            prompt_names = [prompt.name for prompt in prompts_result.prompts]
            if "cpp_modern_prompt" not in prompt_names:
                raise AssertionError(f"Modern prompt missing: {prompt_names}")

            prompt_result = await client.get_prompt(
                "cpp_modern_prompt", {"topic": "stateless-interop"}
            )
            assert_complete_result(prompt_result, "prompts/get")
            prompt_texts = prompt_messages_to_texts(prompt_result)
            if not any("stateless-interop" in text for text in prompt_texts):
                raise AssertionError(f"Unexpected prompt content: {prompt_texts}")


async def run() -> int:
    args = parse_args()
    server_executable = str(Path(args.cpp_server).resolve())
    token = "integration-token"
    port = find_free_port()
    endpoint = f"http://127.0.0.1:{port}/mcp"

    process = start_cpp_server(server_executable, port, token)
    try:
        wait_for_server_ready(endpoint, process)
        await expect_unauthorized_discover(endpoint)
        await run_authenticated_flow(endpoint, token)
        return 0
    finally:
        stop_process(process)
        if process.returncode not in (0, None):
            raise RuntimeError(
                f"C++ modern server exited with {process.returncode}:\n"
                f"{read_process_output(process)}"
            )


if __name__ == "__main__":
    result = asyncio.run(run())
    print(json.dumps({"result": "ok", "script": "reference_v2_client_to_cpp_server"}))
    raise SystemExit(result)

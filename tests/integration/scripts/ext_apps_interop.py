#!/usr/bin/env python3
"""MCP Apps (APP) interop with the Python reference SDK `mcp==2.2.0` (lane L3).

- python-client-*: the Python `Client` (with and without `advertise("io.modelcontextprotocol/ui",
  {"mimeTypes": [...]})`) against the C++ Apps server fixture: lists the linked tool, reads the
  ui:// resource, checks the exact MIME type and `_meta.ui`, calls the tool with and without
  the declaration and compares the text content.
- cpp-client-*: the C++ client fixture against a Python server built with
  `mcp.server.apps.Apps`: resolves the tool's UI resource, reads it and parses `_meta.ui`.
`*-modern` runs on 2026-07-28, `*-legacy` on an `initialize` session.
Two scenarios run under the non-gating label `reference_gap` (plan deviation DEV-2) because
mcp 2.2.0 is broken on its side; each checks the raw wire first, so a failure names the side:
`cpp-client-legacy-server-advertisement` (2.2.0 omits `capabilities.extensions` from its
initialize result, python-sdk#3776, fix unreleased) and `cpp-client-legacy-stateless-server`
(a `stateless_http=True` server does not pass the initialize capabilities to later legacy
requests; no upstream issue covers this case, python-sdk#3800 (open) is related but reports
the 2026-07-28 per-request path).
"""

from __future__ import annotations

import argparse
import asyncio
import json
import re
import sys
from pathlib import Path
from typing import Any

# The helpers live in tests/integration/python but are imported as top-level modules: that
# package's __init__ pulls in the v1 lane's httpx, which the v2 venv does not have.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "python"))

import ext_interop  # noqa: E402
from ext_interop import PROTOCOL_VERSION, require  # noqa: E402
from mcp import Client  # noqa: E402
from mcp.client import advertise  # noqa: E402
from mcp.server.apps import APP_MIME_TYPE, EXTENSION_ID  # noqa: E402

LEGACY_VERSION = "2025-11-25"
CPP_TOOL = "cpp_app_tool"
CPP_RESOURCE_URI = "ui://cpp-interop/app.html"
CPP_HTML = "<!DOCTYPE html><html><head><title>cpp interop app</title></head><body><p>cpp interop app</p></body></html>"
CPP_TOOL_UI = {"resourceUri": CPP_RESOURCE_URI, "visibility": ["model", "app"]}
CPP_RESOURCE_UI = {
    "csp": {"connectDomains": ["https://api.cpp-interop.example"], "resourceDomains": ["https://cdn.cpp-interop.example"]},
    "permissions": {"clipboardWrite": {}},
    "domain": "cpp-interop.apps.example",
    "prefersBorder": True,
}
APPS_UI_TEXT = "cpp app tool: apps-ui"
FALLBACK_TEXT = "cpp app tool: text-fallback"
CPP_READY = re.compile(r"cpp extensions server listening on (http://\S+)")
PYTHON_READY = re.compile(r"reference_python_extensions_server_v2 endpoint=(http://\S+)")
SCENARIOS = (
    "python-client-modern",
    "python-client-legacy",
    "cpp-client-modern",
    "cpp-client-legacy",
    "cpp-client-legacy-server-advertisement",
    "cpp-client-legacy-stateless-server",
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--scenario", required=True, choices=SCENARIOS)
    parser.add_argument("--cpp-server", help="C++ extensions server fixture (python-client-*)")
    parser.add_argument("--cpp-client", help="C++ extensions client fixture (cpp-client-*)")
    parser.add_argument("--python-server-script", help="Python extensions server fixture (cpp-client-*)")
    return parser.parse_args()


def apps_declaration(mime_types: list[str]) -> list[Any]:
    return [advertise(EXTENSION_ID, {"mimeTypes": mime_types})]


def dumped(model: Any) -> dict[str, Any]:
    return model.model_dump(by_alias=True, mode="json", exclude_none=True)


async def call_app_tool(client: Client) -> str:
    result = await client.call_tool(CPP_TOOL, {})
    require(not result.is_error, f"{CPP_TOOL} returned an error: {result}")
    texts = [item.text for item in result.content if getattr(item, "type", None) == "text"]
    require(len(texts) == 1 and texts[0], f"{CPP_TOOL} did not return exactly one non-empty text item: {result.content!r}")
    return texts[0]


async def inspect_app(client: Client) -> list[dict[str, Any]]:
    """Checks the linked tool, the list entry and the read content; returns the listed tools."""
    tools = [dumped(tool) for tool in (await client.list_tools(cache_mode="bypass")).tools]
    tool = next((tool for tool in tools if tool["name"] == CPP_TOOL), None)
    require(tool is not None, f"{CPP_TOOL} not listed: {tools!r}")
    meta = tool.get("_meta", {})
    require(meta.get("ui") == CPP_TOOL_UI, f"{CPP_TOOL} _meta.ui is {meta.get('ui')!r}")
    # The deprecated flat key stays off unless the server opts in.
    require("ui/resourceUri" not in meta, f"{CPP_TOOL} carries the deprecated flat key: {meta!r}")

    resources = [dumped(resource) for resource in (await client.list_resources(cache_mode="bypass")).resources]
    listed = next((resource for resource in resources if resource["uri"] == CPP_RESOURCE_URI), None)
    require(listed is not None, f"{CPP_RESOURCE_URI} not listed: {resources!r}")
    require(listed.get("mimeType") == APP_MIME_TYPE, f"list entry MIME type is {listed.get('mimeType')!r}")
    require(listed.get("_meta", {}).get("ui") == CPP_RESOURCE_UI, f"list entry _meta.ui is {listed.get('_meta')!r}")

    read = await client.read_resource(CPP_RESOURCE_URI, cache_mode="bypass")
    contents = [dumped(content) for content in read.contents]
    require(len(contents) == 1, f"resources/read returned {len(contents)} items")
    content = contents[0]
    require(content["uri"] == CPP_RESOURCE_URI, f"content URI is {content['uri']!r}")
    require(content.get("mimeType") == APP_MIME_TYPE, f"content MIME type is {content.get('mimeType')!r} (must be exactly {APP_MIME_TYPE!r})")
    require(content.get("text") == CPP_HTML and "blob" not in content, f"content is not exactly the HTML text: {content!r}")
    require(content.get("_meta", {}).get("ui") == CPP_RESOURCE_UI, f"content _meta.ui is {content.get('_meta')!r}")
    return tools


async def python_client(endpoint: str, mode: str) -> None:
    expected_version = PROTOCOL_VERSION if mode == "auto" else LEGACY_VERSION

    async with Client(endpoint, mode=mode, cache=None, extensions=apps_declaration([APP_MIME_TYPE])) as client:
        require(client.protocol_version == expected_version, f"negotiated {client.protocol_version!r}")
        advertised = client.server_capabilities.extensions or {}
        require(advertised.get(EXTENSION_ID) == {}, f"C++ Apps advertisement seen by Python: {advertised!r}")
        declared_tools = await inspect_app(client)
        declared_text = await call_app_tool(client)

    async with Client(endpoint, mode=mode, cache=None) as client:
        undeclared_tools = [dumped(tool) for tool in (await client.list_tools(cache_mode="bypass")).tools]
        undeclared_text = await call_app_tool(client)

    # Only the exact MIME string counts as Apps support.
    async with Client(endpoint, mode=mode, cache=None, extensions=apps_declaration(["text/html"])) as client:
        wrong_mime_text = await call_app_tool(client)

    require(declared_text == APPS_UI_TEXT, f"declared client got {declared_text!r}")
    require(undeclared_text == FALLBACK_TEXT, f"undeclared client got {undeclared_text!r}")
    require(wrong_mime_text == FALLBACK_TEXT, f"client declaring only text/html got {wrong_mime_text!r}")
    require(declared_text != undeclared_text, "the tool text does not depend on the declaration")
    require(
        declared_tools == undeclared_tools,
        f"tools/list differs by client capability:\n{json.dumps(declared_tools)}\n{json.dumps(undeclared_tools)}",
    )


def run_cpp_client(cpp_client: str, endpoint: str, mode: str, declare: bool, checks: list[str]) -> dict[str, Any]:
    argv = [cpp_client, "--endpoint", endpoint, "--mode", mode, "--scenario", "apps", "--declare-apps", "yes" if declare else "no"]
    for check in checks:
        argv += ["--check", check]
    completed = ext_interop.run_fixture(argv)
    require(
        completed.returncode == 0,
        f"C++ client ({mode}, declare={declare}, {checks}) failed with exit {completed.returncode}:\n{completed.stdout}\n{completed.stderr}",
    )
    return json.loads(completed.stdout.strip().splitlines()[-1])


def cpp_client_scenario(scenario: str, cpp_client: str, endpoint: str) -> None:
    if scenario == "cpp-client-legacy-server-advertisement":
        wire = ext_interop.RawLegacySession(endpoint).initialize_result
        wire_extensions = wire.get("capabilities", {}).get("extensions")
        require(
            isinstance(wire_extensions, dict) and wire_extensions.get(EXTENSION_ID) == {},
            "python-sdk#3776 (mcp 2.2.0): the Python server's legacy initialize result omits "
            f"capabilities.extensions; wire capabilities: {wire.get('capabilities')!r}",
        )
        run_cpp_client(cpp_client, endpoint, "legacy", True, ["server-advertisement"])
        return

    if scenario == "cpp-client-legacy-stateless-server":
        # The Python side first: does a legacy request on stateless_http=True see the Apps
        # declaration a hand-written initialize made?
        raw = ext_interop.RawLegacySession(endpoint, {"extensions": {EXTENSION_ID: {"mimeTypes": [APP_MIME_TYPE]}}})
        text = raw.call_tool("python_app_tool", {})["content"][0]["text"]
        require(
            text == "python app tool: apps-ui",
            "mcp 2.2.0 (related: python-sdk#3800): with stateless_http=True a legacy request does not see the "
            f"Apps declaration made at initialize; a raw call got {text!r}",
        )
        run_cpp_client(cpp_client, endpoint, "legacy", True, ["tool-text"])
        return

    mode = "modern" if scenario == "cpp-client-modern" else "legacy"
    checks = ["ui-resource", "tool-text"] if mode == "legacy" else ["server-advertisement", "ui-resource", "tool-text"]
    declared = run_cpp_client(cpp_client, endpoint, mode, True, checks)
    undeclared = run_cpp_client(cpp_client, endpoint, mode, False, ["tool-text"])
    require(declared["toolText"] != undeclared["toolText"], f"the Python tool text does not depend on the declaration: {declared!r} {undeclared!r}")


async def run(args: argparse.Namespace) -> None:
    with ext_interop.managed_processes() as group:
        if args.scenario.startswith("python-client"):
            require(args.cpp_server is not None, "--cpp-server is required")
            endpoint = group.start([args.cpp_server, "--port", "0"], "cpp extensions server").wait_for_line(CPP_READY).group(1)
            await python_client(endpoint, "auto" if args.scenario == "python-client-modern" else "legacy")
        else:
            require(args.cpp_client is not None and args.python_server_script is not None, "--cpp-client and --python-server-script are required")
            argv = [sys.executable, args.python_server_script]
            if args.scenario.endswith("stateless-server"):
                argv.append("--stateless")
            endpoint = group.start(argv, "python extensions server").wait_for_line(PYTHON_READY).group(1)
            cpp_client_scenario(args.scenario, args.cpp_client, endpoint)


def main() -> int:
    ext_interop.install_termination_handlers()
    args = parse_args()
    asyncio.run(run(args))
    print(json.dumps({"result": "ok", "script": "ext_apps_interop", "scenario": args.scenario}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

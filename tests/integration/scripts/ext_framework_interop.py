#!/usr/bin/env python3
"""Extension framework (F1) interop with the Python reference SDK `mcp==2.2.0` (lane L3).

An arbitrary test extension id (com.example.interop/probe) is negotiated in both directions:
- python-client-*: the Python `Client` declares it with `mcp.client.advertise` against the C++
  server fixture, whose probe tool reports what `mcp::ext::clientExtensionSettings` saw;
- cpp-client-*: the C++ client fixture declares it with `Client::declareExtension` against a
  Python server built with `mcp.server.extension.Extension`.
`*-modern` runs on 2026-07-28 (per-request `_meta`), `*-legacy` on an `initialize` session.
Two scenarios run under the non-gating label `reference_gap` (plan deviation DEV-2) because
mcp 2.2.0 is broken on its side; each checks the raw wire first, so a failure names the side:
- `cpp-client-legacy-server-advertisement`: the C++ client must see the Python server's
  advertisement on a legacy session; 2.2.0 omits `capabilities.extensions` from its
  initialize result (python-sdk#3776, fix unreleased);
- `cpp-client-legacy-stateless-server`: the declaration a legacy C++ client made at
  initialize must reach a `stateless_http=True` Python server's handlers; 2.2.0 does not pass
  the initialize capabilities to later legacy stateless requests. No upstream issue covers
  this case; python-sdk#3800 (open) is related but reports the 2026-07-28 per-request path.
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

PROBE_ID = "com.example.interop/probe"
UNDECLARED_ID = "com.example.interop/undeclared"
CPP_PROBE_SETTINGS = {"side": "cpp", "features": ["probe"]}
PYTHON_PROBE_SETTINGS = {"side": "python"}
KNOWN_REVISION = "2026-11-01"
LEGACY_VERSION = "2025-11-25"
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


async def probe(client: Client, extension_id: str | None = None) -> dict[str, Any]:
    result = await client.call_tool("probe_extension", {"id": extension_id} if extension_id else {})
    require(not result.is_error, f"probe_extension returned an error: {result}")
    return json.loads(result.content[0].text)


def expected_report(*, declared: bool, settings: Any, version: str, session: bool, extension_id: str = PROBE_ID) -> dict[str, Any]:
    return {"id": extension_id, "declared": declared, "settings": settings, "protocolVersion": version, "session": session}


async def python_client_modern(endpoint: str) -> None:
    settings = {"side": "python", "revision": KNOWN_REVISION, "nested": {"list": [1, 2]}}
    async with Client(endpoint, mode="auto", cache=None, extensions=[advertise(PROBE_ID, settings)]) as client:
        require(client.protocol_version == PROTOCOL_VERSION, f"negotiated {client.protocol_version!r}")
        # The C++ server's advertisement, exactly as configured (server/discover).
        advertised = client.server_capabilities.extensions or {}
        require(advertised.get(PROBE_ID) == CPP_PROBE_SETTINGS, f"C++ advertisement seen by Python: {advertised!r}")
        # The C++ handler sees this request's declaration with the exact settings.
        report = await probe(client)
        require(
            report == expected_report(declared=True, settings=settings, version=PROTOCOL_VERSION, session=False),
            f"C++ handler saw {report!r}",
        )
        # Negative: an id this client never declared is absent for the C++ handler.
        report = await probe(client, UNDECLARED_ID)
        require(
            report == expected_report(declared=False, settings=None, version=PROTOCOL_VERSION, session=False, extension_id=UNDECLARED_ID),
            f"C++ handler saw an undeclared id: {report!r}",
        )

    # Negative: a declaration carrying a revision the C++ server does not know is not enabled.
    async with Client(endpoint, mode="auto", cache=None, extensions=[advertise(PROBE_ID, {"revision": "2099-01-01"})]) as client:
        report = await probe(client)
        require(
            report == expected_report(declared=False, settings=None, version=PROTOCOL_VERSION, session=False),
            f"C++ handler enabled an unknown revision: {report!r}",
        )

    # Negative: on 2026-07-28 support is read from the current request only; a client that does
    # not declare the extension sees nothing of the earlier clients' declarations.
    async with Client(endpoint, mode="auto", cache=None) as client:
        report = await probe(client)
        require(
            report == expected_report(declared=False, settings=None, version=PROTOCOL_VERSION, session=False),
            f"C++ handler saw a declaration this request did not carry: {report!r}",
        )


async def python_client_legacy(endpoint: str) -> None:
    settings = {"side": "python", "revision": KNOWN_REVISION}
    async with Client(endpoint, mode="legacy", cache=None, extensions=[advertise(PROBE_ID, settings)]) as client:
        require(client.protocol_version == LEGACY_VERSION, f"negotiated {client.protocol_version!r}")
        # The C++ server's advertisement in the legacy initialize result.
        advertised = client.server_capabilities.extensions or {}
        require(advertised.get(PROBE_ID) == CPP_PROBE_SETTINGS, f"C++ advertisement seen by Python on legacy: {advertised!r}")
        report = await probe(client)
        require(
            report == expected_report(declared=True, settings=settings, version=LEGACY_VERSION, session=True),
            f"C++ handler saw {report!r} on the legacy session",
        )
        report = await probe(client, UNDECLARED_ID)
        require(not report["declared"], f"C++ handler saw an undeclared id on the legacy session: {report!r}")

    async with Client(endpoint, mode="legacy", cache=None) as client:
        report = await probe(client)
        require(
            report == expected_report(declared=False, settings=None, version=LEGACY_VERSION, session=True),
            f"C++ handler saw a declaration the session never made: {report!r}",
        )


def run_cpp_client(cpp_client: str, endpoint: str, mode: str, checks: list[str]) -> dict[str, Any]:
    argv = [cpp_client, "--endpoint", endpoint, "--mode", mode, "--scenario", "framework"]
    for check in checks:
        argv += ["--check", check]
    completed = ext_interop.run_fixture(argv)
    require(
        completed.returncode == 0,
        f"C++ client ({mode}, {checks}) failed with exit {completed.returncode}:\n{completed.stdout}\n{completed.stderr}",
    )
    return json.loads(completed.stdout.strip().splitlines()[-1])


def cpp_client_scenario(scenario: str, cpp_client: str, endpoint: str) -> None:
    if scenario == "cpp-client-modern":
        summary = run_cpp_client(
            cpp_client,
            endpoint,
            "modern",
            ["server-advertisement", "unknown-revision-refused", "client-declaration", "undeclared-extension-absent"],
        )
        require(summary["peerSaw"]["protocolVersion"] == PROTOCOL_VERSION, f"Python handler saw {summary!r}")
    elif scenario == "cpp-client-legacy":
        summary = run_cpp_client(cpp_client, endpoint, "legacy", ["client-declaration", "undeclared-extension-absent"])
        require(summary["peerSaw"]["protocolVersion"] == LEGACY_VERSION, f"Python handler saw {summary!r}")
    elif scenario == "cpp-client-legacy-stateless-server":
        # The Python side first: on stateless_http=True, does a legacy request see what a
        # hand-written initialize declared?
        raw = ext_interop.RawLegacySession(endpoint, {"extensions": {PROBE_ID: {"side": "raw"}}})
        report = json.loads(raw.call_tool("probe_extension", {})["content"][0]["text"])
        require(
            report["declared"] and report["settings"] == {"side": "raw"},
            "mcp 2.2.0 (related: python-sdk#3800): with stateless_http=True a legacy request does not see the "
            f"capabilities declared at initialize; a raw probe saw {report!r}",
        )
        run_cpp_client(cpp_client, endpoint, "legacy", ["client-declaration"])
    else:
        # The Python side first: does its initialize result carry the advertisement at all?
        wire = ext_interop.RawLegacySession(endpoint).initialize_result
        wire_extensions = wire.get("capabilities", {}).get("extensions")
        require(
            isinstance(wire_extensions, dict) and wire_extensions.get(PROBE_ID) == PYTHON_PROBE_SETTINGS,
            "python-sdk#3776 (mcp 2.2.0): the Python server's legacy initialize result omits "
            f"capabilities.extensions; wire capabilities: {wire.get('capabilities')!r}",
        )
        run_cpp_client(cpp_client, endpoint, "legacy", ["server-advertisement", "unknown-revision-refused"])


async def run(args: argparse.Namespace) -> None:
    with ext_interop.managed_processes() as group:
        if args.scenario.startswith("python-client"):
            require(args.cpp_server is not None, "--cpp-server is required")
            endpoint = group.start([args.cpp_server, "--port", "0"], "cpp extensions server").wait_for_line(CPP_READY).group(1)
            if args.scenario == "python-client-modern":
                await python_client_modern(endpoint)
            else:
                await python_client_legacy(endpoint)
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
    print(json.dumps({"result": "ok", "script": "ext_framework_interop", "scenario": args.scenario}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

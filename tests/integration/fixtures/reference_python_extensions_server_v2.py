#!/usr/bin/env python3
"""Python `mcp` v2 server for the C++ client interop of the extension framework and MCP Apps.

Stateful Streamable HTTP by default (serves 2026-07-28 requests and legacy initialize sessions;
--stateless switches to stateless_http=True) on an ephemeral loopback port, printed as
`reference_python_extensions_server_v2 endpoint=<url>`.
Built with the SDK's own extension surface:
- `ProbeExtension` (`mcp.server.extension.Extension`) advertises com.example.interop/probe and
  contributes `probe_extension`, which reports what the calling client declared;
- `FutureExtension` advertises an id with a revision no client knows;
- `mcp.server.apps.Apps` contributes a ui:// resource and a linked tool that answers
  differently for clients that declared MCP Apps support.
Stops on stdin EOF or SIGTERM.
"""

import argparse
import json
import socket
import sys
import threading
from typing import Any

import uvicorn
from mcp.server import MCPServer
from mcp.server.apps import APP_MIME_TYPE, Apps, client_supports_apps
from mcp.server.extension import Extension, ToolBinding
from mcp.server.mcpserver import Context
from mcp.server.mcpserver.resources import TextResource

PROBE_EXTENSION_ID = "com.example.interop/probe"
FUTURE_EXTENSION_ID = "com.example.interop/future"
APP_RESOURCE_URI = "ui://python-interop/app.html"
APP_HTML = "<!DOCTYPE html><html><head><title>python interop app</title></head><body><p>python interop app</p></body></html>"


def probe_extension(ctx: Context[Any], id: str = PROBE_EXTENSION_ID) -> str:  # noqa: A002 - wire argument name
    capabilities = ctx.client_capabilities
    extensions = capabilities.extensions if capabilities is not None else None
    settings = extensions.get(id) if extensions else None
    return json.dumps(
        {
            "id": id,
            "declared": settings is not None,
            "settings": settings,
            "protocolVersion": ctx.protocol_version,
        }
    )


class ProbeExtension(Extension):
    identifier = PROBE_EXTENSION_ID

    def settings(self) -> dict[str, Any]:
        return {"side": "python"}

    def tools(self) -> list[ToolBinding]:
        return [ToolBinding(fn=probe_extension, meta={}, kwargs={"name": "probe_extension"})]


class FutureExtension(Extension):
    identifier = FUTURE_EXTENSION_ID

    def settings(self) -> dict[str, Any]:
        return {"revision": "2099-01-01"}


def make_apps() -> Apps:
    apps = Apps()

    @apps.tool(resource_uri=APP_RESOURCE_URI, visibility=["model", "app"], name="python_app_tool")
    def python_app_tool(ctx: Context[Any]) -> str:
        return "python app tool: apps-ui" if client_supports_apps(ctx) else "python app tool: text-fallback"

    # A pre-built resource so `_meta.ui` can also carry a key the stable schema does not
    # define: a client's typed parse must tolerate it (APP-11).
    apps.add_resource(
        TextResource(
            uri=APP_RESOURCE_URI,
            name="python-interop-app",
            title="Python interop app",
            mime_type=APP_MIME_TYPE,
            meta={
                "ui": {
                    "csp": {
                        "connectDomains": ["https://api.python-interop.example"],
                        "resourceDomains": ["https://cdn.python-interop.example"],
                    },
                    "permissions": {"camera": {}},
                    "domain": "python-interop.apps.example",
                    "prefersBorder": False,
                    "x-python-interop": {"unknown": True},
                }
            },
            text=APP_HTML,
        )
    )
    return apps


def stop_on_stdin_eof(server: uvicorn.Server) -> None:
    sys.stdin.read()
    server.should_exit = True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument(
        "--stateless",
        action="store_true",
        help="serve with stateless_http=True; legacy requests then never see initialize (related: python-sdk#3800)",
    )
    args = parser.parse_args()

    mcp_server = MCPServer(
        "python-extensions-interop-server",
        version="2.0.0",
        extensions=[ProbeExtension(), FutureExtension(), make_apps()],
    )
    app = mcp_server.streamable_http_app(json_response=True, stateless_http=args.stateless, host=args.host)

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind((args.host, 0))
    sock.listen(64)
    port = sock.getsockname()[1]

    server = uvicorn.Server(uvicorn.Config(app, log_level="warning", access_log=False))
    threading.Thread(target=stop_on_stdin_eof, args=(server,), daemon=True).start()
    print(f"reference_python_extensions_server_v2 endpoint=http://{args.host}:{port}/mcp", flush=True)
    server.run(sockets=[sock])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

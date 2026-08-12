#!/usr/bin/env python3
import argparse
from typing import Any

from mcp import types
from mcp.server import MCPServer
from mcp.server.mcpserver import Context
from mcp.server.caching import CacheHint
from mcp.server.auth.provider import AccessToken, TokenVerifier
from mcp.server.auth.settings import AuthSettings


PROTOCOL_VERSION = "2026-07-28"
EXPECTED_CPP_CLIENT_NAME = "cpp-modern-integration-client"


class StaticTokenVerifier(TokenVerifier):
    def __init__(self, expected_token: str) -> None:
        self._expected_token = expected_token

    async def verify_token(self, token: str) -> AccessToken | None:
        if token != self._expected_token:
            return None
        return AccessToken(
            token=token,
            client_id="cpp-modern-reference-client",
            scopes=["mcp:read"],
        )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Python v2 stateless MCP server fixture"
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--path", default="/mcp")
    parser.add_argument("--token", default="integration-token")
    return parser.parse_args()


def assert_modern_context(context: Context[Any, Any]) -> None:
    if context.protocol_version != PROTOCOL_VERSION:
        raise RuntimeError(
            f"Expected protocol {PROTOCOL_VERSION}, got {context.protocol_version!r}"
        )
    if context.client_capabilities is None:
        raise RuntimeError("Stateless request did not carry client capabilities")

    params = context.request_context.session.client_params
    if params is None or params.client_info.name != EXPECTED_CPP_CLIENT_NAME:
        raise RuntimeError(
            f"Stateless request did not carry expected clientInfo: {params!r}"
        )


def main() -> int:
    args = parse_args()
    server = MCPServer(
        "python-modern-reference-server",
        version="2.0.0",
        instructions="Python v2 stateless reference server for C++ interop.",
        token_verifier=StaticTokenVerifier(args.token),
        auth=AuthSettings(
            issuer_url="https://auth.integration.example",
            resource_server_url=f"http://{args.host}:{args.port}",
            required_scopes=["mcp:read"],
        ),
        cache_hints={"tools/list": CacheHint(ttl_ms=300, scope="private")},
    )

    @server.tool(name="python_modern_echo", description="Echo text in stateless mode")
    async def python_modern_echo(text: str, context: Context[Any, Any]) -> str:
        assert_modern_context(context)
        return f"python modern echo: {text}"

    @server.resource(
        "resource://python-modern-server/info",
        name="python-modern-server-info",
        description="Python v2 stateless reference resource",
    )
    def server_info() -> str:
        return "python modern reference server resource"

    @server.prompt(
        name="python_modern_prompt",
        description="Returns a prompt containing the supplied topic",
    )
    async def python_modern_prompt(topic: str) -> str:
        return f"Python modern prompt topic: {topic}"

    print(
        f"reference_python_server_v2 endpoint=http://{args.host}:{args.port}{args.path}",
        flush=True,
    )
    server.run(
        transport="streamable-http",
        host=args.host,
        port=args.port,
        streamable_http_path=args.path,
        json_response=True,
        stateless_http=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

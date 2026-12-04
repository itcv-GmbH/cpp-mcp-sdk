#!/usr/bin/env python3
"""Python `mcp` v2 resource server for the C++ client interop of the auth extensions.

Stateless Streamable HTTP on an ephemeral loopback port, printed as
`reference_python_resource_server_v2 endpoint=<url>`. Authorization is the SDK's own
(`AuthSettings` + `TokenVerifier`): RFC 9728 metadata naming --issuer, 401/403 challenges with
`resource_metadata`, required scope --required-scope, and the RFC 8707 audience check against
the endpoint URL. The test-owned verifier checks the JWT signature against --jwks-uri (PyJWT),
`iss` and `exp`, and hands `aud` to the SDK as the token's resource. `whoami` reports the
verified token and the extensions the calling client declared. Stops on stdin EOF or SIGTERM.
"""

import argparse
import json
import socket
import sys
import threading
from typing import Any

import anyio
import jwt
import uvicorn
from mcp.server import MCPServer
from mcp.server.auth.middleware.auth_context import get_access_token
from mcp.server.auth.provider import AccessToken, TokenVerifier
from mcp.server.auth.settings import AuthSettings
from mcp.server.mcpserver import Context


class JwksTokenVerifier(TokenVerifier):
    def __init__(self, issuer: str, jwks_uri: str) -> None:
        self._issuer = issuer
        self._keys = jwt.PyJWKClient(jwks_uri, cache_keys=False, cache_jwk_set=False, timeout=5)

    async def verify_token(self, token: str) -> AccessToken | None:
        try:
            key = await anyio.to_thread.run_sync(self._keys.get_signing_key_from_jwt, token)
            claims = jwt.decode(
                token,
                key.key,
                algorithms=["RS256", "ES256"],
                issuer=self._issuer,
                options={"verify_aud": False, "require": ["iss", "sub", "aud", "exp"]},
            )
        except jwt.PyJWTError:
            return None
        audience = claims["aud"]
        resource = audience if isinstance(audience, str) else (audience[0] if len(audience) == 1 else None)
        return AccessToken(
            token=token,
            client_id=str(claims.get("client_id", "")),
            scopes=str(claims.get("scope", "")).split(),
            expires_at=int(claims["exp"]),
            resource=resource,
            subject=str(claims["sub"]),
        )


def whoami(ctx: Context[Any]) -> str:
    token = get_access_token()
    capabilities = ctx.client_capabilities
    extensions = capabilities.extensions if capabilities is not None and capabilities.extensions else {}
    return json.dumps(
        {
            "subject": token.subject if token else None,
            "clientId": token.client_id if token else None,
            "scopes": token.scopes if token else None,
            "resource": token.resource if token else None,
            "extensions": sorted(extensions),
            "protocolVersion": ctx.protocol_version,
        }
    )


def stop_on_stdin_eof(server: uvicorn.Server) -> None:
    sys.stdin.read()
    server.should_exit = True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--issuer", required=True)
    parser.add_argument("--jwks-uri", required=True)
    parser.add_argument("--required-scope", default="mcp:read")
    args = parser.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind((args.host, 0))
    sock.listen(64)
    endpoint = f"http://{args.host}:{sock.getsockname()[1]}/mcp"

    mcp_server = MCPServer(
        "python-resource-server",
        version="2.0.0",
        token_verifier=JwksTokenVerifier(args.issuer, args.jwks_uri),
        auth=AuthSettings(
            issuer_url=args.issuer,
            resource_server_url=endpoint,
            required_scopes=[args.required_scope],
            # The SDK's RFC 8707 audience check (off by default in 2.2.0).
            validate_token_resource=True,
        ),
    )
    mcp_server.add_tool(whoami, name="whoami", description="Reports the verified token and declared extensions")
    app = mcp_server.streamable_http_app(json_response=True, stateless_http=True, host=args.host)

    server = uvicorn.Server(uvicorn.Config(app, log_level="warning", access_log=False))
    threading.Thread(target=stop_on_stdin_eof, args=(server,), daemon=True).start()
    print(f"reference_python_resource_server_v2 endpoint={endpoint}", flush=True)
    server.run(sockets=[sock])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

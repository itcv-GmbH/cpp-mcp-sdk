#!/usr/bin/env python3
"""Auth extensions (OCC, EMA) and JWT verifier (JWV) interop with `mcp==2.2.0` (lane L3).

A test-owned authorization server and enterprise IdP (python/oauth_test_server.py: Starlette,
uvicorn and PyJWT as shipped with `mcp`) runs in this process. Against it:
- python-*: the Python providers (`ClientCredentialsOAuthProvider`,
  `PrivateKeyJWTOAuthProvider`, `IdentityAssertionOAuthProvider`) against the C++ resource
  server fixture, which verifies tokens with `mcp::auth::jwt::AccessTokenVerifier` and a
  `JwksCache` pointed at the test AS (HTTPS with a throwaway CA, since the C++ server requires
  an https resource identifier);
- cpp-resource-server-*: AS-issued bad tokens through the real C++ stack, key rotation and a
  JWKS outage, counting JWKS requests at the AS;
- cpp-client-*: the C++ `OAuthClientCredentialsProvider` and
  `EnterpriseManagedAuthorizationProvider` against a Python `mcp` resource server
  validating the same AS's tokens.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import re
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

# The helpers live in tests/integration/python but are imported as top-level modules: that
# package's __init__ pulls in the v1 lane's httpx, which the v2 venv does not have.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "python"))

import ext_interop  # noqa: E402
import httpx2  # noqa: E402
from ext_interop import PROTOCOL_VERSION, ProcessGroup, TlsMaterial, require  # noqa: E402
from mcp import Client  # noqa: E402
from mcp.client import advertise  # noqa: E402
from mcp.client.auth.extensions.client_credentials import (  # noqa: E402
    ClientCredentialsOAuthProvider,
    PrivateKeyJWTOAuthProvider,
    SignedJWTParameters,
)
from mcp.client.auth.extensions.identity_assertion import IdentityAssertionOAuthProvider  # noqa: E402
from mcp.client.streamable_http import streamable_http_client  # noqa: E402
from oauth_test_server import (  # noqa: E402
    GRANT_CLIENT_CREDENTIALS,
    GRANT_JWT_BEARER,
    GRANT_TOKEN_EXCHANGE,
    TOKEN_TYPE_ID_JAG,
    TOKEN_TYPE_ID_TOKEN,
    ClientRegistration,
    TestAuthorizationServer,
    generate_key,
)

OCC_ID = "io.modelcontextprotocol/oauth-client-credentials"
EMA_ID = "io.modelcontextprotocol/enterprise-managed-authorization"
APPS_ID = "io.modelcontextprotocol/ui"
SCOPE = "mcp:read"
CPP_RS_READY = re.compile(r"cpp jwt resource server listening on (https://\S+)")
PYTHON_RS_READY = re.compile(r"reference_python_resource_server_v2 endpoint=(http://\S+)")
SCENARIOS = (
    "python-client-credentials-basic",
    "python-private-key-jwt",
    "python-identity-assertion",
    "cpp-resource-server-negatives",
    "cpp-resource-server-jwks-rotation",
    "cpp-client-credentials",
    "cpp-client-expired-token",
    "cpp-client-insufficient-scope",
    "cpp-client-auth-failure-reporting",
    "cpp-client-enterprise",
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--scenario", required=True, choices=SCENARIOS)
    parser.add_argument("--cpp-resource-server", help="C++ JWT resource server fixture (python-*, cpp-resource-server-*)")
    parser.add_argument("--cpp-client", help="C++ OAuth client fixture (cpp-client-*)")
    parser.add_argument("--python-resource-server-script", help="Python resource server fixture (cpp-client-*)")
    return parser.parse_args()


# --------------------------------------------------------------------------- helpers


def www_authenticate_parameters(response: httpx2.Response) -> dict[str, str]:
    header = response.headers.get("www-authenticate", "")
    require(header.lower().startswith("bearer"), f"HTTP {response.status_code} without a Bearer challenge: {header!r}")
    return dict(re.findall(r'([A-Za-z_]+)="([^"]*)"', header))


def discover_payload() -> dict[str, Any]:
    return {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "server/discover",
        "params": {
            "_meta": {
                "io.modelcontextprotocol/protocolVersion": PROTOCOL_VERSION,
                "io.modelcontextprotocol/clientCapabilities": {},
                "io.modelcontextprotocol/clientInfo": {"name": "raw-auth-probe", "version": "1.0.0"},
            }
        },
    }


def raw_discover(endpoint: str, tls: TlsMaterial, token: str | None) -> httpx2.Response:
    headers = {
        "Accept": "application/json, text/event-stream",
        "MCP-Protocol-Version": PROTOCOL_VERSION,
        "Mcp-Method": "server/discover",
    }
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"
    return httpx2.post(endpoint, json=discover_payload(), headers=headers, verify=tls.client_context(), timeout=15.0)


def raw_client_credentials_token(server: TestAuthorizationServer, client_id: str, secret: str, resource: str) -> str:
    response = httpx2.post(
        server.token_endpoint,
        data={"grant_type": GRANT_CLIENT_CREDENTIALS, "resource": resource, "scope": SCOPE},
        auth=(client_id, secret),
        timeout=10.0,
    )
    require(response.status_code == 200, f"test AS refused {client_id}: {response.status_code} {response.text}")
    return str(response.json()["access_token"])


def start_cpp_resource_server(
    group: ProcessGroup, executable: str, tls: TlsMaterial, server: TestAuthorizationServer, *extra: str
) -> str:
    port = ext_interop.find_free_port()
    resource = f"https://127.0.0.1:{port}/mcp"
    argv = [
        executable,
        "--port",
        str(port),
        "--tls-cert",
        str(tls.certificate_chain_file),
        "--tls-key",
        str(tls.private_key_file),
        "--resource",
        resource,
        "--issuer",
        server.issuer,
        "--jwks-uri",
        server.jwks_uri,
        *extra,
    ]
    endpoint = group.start(argv, "cpp jwt resource server").wait_for_line(CPP_RS_READY).group(1)
    require(endpoint == resource, f"C++ resource server listens on {endpoint}, expected {resource}")
    return endpoint


def start_python_resource_server(group: ProcessGroup, script: str, server: TestAuthorizationServer) -> str:
    argv = [sys.executable, script, "--issuer", server.issuer, "--jwks-uri", server.jwks_uri, "--required-scope", SCOPE]
    return group.start(argv, "python resource server").wait_for_line(PYTHON_RS_READY).group(1)


def interactive_endpoints_unused(server: TestAuthorizationServer) -> None:
    require(server.count("/as/authorize") == 0, "a non-interactive flow reached the authorization endpoint")
    require(server.count("/as/register") == 0, "a pre-registered client attempted dynamic registration")


async def connect_python_client(endpoint: str, tls: TlsMaterial, auth: httpx2.Auth, declare: str) -> dict[str, Any]:
    """Runs server/discover and whoami through `auth`; returns what the C++ server reported."""
    async with httpx2.AsyncClient(auth=auth, verify=tls.client_context(), timeout=20.0) as http_client:
        transport = streamable_http_client(endpoint, http_client=http_client)
        async with Client(transport, mode="auto", cache=None, extensions=[advertise(declare)]) as client:
            require(client.protocol_version == PROTOCOL_VERSION, f"negotiated {client.protocol_version!r}")
            advertised = client.server_capabilities.extensions or {}
            require(advertised.get(OCC_ID) == {} and advertised.get(EMA_ID) == {}, f"C++ auth extension advertisements: {advertised!r}")
            # A server that did not enable Apps does not advertise it.
            require(APPS_ID not in advertised, f"C++ server advertised Apps without enabling it: {advertised!r}")
            result = await client.call_tool("whoami", {})
            require(not result.is_error, f"whoami failed: {result}")
            return json.loads(result.content[0].text)


def single_request(requests: list[dict[str, Any]], description: str) -> dict[str, Any]:
    require(len(requests) == 1, f"expected exactly one {description}, the test AS saw {len(requests)}: {requests!r}")
    return requests[0]


def requests_for(server: TestAuthorizationServer, endpoint: str, client_id: str, grant_type: str | None = None) -> list[dict[str, Any]]:
    return [
        request
        for request in server.token_requests(endpoint)
        if request.get("client_id") == client_id and (grant_type is None or request.get("grant_type") == grant_type)
    ]


# --------------------------------------------------------------------------- python client -> C++ resource server


async def python_client_credentials_basic(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, tls: TlsMaterial) -> None:
    server.register_client(ClientRegistration("py-basic", secret="py-basic-secret"))
    endpoint = start_cpp_resource_server(group, args.cpp_resource_server, tls, server)

    unauthenticated = raw_discover(endpoint, tls, None)
    require(unauthenticated.status_code == 401, f"unauthenticated request got HTTP {unauthenticated.status_code}")
    challenge = www_authenticate_parameters(unauthenticated)
    metadata_url = endpoint.replace("/mcp", "/.well-known/oauth-protected-resource/mcp")
    require(challenge.get("resource_metadata") == metadata_url, f"401 challenge: {challenge!r}")

    provider = ClientCredentialsOAuthProvider(
        server_url=endpoint,
        storage=ext_interop.MemoryTokenStorage(),
        client_id="py-basic",
        client_secret="py-basic-secret",
        token_endpoint_auth_method="client_secret_basic",
        issuer=server.issuer,
    )
    report = await connect_python_client(endpoint, tls, provider, OCC_ID)
    require(report == {"protocolVersion": PROTOCOL_VERSION, "extensions": [OCC_ID]}, f"C++ whoami: {report!r}")

    request = single_request(requests_for(server, "as", "py-basic"), "token request from py-basic")
    require(
        request["grant_type"] == GRANT_CLIENT_CREDENTIALS
        and request["auth_method"] == "client_secret_basic"
        and request["resource"] == endpoint
        and request["scope"] == SCOPE
        and request["outcome"] == "issued",
        f"token request: {request!r}",
    )
    interactive_endpoints_unused(server)
    require(server.count("/as/jwks") == 1, f"C++ verifier fetched the JWKS {server.count('/as/jwks')} times for one token")


async def python_private_key_jwt(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, tls: TlsMaterial) -> None:
    client_key = generate_key("py-pkjwt-key", "RS256")
    server.register_client(ClientRegistration("py-pkjwt", public_key_pem=client_key.public_pem()))
    endpoint = start_cpp_resource_server(group, args.cpp_resource_server, tls, server)

    assertion = SignedJWTParameters(issuer="py-pkjwt", subject="py-pkjwt", signing_key=client_key.private_pem(), signing_algorithm="RS256")
    provider = PrivateKeyJWTOAuthProvider(
        server_url=endpoint,
        storage=ext_interop.MemoryTokenStorage(),
        client_id="py-pkjwt",
        assertion_provider=assertion.create_assertion_provider(),
        issuer=server.issuer,
    )
    report = await connect_python_client(endpoint, tls, provider, OCC_ID)
    require(report["extensions"] == [OCC_ID], f"C++ whoami: {report!r}")

    request = single_request(requests_for(server, "as", "py-pkjwt"), "token request from py-pkjwt")
    require(
        request["auth_method"] == "private_key_jwt"
        and request["client_assertion_type"] == "urn:ietf:params:oauth:client-assertion-type:jwt-bearer"
        and request["resource"] == endpoint
        and request["outcome"] == "issued",
        f"token request: {request!r}",
    )
    interactive_endpoints_unused(server)


async def python_identity_assertion(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, tls: TlsMaterial) -> None:
    server.register_client(ClientRegistration("py-ema", secret="py-ema-secret"))
    server.register_idp_client(ClientRegistration("py-idp-client", secret="py-idp-secret", resource_client_id="py-ema"))
    endpoint = start_cpp_resource_server(group, args.cpp_resource_server, tls, server)
    issued: list[str] = []

    async def fetch_id_jag(audience: str, resource: str) -> str:
        # Leg 1 (deployment-specific for the Python SDK): token exchange at the test IdP.
        async with httpx2.AsyncClient(timeout=10.0) as http_client:
            response = await http_client.post(
                server.idp_token_endpoint,
                data={
                    "grant_type": GRANT_TOKEN_EXCHANGE,
                    "requested_token_type": TOKEN_TYPE_ID_JAG,
                    "subject_token": server.mint_id_token(subject="alice", audience="py-idp-client"),
                    "subject_token_type": TOKEN_TYPE_ID_TOKEN,
                    "audience": audience,
                    "resource": resource,
                    "scope": SCOPE,
                },
                auth=("py-idp-client", "py-idp-secret"),
            )
        require(response.status_code == 200, f"test IdP refused the exchange: {response.text}")
        issued.append(response.json()["access_token"])
        return issued[-1]

    provider = IdentityAssertionOAuthProvider(
        server_url=endpoint,
        storage=ext_interop.MemoryTokenStorage(),
        client_id="py-ema",
        client_secret="py-ema-secret",
        issuer=server.issuer,
        assertion_provider=fetch_id_jag,
    )
    report = await connect_python_client(endpoint, tls, provider, EMA_ID)
    require(report["extensions"] == [EMA_ID], f"C++ whoami: {report!r}")

    exchange = single_request(requests_for(server, "idp", "py-idp-client"), "token exchange")
    require(exchange["audience"] == server.issuer and exchange["resource"] == endpoint, f"token exchange: {exchange!r}")
    grant = single_request(requests_for(server, "as", "py-ema"), "jwt-bearer request")
    require(
        grant["grant_type"] == GRANT_JWT_BEARER and grant["has_assertion"] and grant["resource"] == endpoint and grant["outcome"] == "issued",
        f"jwt-bearer request: {grant!r}",
    )
    interactive_endpoints_unused(server)

    # Negative: the ID-JAG itself is no access token for this resource (IdP issuer and key).
    refused = raw_discover(endpoint, tls, issued[0])
    require(refused.status_code == 401, f"an ID-JAG presented as a bearer token got HTTP {refused.status_code}")
    require(www_authenticate_parameters(refused).get("error") == "invalid_token", "ID-JAG refusal is not invalid_token")


# --------------------------------------------------------------------------- C++ resource server through the real stack


def cpp_resource_server_negatives(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, tls: TlsMaterial) -> None:
    endpoint = start_cpp_resource_server(group, args.cpp_resource_server, tls, server)
    metadata_url = endpoint.replace("/mcp", "/.well-known/oauth-protected-resource/mcp")

    server.register_client(ClientRegistration("rs-good", secret="s"))
    server.register_client(ClientRegistration("rs-wrong-aud", secret="s", audience_override="https://other-resource.example/mcp"))
    server.register_client(ClientRegistration("rs-no-scope", secret="s", granted_scope_override=""))
    server.register_client(ClientRegistration("rs-expired", secret="s", expired_tokens_remaining=1))

    # Control: an AS-issued token for this resource is accepted.
    accepted = raw_discover(endpoint, tls, raw_client_credentials_token(server, "rs-good", "s", endpoint))
    require(accepted.status_code == 200, f"valid token got HTTP {accepted.status_code}: {accepted.text}")

    cases = {
        "wrong audience": raw_client_credentials_token(server, "rs-wrong-aud", "s", endpoint),
        "expired": raw_client_credentials_token(server, "rs-expired", "s", endpoint),
        "foreign issuer": server.mint_access_token(
            subject="rs-good", client_id="rs-good", audience=endpoint, scope=SCOPE, issuer="https://foreign-issuer.example/as"
        ),
        "unpublished key": server.mint_access_token(
            subject="rs-good", client_id="rs-good", audience=endpoint, scope=SCOPE, key=generate_key("never-published", "ES256")
        ),
    }
    for name, token in cases.items():
        response = raw_discover(endpoint, tls, token)
        require(response.status_code == 401, f"{name} token got HTTP {response.status_code}: {response.text}")
        challenge = www_authenticate_parameters(response)
        require(
            challenge.get("error") == "invalid_token" and challenge.get("resource_metadata") == metadata_url,
            f"{name} token challenge: {challenge!r}",
        )

    response = raw_discover(endpoint, tls, raw_client_credentials_token(server, "rs-no-scope", "s", endpoint))
    require(response.status_code == 403, f"token without the required scope got HTTP {response.status_code}: {response.text}")
    challenge = www_authenticate_parameters(response)
    require(
        challenge.get("error") == "insufficient_scope" and challenge.get("scope") == SCOPE and challenge.get("resource_metadata") == metadata_url,
        f"insufficient-scope challenge: {challenge!r}",
    )


def cpp_resource_server_jwks_rotation(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, tls: TlsMaterial) -> None:
    refresh_seconds, fetch_spacing_seconds = 3, 1
    endpoint = start_cpp_resource_server(
        group,
        args.cpp_resource_server,
        tls,
        server,
        "--jwks-refresh-interval",
        str(refresh_seconds),
        "--jwks-maximum-age",
        "60",
        "--jwks-min-fetch-interval",
        str(fetch_spacing_seconds),
    )
    server.register_client(ClientRegistration("rotation", secret="s"))

    def status(token: str) -> int:
        return raw_discover(endpoint, tls, token).status_code

    def jwks_fetches() -> int:
        return server.count("/as/jwks", "GET")

    old_key = server.signing_key
    old_token = raw_client_credentials_token(server, "rotation", "s", endpoint)
    require(status(old_token) == 200 and jwks_fetches() == 1, f"first token: fetches={jwks_fetches()}")
    require(status(old_token) == 200 and jwks_fetches() == 1, "a cached key was fetched again")

    # Rotation: the AS signs with a new key and publishes both.
    time.sleep(fetch_spacing_seconds + 0.3)
    new_key = generate_key("as-es256-2", "ES256")
    server.rotate_signing_key(new_key, keep_previous=True)
    new_token = raw_client_credentials_token(server, "rotation", "s", endpoint)
    require(status(new_token) == 200, "the first token signed with the new key was refused")
    require(jwks_fetches() == 2, f"rotation took {jwks_fetches() - 1} JWKS refetches, expected exactly one")
    require(status(old_token) == 200 and jwks_fetches() == 2, "the still-published old key stopped verifying")

    # The AS withdraws the old key; once the cache refreshes, its tokens are refused.
    server.publish([new_key])
    time.sleep(refresh_seconds + 0.3)
    require(status(old_token) == 401, "a token signed with a withdrawn key was accepted after the refresh")
    require(jwks_fetches() == 3, f"refresh after withdrawal: fetches={jwks_fetches()}")
    require(status(new_token) == 200, "the current key stopped verifying")
    require(old_key.kid != new_key.kid, "rotation reused a kid")

    # Outage: the JWKS endpoint fails. Cached keys keep verifying; unknown keys are refused.
    server.set_jwks_available(False)
    time.sleep(refresh_seconds + 0.3)
    require(status(new_token) == 200, "a token signed with a cached key was refused during the JWKS outage")
    require(jwks_fetches() == 4, f"a stale cache did not try to refresh during the outage: fetches={jwks_fetches()}")
    time.sleep(fetch_spacing_seconds + 0.3)
    unknown = server.mint_access_token(
        subject="rotation", client_id="rotation", audience=endpoint, scope=SCOPE, key=generate_key("as-es256-unknown", "ES256")
    )
    require(status(unknown) == 401, "a token signed with an unknown key was accepted during the JWKS outage")
    require(jwks_fetches() == 5, f"the unknown kid did not cause exactly one (failed) refetch: fetches={jwks_fetches()}")


# --------------------------------------------------------------------------- C++ client -> Python resource server


def run_cpp_client(args: argparse.Namespace, endpoint: str, *options: str) -> dict[str, Any]:
    completed = ext_interop.run_fixture([args.cpp_client, "--endpoint", endpoint, *options])
    require(completed.returncode == 0, f"C++ OAuth client {options} failed with exit {completed.returncode}:\n{completed.stdout}\n{completed.stderr}")
    return json.loads(completed.stdout.strip().splitlines()[-1])


def check_whoami(report: dict[str, Any], *, endpoint: str, client_id: str, subject: str, extension: str) -> None:
    expected = {
        "subject": subject,
        "clientId": client_id,
        "scopes": [SCOPE],
        "resource": endpoint,
        "extensions": [extension],
        "protocolVersion": PROTOCOL_VERSION,
    }
    require(report == expected, f"Python whoami reported {report!r}, expected {expected!r}")


def cpp_client_credentials(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, work: Path) -> None:
    endpoint = start_python_resource_server(group, args.python_resource_server_script, server)
    server.register_client(ClientRegistration("cpp-basic", secret="cpp-basic-secret"))
    signing_key = generate_key("cpp-pkjwt-key", "ES256")
    server.register_client(ClientRegistration("cpp-pkjwt", public_key_pem=signing_key.public_pem()))
    key_file = work / "cpp-pkjwt.pem"
    key_file.write_text(signing_key.private_pem())

    summary = run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "cpp-basic", "--client-secret", "cpp-basic-secret")
    check_whoami(summary["whoami"][0], endpoint=endpoint, client_id="cpp-basic", subject="cpp-basic", extension=OCC_ID)
    request = single_request(requests_for(server, "as", "cpp-basic"), "token request from cpp-basic")
    require(
        request["grant_type"] == GRANT_CLIENT_CREDENTIALS
        and request["auth_method"] == "client_secret_basic"
        and request["resource"] == endpoint
        and request["scope"] == SCOPE,
        f"token request: {request!r}",
    )
    require(server.count("/.well-known/oauth-authorization-server/as") >= 1, "the C++ client never fetched the AS metadata")

    summary = run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "cpp-pkjwt", "--private-key-file", str(key_file))
    check_whoami(summary["whoami"][0], endpoint=endpoint, client_id="cpp-pkjwt", subject="cpp-pkjwt", extension=OCC_ID)
    request = single_request(requests_for(server, "as", "cpp-pkjwt"), "token request from cpp-pkjwt")
    require(
        request["auth_method"] == "private_key_jwt" and request["resource"] == endpoint and request["scope"] == SCOPE,
        f"token request: {request!r}",
    )
    interactive_endpoints_unused(server)


def cpp_client_expired_token(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer) -> None:
    endpoint = start_python_resource_server(group, args.python_resource_server_script, server)
    # The first token expires at the resource server while the client still trusts it (the
    # AS claimed a full lifetime): the second call gets a 401 and re-acquires exactly once.
    server.register_client(ClientRegistration("cpp-expiring", secret="s", short_lived_tokens_remaining=1))
    summary = run_cpp_client(
        args, endpoint, "--flow", "client-credentials", "--client-id", "cpp-expiring", "--client-secret", "s", "--calls", "2", "--pause-ms", "3500"
    )
    for report in summary["whoami"]:
        check_whoami(report, endpoint=endpoint, client_id="cpp-expiring", subject="cpp-expiring", extension=OCC_ID)
    attempts = requests_for(server, "as", "cpp-expiring")
    require(len(attempts) == 2, f"expired token: expected exactly one re-acquisition, the AS saw {len(attempts)} token requests")


def cpp_client_insufficient_scope(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer) -> None:
    endpoint = start_python_resource_server(group, args.python_resource_server_script, server)
    # Control: the same server answers a client whose tokens carry the scope.
    server.register_client(ClientRegistration("cpp-with-scope", secret="s"))
    summary = run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "cpp-with-scope", "--client-secret", "s")
    check_whoami(summary["whoami"][0], endpoint=endpoint, client_id="cpp-with-scope", subject="cpp-with-scope", extension=OCC_ID)

    # Every token lacks the required scope: the call fails (the fixture exits non-zero if it
    # returns a result) and the 403 insufficient_scope causes no step-up token request.
    server.register_client(ClientRegistration("cpp-no-scope", secret="s", granted_scope_override=""))
    run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "cpp-no-scope", "--client-secret", "s", "--expect", "refused")
    attempts = requests_for(server, "as", "cpp-no-scope")
    require(len(attempts) == 1, f"missing scope: expected no further token request, the AS saw {len(attempts)}")


def enterprise_arguments(server: TestAuthorizationServer, *, client_id: str, idp_client_id: str, subject_token_file: Path) -> list[str]:
    return [
        "--flow",
        "enterprise",
        "--client-id",
        client_id,
        "--client-secret",
        f"{client_id}-secret",
        "--idp-issuer",
        server.idp_issuer,
        "--idp-token-endpoint",
        server.idp_token_endpoint,
        "--idp-client-id",
        idp_client_id,
        "--idp-client-secret",
        f"{idp_client_id}-secret",
        "--subject-token-file",
        str(subject_token_file),
    ]


def cpp_client_auth_failure_reporting(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, work: Path) -> None:
    """An authorization failure on the client's first request (the server/discover probe of
    Client::start()) reaches the application as such: HTTP 401 or 403 with its status, a refused
    token exchange as the typed EnterpriseAuthorizationError. The probe never falls back to the
    legacy handshake, so nothing is sent or exchanged twice. Every expectation is checked and all
    violations are reported together."""
    endpoint = start_python_resource_server(group, args.python_resource_server_script, server)
    problems: list[str] = []

    # Missing scope: the application must learn that the server answered 403.
    server.register_client(ClientRegistration("gap-no-scope", secret="s", granted_scope_override=""))
    refused = run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "gap-no-scope", "--client-secret", "s", "--expect", "refused")
    if "403" not in refused["refused"]:
        problems.append(f"a 403 insufficient_scope reached the application as {refused['refused']!r}")

    # Wrong audience: every token is refused with 401. The probe goes out without a token (the
    # provider has none before the first challenge); the 401 challenge leads to exactly one token
    # request and one retry (AU0-07), whose 401 reaches the application. A second token request
    # would mean a further retry or a legacy re-send.
    server.register_client(ClientRegistration("gap-wrong-aud", secret="s", audience_override="http://127.0.0.1:9/other"))
    refused = run_cpp_client(args, endpoint, "--flow", "client-credentials", "--client-id", "gap-wrong-aud", "--client-secret", "s", "--expect", "refused")
    attempts = len(requests_for(server, "as", "gap-wrong-aud"))
    if attempts != 1:
        problems.append(f"a token refused with 401 caused {attempts} token requests, expected exactly one (after the challenge, refused on the single retry)")
    if "401" not in refused["refused"]:
        problems.append(f"a 401 invalid_token reached the application as {refused['refused']!r}")

    # Token exchange answered with the wrong issued_token_type: the application must get the
    # typed EnterpriseAuthorizationError, after exactly one identity assertion and exchange.
    server.register_client(ClientRegistration("gap-ema", secret="gap-ema-secret"))
    server.register_idp_client(
        ClientRegistration(
            "gap-idp-bad",
            secret="gap-idp-bad-secret",
            resource_client_id="gap-ema",
            issued_token_type_override="urn:ietf:params:oauth:token-type:access_token",
        )
    )
    subject_token_file = work / "gap-id-token.jwt"
    subject_token_file.write_text(server.mint_id_token(subject="bob", audience="gap-idp-bad"))
    refused = run_cpp_client(
        args, endpoint, *enterprise_arguments(server, client_id="gap-ema", idp_client_id="gap-idp-bad", subject_token_file=subject_token_file), "--expect", "refused"
    )
    if refused.get("enterpriseReason") != "invalid_token_exchange_response":
        problems.append(f"a token exchange with the wrong issued_token_type reached the application as {refused!r}")
    exchanges = len(requests_for(server, "idp", "gap-idp-bad"))
    if refused["assertionCallbacks"] != 1 or exchanges != 1:
        problems.append(f"one refused exchange ran the identity assertion callback {refused['assertionCallbacks']} times and {exchanges} token exchanges")

    require(not problems, "authorization failures on the first request:\n- " + "\n- ".join(problems))


def cpp_client_enterprise(group: ProcessGroup, args: argparse.Namespace, server: TestAuthorizationServer, work: Path) -> None:
    endpoint = start_python_resource_server(group, args.python_resource_server_script, server)
    server.register_client(ClientRegistration("cpp-ema", secret="cpp-ema-secret", short_lived_tokens_remaining=1))
    server.register_idp_client(ClientRegistration("cpp-idp-client", secret="cpp-idp-client-secret", resource_client_id="cpp-ema"))
    server.register_idp_client(
        ClientRegistration(
            "cpp-idp-bad",
            secret="cpp-idp-bad-secret",
            resource_client_id="cpp-ema",
            issued_token_type_override="urn:ietf:params:oauth:token-type:access_token",
        )
    )
    id_token_file = work / "id-token.jwt"
    id_token_file.write_text(server.mint_id_token(subject="bob", audience="cpp-idp-client"))
    bad_id_token_file = work / "id-token-bad.jwt"
    bad_id_token_file.write_text(server.mint_id_token(subject="bob", audience="cpp-idp-bad"))

    # Both legs; the first access token expires at the resource server between the two calls,
    # so the second call proves the client recovers from the 401 (EMA-05) without a new
    # identity assertion.
    summary = run_cpp_client(
        args,
        endpoint,
        *enterprise_arguments(server, client_id="cpp-ema", idp_client_id="cpp-idp-client", subject_token_file=id_token_file),
        "--calls",
        "2",
        "--pause-ms",
        "3500",
    )
    for report in summary["whoami"]:
        check_whoami(report, endpoint=endpoint, client_id="cpp-ema", subject="bob", extension=EMA_ID)
    require(summary["assertionCallbacks"] == 1, f"identity assertion callback ran {summary['assertionCallbacks']} times")

    exchange = single_request(requests_for(server, "idp", "cpp-idp-client"), "token exchange at the IdP")
    require(
        exchange["grant_type"] == GRANT_TOKEN_EXCHANGE
        and exchange["requested_token_type"] == TOKEN_TYPE_ID_JAG
        and exchange["subject_token_type"] == TOKEN_TYPE_ID_TOKEN
        and exchange["has_subject_token"]
        and exchange["audience"] == server.issuer
        and exchange["resource"] == endpoint
        and exchange["auth_method"] == "client_secret_basic"
        and exchange["outcome"] == "issued",
        f"token exchange: {exchange!r}",
    )
    grants = requests_for(server, "as", "cpp-ema", GRANT_JWT_BEARER)
    require(len(grants) == 2, f"expected the ID-JAG presented twice (initial and after the expired token), saw {len(grants)}")
    for grant in grants:
        require(
            grant["has_assertion"] and grant["resource"] == endpoint and grant["auth_method"] == "client_secret_basic" and grant["outcome"] == "issued",
            f"jwt-bearer request: {grant!r}",
        )
    interactive_endpoints_unused(server)

    # Negative: an exchange response whose issued_token_type is not the ID-JAG URN is refused
    # (the call fails) and nothing reaches the resource authorization server. How the failure is
    # reported is checked by cpp-client-auth-failure-reporting.
    before = len(requests_for(server, "as", "cpp-ema"))
    run_cpp_client(
        args, endpoint, *enterprise_arguments(server, client_id="cpp-ema", idp_client_id="cpp-idp-bad", subject_token_file=bad_id_token_file), "--expect", "refused"
    )
    require(len(requests_for(server, "as", "cpp-ema")) == before, "the client presented a token whose issued_token_type was wrong")


# --------------------------------------------------------------------------- driver


async def run(args: argparse.Namespace) -> None:
    server = TestAuthorizationServer()
    server.start()
    try:
        with tempfile.TemporaryDirectory(prefix="mcp-auth-interop-") as directory, ext_interop.managed_processes() as group:
            work = Path(directory)
            if args.scenario.startswith(("python-", "cpp-resource-server-")):
                require(args.cpp_resource_server is not None, "--cpp-resource-server is required")
                tls = ext_interop.make_tls_material(work)
                handlers = {
                    "python-client-credentials-basic": python_client_credentials_basic,
                    "python-private-key-jwt": python_private_key_jwt,
                    "python-identity-assertion": python_identity_assertion,
                }
                if args.scenario in handlers:
                    await handlers[args.scenario](group, args, server, tls)
                elif args.scenario == "cpp-resource-server-negatives":
                    cpp_resource_server_negatives(group, args, server, tls)
                else:
                    cpp_resource_server_jwks_rotation(group, args, server, tls)
            else:
                require(args.cpp_client is not None and args.python_resource_server_script is not None, "--cpp-client and --python-resource-server-script are required")
                if args.scenario == "cpp-client-credentials":
                    cpp_client_credentials(group, args, server, work)
                elif args.scenario == "cpp-client-expired-token":
                    cpp_client_expired_token(group, args, server)
                elif args.scenario == "cpp-client-insufficient-scope":
                    cpp_client_insufficient_scope(group, args, server)
                elif args.scenario == "cpp-client-auth-failure-reporting":
                    cpp_client_auth_failure_reporting(group, args, server, work)
                else:
                    cpp_client_enterprise(group, args, server, work)
    finally:
        server.stop()


def main() -> int:
    ext_interop.install_termination_handlers()
    args = parse_args()
    asyncio.run(run(args))
    print(json.dumps({"result": "ok", "script": "ext_auth_interop", "scenario": args.scenario}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

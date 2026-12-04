#!/usr/bin/env python3
"""End-to-end runs of the OAuth examples against a real Keycloak.

Each scenario creates its own realm in a running Keycloak, starts
`mcp_sdk_example_jwt_resource_server` (HTTPS on loopback, verifying Keycloak's tokens through
its JWKS) and runs one client example against it:

- occ-client-secret, occ-private-key-jwt: `mcp_sdk_example_oauth_client_credentials` with a
  client secret and with `private_key_jwt`.
- occ-wrong-secret: Keycloak refuses the client; the example fails without printing the secret.
- occ-wrong-audience: Keycloak issues a token that does not name the resource; the resource
  server refuses it.
- ema-id-jag: `mcp_sdk_example_enterprise_managed_authorization`. Keycloak is the MCP
  authorization server and accepts the ID-JAG (feature `identity-assertion-jwt`). Keycloak
  cannot issue an ID-JAG, and no other server image does, so the enterprise IdP is a stand-in
  inside this script: it answers the RFC 8693 token exchange and signs the ID-JAG.
- ema-unknown-user: the ID-JAG names a user Keycloak does not know; Keycloak refuses it.

Needs Python 3.9+, the `openssl` command and a Keycloak reachable on a loopback URL (the
examples accept plain http only there). Uses the standard library only.
"""

from __future__ import annotations

import argparse
import base64
import http.server
import json
import os
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCOPE = "mcp:tools"
TOOL_LINE = "tool: who_am_i"
ID_JAG_TOKEN_TYPE = "urn:ietf:params:oauth:token-type:id-jag"
ID_TOKEN_TYPE = "urn:ietf:params:oauth:token-type:id_token"
TOKEN_EXCHANGE_GRANT = "urn:ietf:params:oauth:grant-type:token-exchange"
IDP_ALIAS = "enterprise-idp"
IDP_CLIENT_ID = "mcp-example-at-idp"
ENTERPRISE_SUBJECT = "employee-4711"


class ScenarioError(Exception):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ScenarioError(message)


def b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("ascii")


def b64url_decode(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def openssl(*arguments: str, data: Optional[bytes] = None) -> bytes:
    completed = subprocess.run(["openssl", *arguments], input=data, capture_output=True, check=False)
    if completed.returncode != 0:
        raise ScenarioError(f"openssl {' '.join(arguments[:2])} failed: {completed.stderr.decode(errors='replace').strip()}")
    return completed.stdout


class RsaKey:
    """An RSA key pair on disk; signing and verification go through the openssl command."""

    def __init__(self, directory: Path, name: str) -> None:
        self.private_path = directory / f"{name}-key.pem"
        self.public_path = directory / f"{name}-pub.pem"
        self.key_id = f"{name}-{secrets.token_hex(4)}"
        openssl("genrsa", "-out", str(self.private_path), "2048")
        self.public_path.write_bytes(openssl("rsa", "-in", str(self.private_path), "-pubout"))

    def public_pem_body(self) -> str:
        lines = self.public_path.read_text().strip().splitlines()
        return "".join(line for line in lines if not line.startswith("-----"))

    def certificate_body(self, directory: Path, common_name: str) -> str:
        """A self-signed certificate for the key, as Keycloak stores it (base64 DER)."""
        path = directory / f"{common_name}-cert.pem"
        openssl("req", "-x509", "-new", "-key", str(self.private_path), "-subj", f"/CN={common_name}", "-days", "2", "-out", str(path))
        lines = path.read_text().strip().splitlines()
        return "".join(line for line in lines if not line.startswith("-----"))

    def sign_jwt(self, header: Dict[str, Any], claims: Dict[str, Any]) -> str:
        protected = dict(header, alg="RS256", kid=self.key_id)
        signing_input = b64url(json.dumps(protected, separators=(",", ":")).encode()) + "." + b64url(json.dumps(claims, separators=(",", ":")).encode())
        signature = openssl("dgst", "-sha256", "-sign", str(self.private_path), data=signing_input.encode("ascii"))
        return signing_input + "." + b64url(signature)

    def verify_jwt(self, token: str, directory: Path) -> Dict[str, Any]:
        parts = token.split(".")
        require(len(parts) == 3, "subject token is not a compact JWS")
        signature_path = directory / f"signature-{secrets.token_hex(4)}.bin"
        signature_path.write_bytes(b64url_decode(parts[2]))
        try:
            openssl("dgst", "-sha256", "-verify", str(self.public_path), "-signature", str(signature_path), data=(parts[0] + "." + parts[1]).encode("ascii"))
        finally:
            signature_path.unlink()
        return json.loads(b64url_decode(parts[1]))


def make_tls_certificate(directory: Path) -> Tuple[Path, Path]:
    """A self-signed certificate for 127.0.0.1; the client trusts exactly this certificate."""
    key_path = directory / "resource-server-key.pem"
    certificate_path = directory / "resource-server-cert.pem"
    config_path = directory / "resource-server-openssl.cnf"
    config_path.write_text(
        "[req]\ndistinguished_name=dn\nx509_extensions=ext\nprompt=no\n"
        "[dn]\nCN=127.0.0.1\n"
        "[ext]\nsubjectAltName=IP:127.0.0.1,DNS:localhost\nbasicConstraints=critical,CA:TRUE\nkeyUsage=critical,digitalSignature,keyCertSign\n"
    )
    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key_path), "-out", str(certificate_path), "-days", "2", "-config", str(config_path))
    return certificate_path, key_path


def free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


class Keycloak:
    """The parts of Keycloak's admin REST API the scenarios need."""

    def __init__(self, base_url: str, admin_user: str, admin_password: str) -> None:
        self.base_url = base_url.rstrip("/")
        token = self._form(
            f"{self.base_url}/realms/master/protocol/openid-connect/token",
            {"grant_type": "password", "client_id": "admin-cli", "username": admin_user, "password": admin_password},
        )
        self.admin_token = token["access_token"]
        self.realm = f"mcp-e2e-{secrets.token_hex(5)}"

    @property
    def issuer(self) -> str:
        return f"{self.base_url}/realms/{self.realm}"

    @property
    def jwks_uri(self) -> str:
        return f"{self.issuer}/protocol/openid-connect/certs"

    @staticmethod
    def _form(url: str, fields: Dict[str, str]) -> Dict[str, Any]:
        request = urllib.request.Request(url, data=urllib.parse.urlencode(fields).encode(), method="POST")
        with urllib.request.urlopen(request, timeout=30) as response:
            return json.loads(response.read())

    def _admin(self, method: str, path: str, body: Optional[Any] = None) -> Tuple[Optional[Any], Dict[str, str]]:
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(f"{self.base_url}/admin{path}", data=data, method=method)
        request.add_header("Authorization", f"Bearer {self.admin_token}")
        if data is not None:
            request.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                payload = response.read()
                return (json.loads(payload) if payload else None), dict(response.headers)
        except urllib.error.HTTPError as error:
            raise ScenarioError(f"Keycloak admin {method} {path} failed with HTTP {error.code}: {error.read().decode(errors='replace')[:500]}") from error

    def _create(self, path: str, body: Any) -> str:
        """POSTs a representation and returns the id from the Location header."""
        _, headers = self._admin("POST", path, body)
        location = headers.get("Location", "")
        require(location != "", f"Keycloak admin POST {path} returned no Location header")
        return location.rstrip("/").rsplit("/", 1)[1]

    def create_realm(self) -> None:
        self._admin("POST", "/realms", {"realm": self.realm, "enabled": True})

    def delete_realm(self) -> None:
        self._admin("DELETE", f"/realms/{self.realm}")

    def create_resource_scope(self, resource: str) -> str:
        """A client scope that puts `resource` into the access token's `aud`.

        Keycloak 26.8 ignores the RFC 8707 `resource` parameter; the audience comes from this mapper.
        """
        return self._create(
            f"/realms/{self.realm}/client-scopes",
            {
                "name": SCOPE,
                "protocol": "openid-connect",
                "attributes": {"include.in.token.scope": "true"},
                "protocolMappers": [
                    {
                        "name": "mcp-resource-audience",
                        "protocol": "openid-connect",
                        "protocolMapper": "oidc-audience-mapper",
                        "config": {"included.custom.audience": resource, "access.token.claim": "true", "id.token.claim": "false"},
                    }
                ],
            },
        )

    def create_client(self, representation: Dict[str, Any], scope_id: str, scope_kind: str = "optional") -> str:
        """Creates a confidential client; `scope_kind` is "optional" (must be requested) or "default"."""
        base = {"enabled": True, "publicClient": False, "standardFlowEnabled": False, "directAccessGrantsEnabled": False}
        client_uuid = self._create(f"/realms/{self.realm}/clients", dict(base, **representation))
        self._admin("PUT", f"/realms/{self.realm}/clients/{client_uuid}/{scope_kind}-client-scopes/{scope_id}")
        return client_uuid

    def create_identity_provider(self, issuer: str, key: RsaKey) -> None:
        """Trusts ID-JAGs signed by `key` and issued by `issuer` (JWT authorization grant)."""
        self._admin(
            "POST",
            f"/realms/{self.realm}/identity-provider/instances",
            {
                "alias": IDP_ALIAS,
                "providerId": "oidc",
                "enabled": True,
                "config": {
                    "issuer": issuer,
                    "authorizationUrl": f"{issuer}/authorize",
                    "tokenUrl": f"{issuer}/token",
                    "clientId": "keycloak-at-enterprise-idp",
                    "clientSecret": "unused",
                    "validateSignature": "true",
                    "useJwksUrl": "false",
                    "publicKeySignatureVerifier": key.public_pem_body(),
                    "publicKeySignatureVerifierKeyId": key.key_id,
                    "jwtAuthorizationGrantEnabled": "true",
                    "jwtAuthorizationGrantAssertionReuseAllowed": "false",
                    "jwtAuthorizationGrantMaxAllowedAssertionExpiration": "300",
                },
            },
        )

    def create_linked_user(self, username: str, external_subject: str) -> str:
        user_id = self._create(
            f"/realms/{self.realm}/users",
            {"username": username, "enabled": True, "email": f"{username}@example.com", "emailVerified": True, "firstName": "E2E", "lastName": "User"},
        )
        self._admin("POST", f"/realms/{self.realm}/users/{user_id}/federated-identity/{IDP_ALIAS}", {"userId": external_subject, "userName": username})
        return user_id


class EnterpriseIdp:
    """Stand-in enterprise IdP: answers the RFC 8693 token exchange with an ID-JAG.

    Only what the flow needs: it checks the request the SDK sends, verifies the ID Token it
    issued itself and signs the ID-JAG. Requests are recorded for the scenario's assertions.
    """

    def __init__(self, key: RsaKey, directory: Path, client_id_at_resource_as: str) -> None:
        self.key = key
        self.directory = directory
        self.client_id_at_resource_as = client_id_at_resource_as
        self.exchanges: List[Dict[str, str]] = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_arguments: Any) -> None:
                return

            def _reply(self, status: int, body: Dict[str, Any]) -> None:
                payload = json.dumps(body).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def do_POST(self) -> None:  # noqa: N802 (http.server naming)
                if self.path != "/token":
                    self._reply(404, {"error": "not_found"})
                    return
                length = int(self.headers.get("Content-Length", "0"))
                fields = {name: values[0] for name, values in urllib.parse.parse_qs(self.rfile.read(length).decode()).items()}
                status, body = outer.exchange(fields)
                self._reply(status, body)

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.issuer = f"http://127.0.0.1:{self.server.server_address[1]}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()

    def id_token(self, subject: str) -> str:
        now = int(time.time())
        return self.key.sign_jwt({"typ": "JWT"}, {"iss": self.issuer, "sub": subject, "aud": IDP_CLIENT_ID, "iat": now, "exp": now + 300})

    def exchange(self, fields: Dict[str, str]) -> Tuple[int, Dict[str, Any]]:
        self.exchanges.append({name: value for name, value in fields.items() if name != "subject_token"})
        expected = {"grant_type": TOKEN_EXCHANGE_GRANT, "requested_token_type": ID_JAG_TOKEN_TYPE, "subject_token_type": ID_TOKEN_TYPE, "client_id": IDP_CLIENT_ID}
        for name, value in expected.items():
            if fields.get(name) != value:
                return 400, {"error": "invalid_request", "error_description": f"{name} must be {value}"}
        if not fields.get("audience") or not fields.get("resource"):
            return 400, {"error": "invalid_request", "error_description": "audience and resource are required"}
        try:
            subject_claims = self.key.verify_jwt(fields.get("subject_token", ""), self.directory)
        except ScenarioError:
            return 400, {"error": "invalid_grant", "error_description": "subject_token signature"}
        if subject_claims.get("iss") != self.issuer or subject_claims.get("aud") != IDP_CLIENT_ID or subject_claims.get("exp", 0) < time.time():
            return 400, {"error": "invalid_grant", "error_description": "subject_token claims"}

        now = int(time.time())
        claims: Dict[str, Any] = {
            "iss": self.issuer,
            "sub": subject_claims["sub"],
            "aud": fields["audience"],
            "client_id": self.client_id_at_resource_as,
            "jti": secrets.token_hex(16),
            "iat": now,
            "exp": now + 120,
            "resource": fields["resource"],
        }
        if fields.get("scope"):
            claims["scope"] = fields["scope"]
        response: Dict[str, Any] = {
            "access_token": self.key.sign_jwt({"typ": "oauth-id-jag+jwt"}, claims),
            "issued_token_type": ID_JAG_TOKEN_TYPE,
            "token_type": "N_A",
            "expires_in": 120,
        }
        if fields.get("scope"):
            response["scope"] = fields["scope"]
        return 200, response


class ResourceServer:
    """`mcp_sdk_example_jwt_resource_server` on a loopback HTTPS port; stops on ENTER."""

    def __init__(self, executable: str, keycloak: Keycloak, directory: Path) -> None:
        self.certificate_path, key_path = make_tls_certificate(directory)
        self.port = free_loopback_port()
        self.endpoint = f"https://127.0.0.1:{self.port}/mcp"
        self.log_path = directory / "resource-server.log"
        self.arguments = [
            executable,
            "--issuer", keycloak.issuer,
            "--jwks-uri", keycloak.jwks_uri,
            "--insecure-loopback-jwks",
            "--port", str(self.port),
            "--tls-cert", str(self.certificate_path),
            "--tls-key", str(key_path),
            "--resource", self.endpoint,
            "--scope", SCOPE,
        ]  # fmt: skip
        self.process: Optional[subprocess.Popen[bytes]] = None

    def start(self) -> None:
        with self.log_path.open("wb") as log:
            self.process = subprocess.Popen(self.arguments, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise ScenarioError(f"resource server exited with {self.process.returncode}:\n{self.log()}")
            if "listening at" in self.log():
                return
            time.sleep(0.1)
        raise ScenarioError(f"resource server did not start within 30 s:\n{self.log()}")

    def log(self) -> str:
        return self.log_path.read_text(errors="replace") if self.log_path.exists() else ""

    def stop(self) -> None:
        if self.process is None or self.process.poll() is not None:
            return
        try:
            assert self.process.stdin is not None
            self.process.stdin.write(b"\n")
            self.process.stdin.flush()
            self.process.wait(timeout=20)
        except (OSError, subprocess.TimeoutExpired):
            self.process.kill()
            self.process.wait(timeout=10)


def run_client(arguments: List[str], environment: Dict[str, str], trusted_certificate: Path) -> subprocess.CompletedProcess[str]:
    # The client trusts the resource server's certificate through OpenSSL's default store.
    full_environment = dict(os.environ, SSL_CERT_FILE=str(trusted_certificate), **environment)
    result = subprocess.run(arguments, env=full_environment, capture_output=True, text=True, timeout=120, check=False)
    if os.environ.get("MCP_SDK_IDP_E2E_VERBOSE"):
        print(f"client example: {describe(result)}", file=sys.stderr)
    return result


def describe(result: subprocess.CompletedProcess[str]) -> str:
    return f"exit {result.returncode}\n--- stdout\n{result.stdout}--- stderr\n{result.stderr}"


def require_authorized(result: subprocess.CompletedProcess[str], issuer: str) -> None:
    require(result.returncode == 0, f"the client example failed: {describe(result)}")
    require(f"authorized by {issuer}" in result.stdout, f"the client example did not report the Keycloak issuer: {describe(result)}")
    require(TOOL_LINE in result.stdout, f"the client example did not list the resource server's tool: {describe(result)}")


def require_no_secret(result: subprocess.CompletedProcess[str], secret_values: List[str]) -> None:
    for value in secret_values:
        require(value not in result.stdout and value not in result.stderr, "the client example printed a secret")


def scenario_client_credentials(scenario: str, options: argparse.Namespace, keycloak: Keycloak, server: ResourceServer, directory: Path) -> None:
    # occ-wrong-audience: the scope exists, but its tokens name another resource in `aud`.
    audience = "https://other-resource.example.com/mcp" if scenario == "occ-wrong-audience" else server.endpoint
    scope_id = keycloak.create_resource_scope(audience)
    secret = secrets.token_urlsafe(24)
    base = [options.client_credentials, "--endpoint", server.endpoint, "--allow-loopback-http"]

    if scenario == "occ-private-key-jwt":
        key = RsaKey(directory, "m2m-client")
        keycloak.create_client(
            {
                "clientId": "m2m-jwt",
                "serviceAccountsEnabled": True,
                "clientAuthenticatorType": "client-jwt",
                "attributes": {"jwt.credential.certificate": key.certificate_body(directory, "m2m-jwt"), "token.endpoint.auth.signing.alg": "RS256"},
            },
            scope_id,
        )
        server.start()
        # No --issuer: a private_key_jwt client binds to the authorization server discovery selects.
        result = run_client([*base, "--client-id", "m2m-jwt", "--private-key", str(key.private_path), "--scope", SCOPE], {}, server.certificate_path)
        require_authorized(result, keycloak.issuer)
        return

    keycloak.create_client({"clientId": "m2m-secret", "secret": secret, "serviceAccountsEnabled": True}, scope_id)
    server.start()

    if scenario == "occ-client-secret":
        result = run_client([*base, "--client-id", "m2m-secret", "--issuer", keycloak.issuer, "--scope", SCOPE], {"MCP_EXAMPLE_CLIENT_SECRET": secret}, server.certificate_path)
        require_authorized(result, keycloak.issuer)
        require_no_secret(result, [secret])
        return

    if scenario == "occ-wrong-secret":
        wrong = secrets.token_urlsafe(24)
        result = run_client([*base, "--client-id", "m2m-secret", "--issuer", keycloak.issuer, "--scope", SCOPE], {"MCP_EXAMPLE_CLIENT_SECRET": wrong}, server.certificate_path)
        require(result.returncode == 1, f"a wrong client secret must fail the example: {describe(result)}")
        require("oauth_client_credentials failed: Token endpoint returned error" in result.stderr, f"the token endpoint refusal was not reported: {describe(result)}")
        require(TOOL_LINE not in result.stdout, "tools were listed without authorization")
        require_no_secret(result, [wrong, secret])
        return

    if scenario == "occ-wrong-audience":
        result = run_client([*base, "--client-id", "m2m-secret", "--issuer", keycloak.issuer, "--scope", SCOPE], {"MCP_EXAMPLE_CLIENT_SECRET": secret}, server.certificate_path)
        require(result.returncode == 1, f"a token for another audience must be refused: {describe(result)}")
        require(TOOL_LINE not in result.stdout, "tools were listed with a token for another audience")
        require("audience_mismatch" in server.log(), f"the resource server did not refuse the token for its audience: {describe(result)}")
        require_no_secret(result, [secret])
        return

    raise ScenarioError(f"unknown scenario {scenario}")


def scenario_enterprise(scenario: str, options: argparse.Namespace, keycloak: Keycloak, server: ResourceServer, directory: Path) -> None:
    scope_id = keycloak.create_resource_scope(server.endpoint)
    secret = secrets.token_urlsafe(24)
    client_id = "mcp-example-at-keycloak"
    idp = EnterpriseIdp(RsaKey(directory, "enterprise-idp"), directory, client_id)
    try:
        keycloak.create_identity_provider(idp.issuer, idp.key)
        # The ID-JAG carries the scope and the jwt-bearer request has no scope parameter.
        # Keycloak 26.8 does not grant an ID-JAG's scope claim, so the scope is a default
        # scope of this client.
        keycloak.create_client(
            {
                "clientId": client_id,
                "secret": secret,
                "attributes": {"oauth2.jwt.authorization.grant.enabled": "true", "oauth2.jwt.authorization.grant.idp": IDP_ALIAS},
            },
            scope_id,
            scope_kind="default",
        )
        keycloak.create_linked_user("alice", ENTERPRISE_SUBJECT)
        server.start()

        subject = ENTERPRISE_SUBJECT if scenario == "ema-id-jag" else "employee-unknown"
        id_token_path = directory / "id-token.jwt"
        id_token_path.write_text(idp.id_token(subject))
        result = run_client(
            [
                options.enterprise,
                "--endpoint", server.endpoint,
                "--client-id", client_id,
                "--issuer", keycloak.issuer,
                "--idp-issuer", idp.issuer,
                "--idp-token-endpoint", f"{idp.issuer}/token",
                "--idp-client-id", IDP_CLIENT_ID,
                "--id-token-file", str(id_token_path),
                "--allow-loopback-http",
            ],  # fmt: skip
            {"MCP_EXAMPLE_CLIENT_SECRET": secret},
            server.certificate_path,
        )

        require(len(idp.exchanges) >= 1, f"the example never asked the IdP for an ID-JAG: {describe(result)}")
        exchange = idp.exchanges[0]
        require(exchange.get("audience") == keycloak.issuer, f"token exchange audience must be the Keycloak issuer, got {exchange.get('audience')!r}")
        require(exchange.get("resource") == server.endpoint, f"token exchange resource must be the MCP endpoint, got {exchange.get('resource')!r}")

        if scenario == "ema-id-jag":
            require(exchange.get("scope") == SCOPE, f"token exchange scope must be {SCOPE}, got {exchange.get('scope')!r}")
            require_authorized(result, keycloak.issuer)
            require(len(idp.exchanges) == 1, f"expected one token exchange, saw {len(idp.exchanges)}")
        else:
            require(result.returncode == 1, f"an ID-JAG for an unknown user must be refused: {describe(result)}")
            require("refused the ID-JAG" in result.stderr, f"the refusal of the ID-JAG was not reported: {describe(result)}")
            require(TOOL_LINE not in result.stdout, "tools were listed without authorization")
        require_no_secret(result, [secret, id_token_path.read_text()])
    finally:
        idp.close()


SCENARIOS = {
    "occ-client-secret": scenario_client_credentials,
    "occ-private-key-jwt": scenario_client_credentials,
    "occ-wrong-secret": scenario_client_credentials,
    "occ-wrong-audience": scenario_client_credentials,
    "ema-id-jag": scenario_enterprise,
    "ema-unknown-user": scenario_enterprise,
}


def wait_ready(options: argparse.Namespace) -> int:
    """Waits until Keycloak accepts the admin login (it answers HTTP before it is fully up)."""
    deadline = time.monotonic() + options.timeout
    last_error = "no attempt"
    while time.monotonic() < deadline:
        try:
            Keycloak(options.keycloak_url, options.admin_user, options.admin_password)
            return 0
        except (urllib.error.URLError, OSError, KeyError, ValueError) as error:
            last_error = str(error)
            time.sleep(2)
    print(f"Keycloak at {options.keycloak_url} was not ready within {options.timeout} s: {last_error}", file=sys.stderr)
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("scenario", choices=["wait-ready", *sorted(SCENARIOS)], help="wait-ready only waits for Keycloak")
    parser.add_argument("--keycloak-url", default=os.environ.get("MCP_SDK_IDP_E2E_KEYCLOAK_URL", "http://127.0.0.1:8080"))
    parser.add_argument("--admin-user", default=os.environ.get("MCP_SDK_IDP_E2E_ADMIN_USER", "admin"))
    parser.add_argument("--admin-password", default=os.environ.get("MCP_SDK_IDP_E2E_ADMIN_PASSWORD", "admin"))
    parser.add_argument("--resource-server", help="path to mcp_sdk_example_jwt_resource_server")
    parser.add_argument("--client-credentials", help="path to mcp_sdk_example_oauth_client_credentials")
    parser.add_argument("--enterprise", help="path to mcp_sdk_example_enterprise_managed_authorization")
    parser.add_argument("--work-dir", default=None, help="parent of the scenario's scratch directory")
    parser.add_argument("--timeout", type=int, default=180, help="seconds wait-ready waits")
    options = parser.parse_args()

    host = urllib.parse.urlsplit(options.keycloak_url).hostname or ""
    if host not in ("127.0.0.1", "localhost", "::1"):
        parser.error(f"Keycloak must be reachable on a loopback URL (the examples accept plain http only there), got {options.keycloak_url}")
    if options.scenario == "wait-ready":
        return wait_ready(options)
    if not (options.resource_server and options.client_credentials and options.enterprise):
        parser.error("--resource-server, --client-credentials and --enterprise are required")
    if shutil.which("openssl") is None:
        parser.error("the openssl command is required")

    directory = Path(tempfile.mkdtemp(prefix=f"idp-e2e-{options.scenario}-", dir=options.work_dir))
    keycloak: Optional[Keycloak] = None
    server: Optional[ResourceServer] = None
    try:
        keycloak = Keycloak(options.keycloak_url, options.admin_user, options.admin_password)
        keycloak.create_realm()
        server = ResourceServer(options.resource_server, keycloak, directory)
        SCENARIOS[options.scenario](options.scenario, options, keycloak, server, directory)
        print(f"{options.scenario}: ok (Keycloak realm {keycloak.realm})")
        return 0
    except (ScenarioError, urllib.error.URLError, subprocess.TimeoutExpired) as error:
        print(f"{options.scenario}: FAILED: {error}", file=sys.stderr)
        if server is not None and server.log():
            print(f"--- resource server log\n{server.log()}", file=sys.stderr)
        return 1
    finally:
        if server is not None:
            server.stop()
        if keycloak is not None:
            try:
                keycloak.delete_realm()
            except ScenarioError as error:
                print(f"warning: {error}", file=sys.stderr)
        shutil.rmtree(directory, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

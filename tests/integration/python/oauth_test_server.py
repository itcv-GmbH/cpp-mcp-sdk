"""Test-owned OAuth authorization server and enterprise IdP for the auth interop lane (L3).

One Starlette app on one loopback port, run by uvicorn on a background thread:

- Resource authorization server, issuer `<base>/as` (a path issuer, so pydantic URL
  normalisation in the Python SDK cannot add a trailing slash):
  RFC 8414 metadata at `/.well-known/oauth-authorization-server/as`, a JWKS at `/as/jwks`
  and a token endpoint at `/as/token` with
  - `client_credentials`, authenticated by `client_secret_basic`, `client_secret_post` or
    `private_key_jwt` (RFC 7523 section 2.2; `aud` must be the issuer);
  - `urn:ietf:params:oauth:grant-type:jwt-bearer` for an ID-JAG this server's IdP minted.
  Access tokens are JWTs (`typ: at+jwt`) whose `aud` is the requested RFC 8707 resource.
- Enterprise IdP, issuer `<base>/idp`: RFC 8693 token exchange at `/idp/token` turning an
  IdP-signed ID token into an ID-JAG (`typ: oauth-id-jag+jwt`) for the resource AS.

Every request is counted (`count()`); token requests are recorded without secrets or tokens
(`token_requests`). Per-client knobs make the AS issue deliberately bad tokens for the negative
scenarios, and the JWKS can be rotated or taken offline mid-run.
"""

from __future__ import annotations

import base64
import binascii
import json
import secrets
import socket
import threading
import time
import uuid
from dataclasses import dataclass, field
from typing import Any
from urllib.parse import unquote_plus

import jwt
import uvicorn
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec, rsa
from jwt.algorithms import ECAlgorithm, RSAAlgorithm
from starlette.applications import Starlette
from starlette.requests import Request
from starlette.responses import JSONResponse, Response
from starlette.routing import Route
from starlette.types import ASGIApp, Receive, Scope, Send

GRANT_CLIENT_CREDENTIALS = "client_credentials"
GRANT_JWT_BEARER = "urn:ietf:params:oauth:grant-type:jwt-bearer"
GRANT_TOKEN_EXCHANGE = "urn:ietf:params:oauth:grant-type:token-exchange"
CLIENT_ASSERTION_TYPE = "urn:ietf:params:oauth:client-assertion-type:jwt-bearer"
TOKEN_TYPE_ID_JAG = "urn:ietf:params:oauth:token-type:id-jag"
TOKEN_TYPE_ID_TOKEN = "urn:ietf:params:oauth:token-type:id_token"
ID_JAG_GRANT_PROFILE = "urn:ietf:params:oauth:grant-profile:id-jag"
ID_JAG_TYP = "oauth-id-jag+jwt"
ACCESS_TOKEN_LIFETIME_SECONDS = 3600
SHORT_TOKEN_LIFETIME_SECONDS = 2
ID_JAG_LIFETIME_SECONDS = 300


@dataclass
class SigningKey:
    kid: str
    algorithm: str
    private_key: Any

    def public_jwk(self) -> dict[str, Any]:
        public_key = self.private_key.public_key()
        encoded = RSAAlgorithm.to_jwk(public_key) if self.algorithm == "RS256" else ECAlgorithm.to_jwk(public_key)
        jwk = json.loads(encoded)
        jwk.update({"kid": self.kid, "alg": self.algorithm, "use": "sig"})
        return jwk

    def private_pem(self) -> str:
        return self.private_key.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()
        ).decode()

    def public_pem(self) -> str:
        return (
            self.private_key.public_key()
            .public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
            .decode()
        )


def generate_key(kid: str, algorithm: str) -> SigningKey:
    if algorithm == "RS256":
        return SigningKey(kid, algorithm, rsa.generate_private_key(public_exponent=65537, key_size=2048))
    if algorithm == "ES256":
        return SigningKey(kid, algorithm, ec.generate_private_key(ec.SECP256R1()))
    raise ValueError(f"unsupported algorithm {algorithm}")


@dataclass
class ClientRegistration:
    """A pre-registered client at the AS or the IdP, plus the AS's test knobs for it."""

    client_id: str
    secret: str | None = None
    public_key_pem: str | None = None
    allowed_scopes: tuple[str, ...] = ("mcp:read",)
    # AS knobs: mint `aud` = this instead of the requested resource; grant this scope string
    # ("" grants none) instead of the requested scopes; mint the next N tokens already expired;
    # mint the next N tokens with an `exp` only SHORT_TOKEN_LIFETIME_SECONDS away (the response
    # still claims the full lifetime, so the client learns of the expiry from a 401).
    audience_override: str | None = None
    granted_scope_override: str | None = None
    expired_tokens_remaining: int = 0
    short_lived_tokens_remaining: int = 0
    # IdP: the client_id the ID-JAG names at the resource AS; an `issued_token_type` to
    # answer instead of the ID-JAG URN.
    resource_client_id: str | None = None
    issued_token_type_override: str | None = None


class OAuthError(Exception):
    def __init__(self, status: int, error: str, description: str) -> None:
        super().__init__(f"{error}: {description}")
        self.status = status
        self.error = error
        self.description = description


@dataclass
class _Counters:
    requests: list[tuple[str, str]] = field(default_factory=list)
    token_requests: list[dict[str, Any]] = field(default_factory=list)


class TestAuthorizationServer:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.signing_key = generate_key("as-rs256-1", "RS256")
        self.published_keys: list[SigningKey] = [self.signing_key]
        self.jwks_available = True
        self.idp_key = generate_key("idp-es256-1", "ES256")
        self.clients: dict[str, ClientRegistration] = {}
        self.idp_clients: dict[str, ClientRegistration] = {}
        self._counters = _Counters()
        self._seen_assertion_ids: set[str] = set()
        self._server: uvicorn.Server | None = None
        self._thread: threading.Thread | None = None
        self.base_url = ""

    # ------------------------------------------------------------------ URLs

    @property
    def issuer(self) -> str:
        return f"{self.base_url}/as"

    @property
    def token_endpoint(self) -> str:
        return f"{self.base_url}/as/token"

    @property
    def jwks_uri(self) -> str:
        return f"{self.base_url}/as/jwks"

    @property
    def idp_issuer(self) -> str:
        return f"{self.base_url}/idp"

    @property
    def idp_token_endpoint(self) -> str:
        return f"{self.base_url}/idp/token"

    # ------------------------------------------------------------------ state

    def register_client(self, registration: ClientRegistration) -> ClientRegistration:
        with self._lock:
            self.clients[registration.client_id] = registration
        return registration

    def register_idp_client(self, registration: ClientRegistration) -> ClientRegistration:
        with self._lock:
            self.idp_clients[registration.client_id] = registration
        return registration

    def rotate_signing_key(self, new_key: SigningKey, *, keep_previous: bool = True) -> None:
        """Signs every later token with `new_key` and publishes it (with the old keys if asked)."""
        with self._lock:
            self.published_keys = [*self.published_keys, new_key] if keep_previous else [new_key]
            self.signing_key = new_key

    def publish(self, keys: list[SigningKey]) -> None:
        with self._lock:
            self.published_keys = list(keys)

    def set_jwks_available(self, available: bool) -> None:
        with self._lock:
            self.jwks_available = available

    def count(self, path: str, method: str | None = None) -> int:
        with self._lock:
            return sum(1 for m, p in self._counters.requests if p == path and (method is None or m == method))

    def token_requests(self, endpoint: str | None = None) -> list[dict[str, Any]]:
        with self._lock:
            return [dict(r) for r in self._counters.token_requests if endpoint is None or r["endpoint"] == endpoint]

    # ------------------------------------------------------------------ minting

    def mint_access_token(
        self,
        *,
        subject: str,
        client_id: str,
        audience: str,
        scope: str,
        key: SigningKey | None = None,
        expired: bool = False,
        lifetime_seconds: int = ACCESS_TOKEN_LIFETIME_SECONDS,
        issuer: str | None = None,
    ) -> str:
        with self._lock:
            signing_key = key or self.signing_key
        now = int(time.time())
        claims: dict[str, Any] = {
            "iss": issuer or self.issuer,
            "sub": subject,
            "aud": audience,
            "client_id": client_id,
            "iat": now - 120 if expired else now,
            "exp": now - 60 if expired else now + lifetime_seconds,
            "jti": uuid.uuid4().hex,
        }
        if scope:
            claims["scope"] = scope
        return jwt.encode(
            claims, signing_key.private_key, algorithm=signing_key.algorithm, headers={"kid": signing_key.kid, "typ": "at+jwt"}
        )

    def mint_id_token(self, *, subject: str, audience: str) -> str:
        """An ID token from the IdP's (simulated) single sign-on, for the token exchange."""
        now = int(time.time())
        claims = {"iss": self.idp_issuer, "sub": subject, "aud": audience, "iat": now, "exp": now + 600, "email": f"{subject}@example.com"}
        return jwt.encode(claims, self.idp_key.private_key, algorithm=self.idp_key.algorithm, headers={"kid": self.idp_key.kid})

    def mint_id_jag(self, *, subject: str, audience: str, client_id: str, resource: str | None, scope: str) -> str:
        now = int(time.time())
        claims: dict[str, Any] = {
            "jti": uuid.uuid4().hex,
            "iss": self.idp_issuer,
            "sub": subject,
            "aud": audience,
            "client_id": client_id,
            "iat": now,
            "exp": now + ID_JAG_LIFETIME_SECONDS,
        }
        if resource:
            claims["resource"] = resource
        if scope:
            claims["scope"] = scope
        return jwt.encode(
            claims, self.idp_key.private_key, algorithm=self.idp_key.algorithm, headers={"kid": self.idp_key.kid, "typ": ID_JAG_TYP}
        )

    # ------------------------------------------------------------------ metadata

    def authorization_server_metadata(self) -> dict[str, Any]:
        return {
            "issuer": self.issuer,
            "authorization_endpoint": f"{self.issuer}/authorize",
            "token_endpoint": self.token_endpoint,
            "jwks_uri": self.jwks_uri,
            "response_types_supported": ["code"],
            "grant_types_supported": [GRANT_CLIENT_CREDENTIALS, GRANT_JWT_BEARER],
            "token_endpoint_auth_methods_supported": ["client_secret_basic", "client_secret_post", "private_key_jwt"],
            "token_endpoint_auth_signing_alg_values_supported": ["RS256", "ES256"],
            "scopes_supported": ["mcp:read"],
            "authorization_grant_profiles_supported": [ID_JAG_GRANT_PROFILE],
        }

    def identity_provider_metadata(self) -> dict[str, Any]:
        return {
            "issuer": self.idp_issuer,
            "token_endpoint": self.idp_token_endpoint,
            "jwks_uri": f"{self.idp_issuer}/jwks",
            "response_types_supported": ["code"],
            "grant_types_supported": [GRANT_TOKEN_EXCHANGE],
            "token_endpoint_auth_methods_supported": ["client_secret_basic", "client_secret_post"],
        }

    # ------------------------------------------------------------------ client authentication

    def _authenticate(
        self, request: Request, params: dict[str, str], *, registry: dict[str, ClientRegistration], assertion_audience: str
    ) -> tuple[ClientRegistration, str]:
        presented: list[tuple[str, str | None, str]] = []
        authorization = request.headers.get("authorization", "")
        if authorization[:6].lower() == "basic ":
            try:
                decoded = base64.b64decode(authorization[6:].strip(), validate=True).decode()
            except (binascii.Error, UnicodeDecodeError) as error:
                raise OAuthError(401, "invalid_client", "malformed Basic credentials") from error
            raw_id, separator, raw_secret = decoded.partition(":")
            if not separator:
                raise OAuthError(401, "invalid_client", "malformed Basic credentials")
            # RFC 6749 section 2.3.1: both parts are form-urlencoded before base64.
            presented.append(("client_secret_basic", unquote_plus(raw_id), unquote_plus(raw_secret)))
        if "client_secret" in params:
            presented.append(("client_secret_post", params.get("client_id"), params["client_secret"]))
        if "client_assertion" in params:
            presented.append(("private_key_jwt", None, params["client_assertion"]))
        if len(presented) != 1:
            raise OAuthError(401, "invalid_client", "exactly one client authentication method is required")

        method, client_id, credential = presented[0]
        with self._lock:
            known = dict(registry)
        if method == "private_key_jwt":
            if params.get("client_assertion_type") != CLIENT_ASSERTION_TYPE:
                raise OAuthError(401, "invalid_client", "unexpected client_assertion_type")
            try:
                client_id = jwt.decode(credential, options={"verify_signature": False}).get("iss")
            except jwt.PyJWTError as error:
                raise OAuthError(401, "invalid_client", "malformed client assertion") from error
            client = known.get(client_id) if isinstance(client_id, str) else None
            if client is None or client.public_key_pem is None:
                raise OAuthError(401, "invalid_client", "unknown client or no registered key")
            try:
                claims = jwt.decode(
                    credential,
                    client.public_key_pem,
                    algorithms=["RS256", "ES256"],
                    audience=assertion_audience,
                    options={"require": ["iss", "sub", "aud", "exp", "jti"]},
                )
            except jwt.PyJWTError as error:
                raise OAuthError(401, "invalid_client", f"client assertion rejected: {type(error).__name__}") from error
            if claims["sub"] != client.client_id or params.get("client_id", client.client_id) != client.client_id:
                raise OAuthError(401, "invalid_client", "client assertion iss/sub/client_id mismatch")
            with self._lock:
                if claims["jti"] in self._seen_assertion_ids:
                    raise OAuthError(401, "invalid_client", "client assertion replayed")
                self._seen_assertion_ids.add(claims["jti"])
            return client, method

        client = known.get(client_id or "")
        if client is None or client.secret is None or not secrets.compare_digest(client.secret, credential):
            raise OAuthError(401, "invalid_client", "client authentication failed")
        if method == "client_secret_basic" and params.get("client_id", client.client_id) != client.client_id:
            raise OAuthError(400, "invalid_request", "client_id differs from the authenticated client")
        return client, method

    # ------------------------------------------------------------------ grants

    def _issue(self, client: ClientRegistration, *, subject: str, audience: str, scope: str) -> dict[str, Any]:
        with self._lock:
            expired = client.expired_tokens_remaining > 0
            if expired:
                client.expired_tokens_remaining -= 1
            short_lived = not expired and client.short_lived_tokens_remaining > 0
            if short_lived:
                client.short_lived_tokens_remaining -= 1
        granted = client.granted_scope_override if client.granted_scope_override is not None else scope
        token = self.mint_access_token(
            subject=subject,
            client_id=client.client_id,
            audience=client.audience_override or audience,
            scope=granted,
            expired=expired,
            lifetime_seconds=SHORT_TOKEN_LIFETIME_SECONDS if short_lived else ACCESS_TOKEN_LIFETIME_SECONDS,
        )
        # Expired and short-lived tokens still claim the full lifetime: the resource server must
        # be the one to refuse them, so the client sees a 401 rather than a local expiry.
        body: dict[str, Any] = {"access_token": token, "token_type": "Bearer", "expires_in": ACCESS_TOKEN_LIFETIME_SECONDS}
        if granted:
            body["scope"] = granted
        return body

    def _client_credentials(self, client: ClientRegistration, params: dict[str, str]) -> dict[str, Any]:
        resource = params.get("resource")
        if not resource:
            raise OAuthError(400, "invalid_target", "resource is required")
        requested = params.get("scope", "").split()
        if any(scope not in client.allowed_scopes for scope in requested):
            raise OAuthError(400, "invalid_scope", "scope not allowed for this client")
        scope = " ".join(requested) if requested else " ".join(client.allowed_scopes)
        return self._issue(client, subject=client.client_id, audience=resource, scope=scope)

    def _jwt_bearer(self, client: ClientRegistration, params: dict[str, str]) -> dict[str, Any]:
        assertion = params.get("assertion")
        if not assertion:
            raise OAuthError(400, "invalid_request", "assertion is required")
        try:
            header = jwt.get_unverified_header(assertion)
            if header.get("typ") != ID_JAG_TYP:
                raise OAuthError(400, "invalid_grant", "assertion is not an ID-JAG")
            claims = jwt.decode(
                assertion,
                self.idp_key.public_pem(),
                algorithms=[self.idp_key.algorithm],
                audience=self.issuer,
                issuer=self.idp_issuer,
                options={"require": ["iss", "sub", "aud", "exp", "iat", "jti", "client_id"]},
            )
        except jwt.PyJWTError as error:
            raise OAuthError(400, "invalid_grant", f"ID-JAG rejected: {type(error).__name__}") from error
        if claims["client_id"] != client.client_id:
            raise OAuthError(400, "invalid_grant", "ID-JAG was issued to another client")
        resource = claims.get("resource")
        if not isinstance(resource, str) or not resource:
            raise OAuthError(400, "invalid_grant", "ID-JAG carries no resource")
        if params.get("resource", resource) != resource:
            raise OAuthError(400, "invalid_target", "resource differs from the ID-JAG")
        return self._issue(client, subject=claims["sub"], audience=resource, scope=str(claims.get("scope", "")))

    def _token_exchange(self, client: ClientRegistration, params: dict[str, str]) -> dict[str, Any]:
        if params.get("requested_token_type") != TOKEN_TYPE_ID_JAG:
            raise OAuthError(400, "invalid_request", "requested_token_type must be the ID-JAG URN")
        if params.get("subject_token_type") != TOKEN_TYPE_ID_TOKEN:
            raise OAuthError(400, "invalid_request", "subject_token_type must be the id_token URN")
        if params.get("audience") != self.issuer:
            raise OAuthError(400, "invalid_target", "audience is not a known resource authorization server")
        try:
            subject = jwt.decode(
                params.get("subject_token", ""),
                self.idp_key.public_pem(),
                algorithms=[self.idp_key.algorithm],
                audience=client.client_id,
                issuer=self.idp_issuer,
                options={"require": ["iss", "sub", "aud", "exp"]},
            )
        except jwt.PyJWTError as error:
            raise OAuthError(400, "invalid_grant", f"subject token rejected: {type(error).__name__}") from error
        scope = params.get("scope", "mcp:read")
        id_jag = self.mint_id_jag(
            subject=subject["sub"],
            audience=self.issuer,
            client_id=client.resource_client_id or client.client_id,
            resource=params.get("resource"),
            scope=scope,
        )
        return {
            "issued_token_type": client.issued_token_type_override or TOKEN_TYPE_ID_JAG,
            "access_token": id_jag,
            "token_type": "N_A",
            "scope": scope,
            "expires_in": ID_JAG_LIFETIME_SECONDS,
        }

    # ------------------------------------------------------------------ HTTP

    async def _read_form(self, request: Request) -> dict[str, str]:
        form = await request.form()
        params: dict[str, str] = {}
        for key, value in form.multi_items():
            if key in params:
                # RFC 6749 section 3.2: parameters MUST NOT be included more than once.
                raise OAuthError(400, "invalid_request", f"duplicate parameter {key}")
            params[key] = str(value)
        return params

    async def _token(self, request: Request, *, endpoint: str) -> Response:
        record: dict[str, Any] = {"endpoint": endpoint}
        try:
            params = await self._read_form(request)
            record.update(
                {
                    name: params.get(name)
                    for name in (
                        "grant_type",
                        "resource",
                        "scope",
                        "audience",
                        "requested_token_type",
                        "subject_token_type",
                        "client_assertion_type",
                    )
                }
            )
            record["has_assertion"] = "assertion" in params
            record["has_subject_token"] = "subject_token" in params
            if endpoint == "as":
                client, method = self._authenticate(request, params, registry=self.clients, assertion_audience=self.issuer)
            else:
                client, method = self._authenticate(request, params, registry=self.idp_clients, assertion_audience=self.idp_issuer)
            record.update({"client_id": client.client_id, "auth_method": method})
            grant = params.get("grant_type")
            if endpoint == "as" and grant == GRANT_CLIENT_CREDENTIALS:
                body = self._client_credentials(client, params)
            elif endpoint == "as" and grant == GRANT_JWT_BEARER:
                body = self._jwt_bearer(client, params)
            elif endpoint == "idp" and grant == GRANT_TOKEN_EXCHANGE:
                body = self._token_exchange(client, params)
            else:
                raise OAuthError(400, "unsupported_grant_type", f"{grant!r} is not supported here")
            record["outcome"] = "issued"
            return JSONResponse(body, headers={"Cache-Control": "no-store", "Pragma": "no-cache"})
        except OAuthError as error:
            record["outcome"] = error.error
            headers = {"Cache-Control": "no-store"}
            if error.status == 401:
                headers["WWW-Authenticate"] = 'Basic realm="test-as"'
            return JSONResponse(
                {"error": error.error, "error_description": error.description}, status_code=error.status, headers=headers
            )
        finally:
            with self._lock:
                self._counters.token_requests.append(record)

    async def _as_token(self, request: Request) -> Response:
        return await self._token(request, endpoint="as")

    async def _idp_token(self, request: Request) -> Response:
        return await self._token(request, endpoint="idp")

    async def _as_metadata(self, _request: Request) -> Response:
        return JSONResponse(self.authorization_server_metadata())

    async def _idp_metadata(self, _request: Request) -> Response:
        return JSONResponse(self.identity_provider_metadata())

    async def _jwks(self, _request: Request) -> Response:
        with self._lock:
            available = self.jwks_available
            keys = [key.public_jwk() for key in self.published_keys]
        if not available:
            return JSONResponse({"error": "temporarily_unavailable"}, status_code=503)
        return JSONResponse({"keys": keys}, headers={"Cache-Control": "max-age=0"})

    async def _idp_jwks(self, _request: Request) -> Response:
        return JSONResponse({"keys": [self.idp_key.public_jwk()]})

    async def _refuse(self, _request: Request) -> Response:
        # Interactive endpoints exist only because the metadata model requires them; the
        # non-interactive flows under test must never reach them.
        return JSONResponse({"error": "invalid_request", "error_description": "not served"}, status_code=400)

    def app(self) -> ASGIApp:
        routes = [
            Route("/.well-known/oauth-authorization-server/as", self._as_metadata, methods=["GET"]),
            Route("/.well-known/oauth-authorization-server/idp", self._idp_metadata, methods=["GET"]),
            Route("/as/jwks", self._jwks, methods=["GET"]),
            Route("/as/token", self._as_token, methods=["POST"]),
            Route("/as/authorize", self._refuse, methods=["GET", "POST"]),
            Route("/as/register", self._refuse, methods=["POST"]),
            Route("/idp/jwks", self._idp_jwks, methods=["GET"]),
            Route("/idp/token", self._idp_token, methods=["POST"]),
        ]
        inner = Starlette(routes=routes)

        async def counting_app(scope: Scope, receive: Receive, send: Send) -> None:
            if scope["type"] == "http":
                with self._lock:
                    self._counters.requests.append((scope["method"], scope["path"]))
            await inner(scope, receive, send)

        return counting_app

    def start(self, timeout: float = 10.0) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("127.0.0.1", 0))
        sock.listen(64)
        self.base_url = f"http://127.0.0.1:{sock.getsockname()[1]}"
        self._server = uvicorn.Server(uvicorn.Config(self.app(), log_level="warning", lifespan="off", access_log=False))
        self._thread = threading.Thread(target=self._server.run, kwargs={"sockets": [sock]}, name="test-as", daemon=True)
        self._thread.start()
        deadline = time.monotonic() + timeout
        while not self._server.started:
            if not self._thread.is_alive() or time.monotonic() > deadline:
                raise RuntimeError("test authorization server did not start")
            time.sleep(0.02)

    def stop(self) -> None:
        if self._server is not None:
            self._server.should_exit = True
        if self._thread is not None:
            self._thread.join(10)
        self._server = None
        self._thread = None

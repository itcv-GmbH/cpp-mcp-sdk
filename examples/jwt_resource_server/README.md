# jwt_resource_server

A protected MCP server that verifies JWT access tokens with the SDK's built-in verifier (`mcp::auth::jwt::AccessTokenVerifier`) and the authorization server's JWKS.

Built only when the SDK is configured with `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`.

This example demonstrates:
- `JwksCache`: fetches the key set from `--jwks-uri` (HTTPS, no private addresses by default), caches it, refreshes it, and keeps using cached keys for a bounded time while the endpoint is unreachable. Each retrieval is bounded by `fetchTimeout` (10 s), and a `refreshExecutor` runs retrievals off the request path, so a request whose key is cached never waits for a refresh.
- `AccessTokenVerifier`: RS256 or ES256 signature, `iss` equal to `--issuer`, `aud` equal to the protected resource identifier, `exp`/`nbf`, `sub`, and the required scopes. `--rfc9068` adds the RFC 9068 rules (`typ` `at+jwt`, `client_id`, `iat`, `jti`).
- Plugging it into the HTTP server through `OAuthServerAuthorizationOptions::tokenVerifier`, with `tokenVerificationExecutor` so verification does not run on the HTTP I/O threads. The I/O thread that received a request still waits for the result: a request that needs a key retrieval (first request, unknown `kid`) holds it for up to `fetchTimeout`.
- The challenges: no token gives `401` with `resource_metadata`; a token that fails verification gives `401` with `error="invalid_token"`; missing scopes give `403` with `error="insufficient_scope"`.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_jwt_resource_server
```

## Run

The protected resource identifier must be an `https` URL (default `https://127.0.0.1:<port>/mcp`). Serve TLS with `--tls-cert`/`--tls-key` (local certificates: [`../http_server_auth/tls/`](../http_server_auth/tls/)) or terminate TLS in front of the server.

```bash
./build/ci/examples/jwt_resource_server/mcp_sdk_example_jwt_resource_server \
  --issuer https://as.example.com --jwks-uri https://as.example.com/jwks \
  --port 8443 --tls-cert examples/http_server_auth/tls/localhost-cert.pem --tls-key examples/http_server_auth/tls/localhost-key.pem \
  --scope mcp:read
```

The server listens on `127.0.0.1` until ENTER is pressed. `--insecure-loopback-jwks` allows a plain-http JWKS on a loopback host (`localhost`, `127.0.0.0/8`, `[::1]`) through `allowLoopbackHttp`, for an authorization server running on the same machine during development only; any other host still needs HTTPS.

The challenges can be seen without an authorization server (a malformed token is refused before any key is fetched):

```bash
curl -sk -i -X POST https://127.0.0.1:8443/mcp -H 'Content-Type: application/json' -H 'Accept: application/json, text/event-stream' \
  -H 'MCP-Protocol-Version: 2025-11-25' -H 'Authorization: Bearer not-a-jwt' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}'
```

```
HTTP/1.1 401 Unauthorized
WWW-Authenticate: Bearer resource_metadata="https://127.0.0.1:8443/.well-known/oauth-protected-resource/mcp", scope="mcp:read", error="invalid_token"
```

The server logs `[verifier] refused: JWT access token refused: malformed_token`; diagnostics never contain the token.

# Security Notes and Defaults

This document captures security-relevant defaults and knobs in the current SDK.

## Origin validation defaults (HTTP server)

`mcp::security::OriginPolicy` defaults (`include/mcp/security/origin_policy.hpp`):

- `validateOrigin = true`
- `allowRequestsWithoutOrigin = true`
- `allowedHosts = localhost, 127.0.0.1, ::1, [::1]`

Effect:

- If an `Origin` header is present and not allowed, request validation fails with HTTP `403`.
- If `Origin` is absent, requests are accepted by default.

For stricter deployments, set:

- `allowRequestsWithoutOrigin = false`
- explicit `allowedOrigins` and/or `allowedHosts`

`HttpEndpointConfig.bindLocalhostOnly` defaults to `true`, so server runtime binds loopback unless you override it.

## Token storage expectations (OAuth clients)

The SDK exposes `mcp::auth::OAuthTokenStorage` with `load(resource)` / `save(resource, token)`.

- Default storage in step-up helpers is `InMemoryOAuthTokenStorage`.
- In-memory storage is process-local and non-persistent.

Production expectation:

- provide your own `OAuthTokenStorage` implementation backed by OS-protected secure storage
- avoid writing bearer tokens to logs, crash dumps, or URL query parameters

## Access token providers (OAuth clients)

`HttpClientOptions::accessTokenProvider` and `StreamableHttpClientOptions::accessTokenProvider` take an
`mcp::auth::AccessTokenProvider`. The transport asks it for a token before each request and sends the token
only in the `Authorization: Bearer` header, never in a URL. A `401` is reported to the provider
(`handleUnauthorized()`, with the rejected token and the `WWW-Authenticate` value), and the request is retried
once with a fresh token. While a provider is set, a static `bearerToken` on the same options is never sent.

- A provider implements `authorizationContext()`: an opaque key that changes whenever the token the next request
  carries changes (another token, another issuer), never contains the token and needs no network I/O. The client
  scopes private cached results by it, so a result fetched with one token is never served for another. Custom
  provider classes must implement it (it is pure virtual).
- `CachingAccessTokenProvider` caches a token and acquires a new one `refreshMargin` (default 30 s) before it expires.
- `OAuthClientCredentialsProvider` and `EnterpriseManagedAuthorizationProvider` (see [extensions.md](extensions.md))
  build on the same hook; `connectOAuthClientCredentials()`/`connectEnterpriseManagedAuthorization()` refuse an
  options object with a static `bearerToken`, another provider or another endpoint.
- Their built-in token executor gives up after `OAuthResourceAuthorizationOptions::tokenRequestTimeout` (default
  30 s, must be positive) and stops reading a response at 1 MiB; a custom `tokenHttpExecutor` sets its own limits.
- Error messages of the token endpoint client and the providers do not contain client secrets, client assertions,
  subject tokens, ID-JAGs or access tokens.

### Issuer binding

Credentials and tokens obtained from one authorization server are never sent to another:

- `OAuthClientAuthentication::issuer` names the authorization server the credentials belong to; a token request
  whose metadata names another issuer is refused before any network traffic.
- The providers refuse a client secret without `client.issuer` at construction (`OAuthClientError`,
  `kInvalidInput`, nothing sent): otherwise the protected resource would choose which authorization server
  receives the secret. `OAuthResourceAuthorizationOptions::bindCredentialsOnFirstDiscovery` (default `false`) lifts
  this and binds the secret to the first authorization server discovery selects; set it only for a trusted resource
  or a test harness that cannot announce the issuer. A client with an assertion signer (`private_key_jwt`) may leave
  the issuer empty and binds on first discovery, because its assertion is addressed to that issuer.
- Once bound, a protected resource that names another authorization server makes the request fail and nothing is
  sent there. `CachingAccessTokenProvider::rebind()` is the explicit way to switch.
- Discovery compares the authorization server metadata `issuer` with the issuer the discovery URL was built from
  exactly (RFC 8414 section 3.3): a trailing slash, different letter case or an explicit default port is a mismatch,
  and an issuer with surrounding whitespace is refused. The metadata `issuer` is kept exactly as published.

### Client authentication at the token endpoint

- The method is chosen from `token_endpoint_auth_methods_supported` (`client_secret_basic` when the field is absent),
  or forced with `OAuthClientAuthentication::method`, which the server must still advertise.
- `private_key_jwt` signs an RS256 or ES256 assertion whose `aud` is the issuer (never the token endpoint URL). It
  requires the server to publish `token_endpoint_auth_signing_alg_values_supported` listing the signer's algorithm;
  a server that omits the list is refused. The signer is an interface (`jose::JwsSigner`), so the key can stay in an
  HSM or KMS; `PemJwsSigner` loads a PEM key.
- Every token request carries the RFC 8707 `resource` parameter.
- Limits: PEM input 64 KiB, compact JWS 16 KiB, token endpoint response 1 MiB; RSA keys from 2048 to 8192 bits
  (also checked with `EVP_PKEY_public_check`).

## Safe URL handling

### OAuth redirect URI validation

`validateRedirectUriForAuthorizationCodeFlow` enforces:

- `https://...` redirect URIs, or
- `http://localhost...` loopback redirect URIs

### OAuth authorization/token request construction

- Authorization and token endpoints must be HTTPS.
- Additional parameters that look token-bearing are rejected.
- Token exchange uses `application/x-www-form-urlencoded` request bodies (not query tokens).

### URL elicitation input validation

For `elicitation/create` URL mode, the client validates that `params.url` is a syntactically valid absolute URL and rejects malformed/userinfo-containing values.

Application-side expectation: do not auto-open URL-elicitation links without explicit user consent.

## SSRF and redirect policy

### Discovery (`discoverAuthorizationMetadata`) defaults

`DiscoverySecurityPolicy` defaults:

- `requireHttps = true`
- `allowLoopbackHttp = false`
- `requireSameOriginRedirects = true`
- `allowPrivateAndLocalAddresses = false`
- `maxRedirects = 4`
- `requestTimeout = 30 s`

The default policy blocks:

- localhost and private/local IP targets for discovery fetches
- HTTPS downgrade redirects
- cross-origin redirects (unless explicitly allowed)

`requestTimeout` is the deadline of each discovery GET, from connecting to the last body byte; zero disables it.
The built-in fetcher enforces it and throws `AuthorizationDiscoveryError` (`kNetworkFailure`) when it passes. A custom
`DiscoveryHttpFetcher` receives it as `DiscoveryHttpRequest::timeout`, together with `maxResponseBytes`, the largest
body the caller accepts (`fetchDiscoveryResource(..., maxResponseBytes)`), and should enforce both. DNS lookups are
bounded only by the system resolver.

### Token request execution defaults

`OAuthHttpSecurityPolicy` defaults:

- `requireHttps = true`
- `allowLoopbackHttp = false`
- `requireSameOriginRedirects = true`
- `maxRedirects = 2`

Additional hardening:

- strips `Authorization` on cross-origin redirects
- rejects redirects that can rewrite credential-bearing methods (for example, `POST` to `GET` rewriting classes)

### Loopback opt-in

`allowLoopbackHttp` (off by default, on both policies) accepts plain `http` for a loopback host (`localhost`,
`127.0.0.0/8`, `[::1]`) although `requireHttps` stays true, and exempts exactly those hosts from the
private-address block of discovery. Every other host still needs HTTPS. It exists for local harnesses such as the
MCP conformance suite; leave it off in production.

- The authorization providers (`OAuthResourceAuthorizationOptions`) and `discoverAuthorizationMetadata()` ignore the
  opt-in unless the MCP endpoint is itself a loopback host, so a remote resource cannot use it to reach local ports or
  to receive credentials over plain HTTP. The token request path of the authorization-code client
  (`executeTokenRequestWithPolicy`) has no MCP endpoint to check and still honours the opt-in as configured.
- The public `parseProtectedResourceMetadata()` and `parseAuthorizationServerMetadata()` functions stay HTTPS-only.
- The JWKS cache of the JWT verifier accepts a plain `http` `jwks_uri` only for a loopback host with
  `allowLoopbackHttp`; `requireHttps = false` does not admit it.
- The Server Card client honours the opt-in the same way, also on redirects.

## HTTP client deadlines and response limits

`mcp::transport::http::HttpClientOptions` (used by `Client::connectHttp()` and by the SDK's own HTTP fetchers):

- `connectTimeout = 30 s`: the TCP connect and, for `https`, the TLS handshake. Name resolution is bounded only by the
  system resolver. Zero disables it.
- `requestTimeout = 0` (none): the deadline of one whole exchange (connect, send, read a response that is read
  whole). MCP requests keep the default because a tool call or a `GET` listen stream may legitimately take long; set
  it for short exchanges. A response handed over as a live stream (`subscriptions/listen`) is bounded only while
  connecting.
- `maxResponseBodyBytes = 0`, which keeps the transport default of 8 MiB: a longer body, or a longer announced
  `Content-Length`, fails the request while it is read.

## Resource servers: bearer tokens and challenges

With `StreamableHttpServerOptions::http.authorization` set, every MCP request needs a bearer token that the
configured `OAuthTokenVerifier` accepts:

- No token: `401` with `WWW-Authenticate: Bearer resource_metadata="..."` (and `scope` when scopes are required),
  without an error code (RFC 6750 section 3.1).
- A token that was presented but failed verification, a verifier that threw, a token not bound to the resource's
  audience, or a result without a task isolation key: `401` with the same challenge plus `error="invalid_token"`.
  This applies to application verifiers as well as to the built-in one.
- Missing required scopes: `403` with `error="insufficient_scope"` and the required scopes.
- `OAuthServerAuthorizationOptions::tokenVerificationExecutor` runs verification on an application executor instead
  of the HTTP I/O thread; set it when verification can block (the JWT verifier fetches keys over the network). The
  I/O worker that received the request still waits for the result.
- `protectedResourceMetadata.resource` must be an absolute `https` URL; it is the audience tokens are checked against.

### Built-in JWT verifier

`mcp::auth::jwt::AccessTokenVerifier` verifies JWT access tokens against the authorization server's JWKS and fails
closed: a token that cannot be verified for any reason (malformed, unknown key, no usable key set, wrong issuer or
audience, expired) is refused. Details are in [extensions.md](extensions.md#built-in-jwt-access-token-verifier); the
security-relevant defaults:

- Only RS256 and ES256 (`none` and HMAC cannot be configured); `crit` refused; `jku`, `x5u`, `jwk` and `x5c` are never
  followed; duplicate JSON member names refused; tokens above 16 KiB refused before decoding; RSA keys below 2048 bits
  refused.
- `iss` must equal the configured issuer exactly; `aud` must contain the protected resource identifier (or a
  configured audience); `exp` is required; `sub` is required. `AccessTokenProfile::kRfc9068` adds the RFC 9068 `typ`
  check, which the default profile does not perform.
- JWKS retrieval uses the discovery policy above: HTTPS with certificate verification, same-origin redirects, no
  private or loopback addresses, 64 KiB (checked while the body is read) and 64 keys at most, at most one fetch per
  30 s. Plain `http` is accepted only for a loopback host with `allowLoopbackHttp`; `requireHttps = false` does not
  relax this.
- `JwksCacheOptions::fetchTimeout` (default 10 s, must be positive) bounds each retrieval and each wait for a
  retrieval in flight; it replaces the policy's `requestTimeout`. A retrieval that fails, hangs past it, is dropped by
  its executor or meets a throwing clock never leaves the cache waiting: the cached set is kept and the outage rule
  applies.
- JWKS outage rule: while the JWKS endpoint is unreachable, tokens signed by a key already in the cache keep verifying
  until the cached set reaches `maximumAge` (default 3600 s since the last successful retrieval). Tokens whose key is
  not cached are refused at once, and past `maximumAge` every token is refused until a retrieval succeeds.
- Threads. What holds: verification runs on `tokenVerificationExecutor` when it is set. With
  `JwksCacheOptions::refreshExecutor` set, no retrieval runs on the I/O or verification threads, and a request whose
  key is cached within `maximumAge` never waits for a refresh. Every retrieval and every wait is bounded by
  `fetchTimeout`. What does not hold: the server's I/O worker still waits for the verification result, so a request
  that needs a retrieval (empty cache, unknown `kid`, set past `maximumAge`) holds that worker for up to
  `fetchTimeout` (10 s by default). Without a refresh executor, a refresh of a stale set still runs inline and delays
  that request, bounded by `fetchTimeout`.
- Diagnostics name the failure and the claim, never the token, its segments or claim values.

## Extensions

Every extension is off until the application enables it ([extensions.md](extensions.md)). Security-relevant behaviour:

- Extension settings and `_meta` from a peer are validated before use; on `2026-07-28` a server reads the client's
  declarations from the current request only.
- Skills: `SkillsClient` hands a file to the caller only after its size and SHA-256 digest match the manifest the
  server listed (and, for `SKILL.md`, the frontmatter); unlisted files are never requested, and listing entries that
  are invalid or listed twice are reported in `SkillListPage::problems` instead of being loaded. Approving a skill
  before it is used remains the host's job. The server refuses skills with symlinks, special files or paths that
  leave the skill tree, and checks request paths before a dynamic skill's callbacks see them (no `\`, `:`, NUL,
  `..` or invalid UTF-8). Hosts must support skills of 16 MiB, so client and server transports need
  `limits.maxMessageSizeBytes` of at least `kRequiredMaxMessageSizeBytes` (24 MiB) instead of the 1 MiB default.
- Server Cards are served before authorization, so the publisher refuses cards that carry credentials or internal
  addresses; it does not inspect `_meta` or `extensionsInfo`. Header names must be RFC 9110 tokens, and
  `resolveRemote()` refuses hop-by-hop and framing headers. A client trusts a remote's `extensionsInfo` only when
  the card came over HTTPS from that remote's origin without a cross-origin redirect. One catalog discovery fetches
  at most `maxCatalogEntryFetches` (16) entries and the card cache holds at most `maxCachedCards` (64) cards. The
  default card fetcher bounds only connecting (30 s), not the rest of the exchange.
- MCP Apps: the SDK serves and links UI resources but does not render them; sandboxing the HTML and enforcing its CSP
  is the host's job. A server whose tool links an unreadable UI resource refuses to start (stdio `run()` and the
  Streamable HTTP runner's `start()` throw).

## Legacy HTTP+SSE fallback safeguards

`StreamableHttpClient` optional legacy fallback (`2024-11-05` transport) is disabled by default unless explicitly enabled.

- Fallback is attempted only when the initial Streamable HTTP initialize `POST` returns `400`, `404`, or `405`.
- Fallback is not attempted for auth failures (`401`/`403`) or server-side failures (`5xx`).
- If the legacy `endpoint` SSE event provides an absolute URL, it must stay same-origin with the configured server URL.
- HTTP transport runtime does not auto-follow redirects, so fallback cannot loop through unbounded redirect chains.

## Legacy HTTP+SSE server compatibility safeguards

`StreamableHttpServer` optional legacy compatibility (`GET /events` + `POST /rpc`) is disabled by default.

- Build default: `MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY=OFF`
- Runtime default: `StreamableHttpServerOptions.enableLegacyHttpSseCompatibility = std::nullopt` (inherits build default)
- Legacy endpoints increase externally reachable HTTP surface and should be enabled only for required interop windows.
- Origin validation, authorization checks, protocol/version validation, and runtime limits apply to legacy endpoints the same as modern Streamable HTTP endpoints.

## Runtime limits and backpressure knobs

`mcp::security::RuntimeLimits` (`include/mcp/security/runtime_limits.hpp`) defaults:

- `maxMessageSizeBytes = 1 MiB`
- `maxConcurrentInFlightRequests = 1024`
- `maxConnections = 512`
- `maxSseStreamDuration = 30 minutes`
- `maxSseBufferedMessages = 1024`
- `maxSseBufferedBytes = 4 MiB`
- `maxRetryAttempts = 64`
- `maxRetryDelayMilliseconds = 60000`
- `maxTaskTtlMilliseconds = 24 hours`
- `maxConcurrentTasksPerAuthContext = 128`

Where limits apply:

- stdio and HTTP message parsing/size limits
- router in-flight request limits
- Streamable HTTP SSE buffering and reconnect backpressure
- task store TTL and per-auth-context active-task caps

Live `subscriptions/listen` streams (for example the ones that carry `notifications/tasks`) are bounded on both
sides. The server holds at most `maxSseBufferedBytes` (never less than one message of `maxMessageSizeBytes`) and
`maxSseBufferedMessages` events (zero sets no event limit) unread per stream: a reader that falls further behind has
its stream closed and its subscription ended, instead of growing server memory. The notifications a stateless request
emits while it is handled are held under the same limits. A live stream also ends at `maxSseStreamDuration`, checked
on delivery and on an idle stream, and a stream whose client goes away is freed and its subscription ended at once.
The client stops reading a streamed response while it holds `maxSseBufferedBytes` unread, so TCP flow control slows
the server down.

## Minimal hardening checklist

- Keep HTTPS requirements enabled for OAuth discovery and token exchange, and leave `allowLoopbackHttp` off outside local test setups.
- Keep private/local-address blocking enabled outside localhost-only test setups.
- Require `Origin` for browser-facing HTTP deployments and configure allowlists.
- Replace in-memory token storage with secure persistent storage.
- Pin the authorization server issuer (`OAuthClientAuthentication::issuer`); a client secret requires it unless you opt in with `bindCredentialsOnFirstDiscovery`.
- Serve protected resources over HTTPS and set `tokenVerificationExecutor` when the token verifier can block; give the JWT verifier's `JwksCache` a `refreshExecutor` so cached keys never wait for a refresh.
- Prefer `AccessTokenProfile::kRfc9068` for the JWT verifier when the authorization server issues RFC 9068 tokens.
- Keep the HTTP client's `connectTimeout`, and set `requestTimeout` for short exchanges you make with it.
- Tune runtime limits to expected traffic and payload sizes.

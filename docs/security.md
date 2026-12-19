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
  carries changes (another token, another issuer), never contains the token and needs no network I/O. Providers may
  also override `accessTokenWithContext()` (`TokenWithContext`) to return the token and context atomically (the built-in
  providers do); for custom providers that do not override it, the client fails closed and skips private-cache storage
  when a concurrent `401` rotation overlaps the read. The client scopes private cached results by this context, so a
  result fetched with one token is never served for another. Custom provider classes must implement
  `authorizationContext()` (it is pure virtual).
- `CachingAccessTokenProvider` caches a token and acquires a new one `refreshMargin` (default 30 s) before it expires.
  `CachingAccessTokenProvider`, `OAuthClientCredentialsProvider`, and `EnterpriseManagedAuthorizationProvider` coalesce
  concurrent token acquisitions and `401` discoveries into one in-flight request without holding internal locks across
  HTTP I/O or callbacks, so `authorizationContext()` and `rebind()` do not block on in-flight acquisitions.
  `CachingAccessTokenProvider::rebind()` wakes parked waiters atomically with in-flight commits, and waiters re-check
  the binding before returning so they retry against the new authorization server and never receive a token or error
  from a replaced binding. Concurrent waiters on a failed acquisition or discovery receive independent exception
  instances (falling back to the original `std::exception_ptr` if cloning throws instead of terminating). Oversized or
  non-positive token, assertion, and ID-JAG lifetimes clamp safely to clock limits instead of overflowing.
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
- Multi-issuer fallback: direct unpinned `discoverAuthorizationMetadata()` (`authorizationServerIssuer` empty and
  `AuthorizationDiscoveryRequest::allowAuthorizationServerFallback = true`, the default) tries usable listed
  `authorization_servers` in order when metadata discovery fails, while failing closed immediately on
  `kSecurityPolicyViolation` or invalid input; set `allowAuthorizationServerFallback = false` to try only the first
  usable listed issuer. `OAuthClientCredentialsProvider` disables multi-issuer fallback so pre-registered credentials
  never fall back to a second listed server. `EnterpriseManagedAuthorizationProvider` allows unpinned fallback only
  for portable Client ID Metadata Document clients (`https://` `clientId` URL with a non-root path, no client secret,
  and `bindCredentialsOnFirstDiscovery = false`); pinned or already-bound providers never fall back.
- Discovery compares the authorization server metadata `issuer` with the issuer the discovery URL was built from
  exactly (RFC 8414 section 3.3): a trailing slash, different letter case or an explicit default port is a mismatch,
  and an issuer with surrounding whitespace is refused. The metadata `issuer` is kept exactly as published.

### Client authentication at the token endpoint

- The method is chosen from `token_endpoint_auth_methods_supported` (`client_secret_basic` when the field is absent),
  or forced with `OAuthClientAuthentication::method`, which the server must still advertise.
  `OAuthClientCredentialsProvider` and `client_credentials` token requests always reject
  `ClientAuthenticationMethod::kNone`, even when a secret or assertion signer is configured.
- `private_key_jwt` signs an RS256 or ES256 assertion whose `aud` is the issuer (never the token endpoint URL). It
  requires the server to publish `token_endpoint_auth_signing_alg_values_supported` listing the signer's algorithm,
  including when `OAuthClientAuthentication::method` is set to `kPrivateKeyJwt` explicitly; a server that omits the
  list is refused. The signer is an interface (`jose::JwsSigner`), so the key can stay in an HSM or KMS;
  `PemJwsSigner` loads a PEM key.
- `EnterpriseManagedAuthorizationProvider` validates the resource authorization server's `token_endpoint` (URL, HTTPS,
  and `OAuthHttpSecurityPolicy` host/address rules) and client authentication method before calling `identityAssertion`
  or contacting the IdP.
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

### Elicitation and input-request validation

- For URL-mode elicitation, the client requires `url` to be a well-formed absolute `http://` or `https://` URL without
  userinfo (`@`), whitespace, or control characters (rejecting `javascript:`, `file:`, `data:`, `ftp:`, and relative
  URLs).
- For form-mode elicitation, `requestedSchema` validation accepts flat primitive properties (strings, numbers,
  integers, booleans, single-select enums) and untitled or titled multi-select enums (`type: "array"` with `items.enum`
  or `items.anyOf[{const, title}]`), rejects `$ref`/`$defs`/`definitions`/unsupported keywords and uncompilable schemas
  before invoking user handlers, and validates `ElicitResult.content` (accepting finite fractional numbers for `number`
  fields and `string[]` for multi-select enums, while rejecting non-finite numbers and fractional answers for `integer`
  fields).
- These checks, together with declared client capability checks (`elicitation.form`, `elicitation.url`, `sampling`,
  `sampling.tools`, `roots`) and sampling request (`CreateMessageRequest`) and result validation, apply equally to
  direct server-initiated requests and `2026-07-28` MRTR/task `inputRequests`.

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

- `localhost` (including trailing-dot `localhost.` and `*.localhost.`), private/local/reserved IPv4 (including
  `192.88.99.0/24`), IPv6 zone IDs (`%`), and IPv6 scoped, loopback, unspecified, multicast, unique-local, link-local,
  site-local (`fec0::/10`), and transition/special-purpose ranges (`::/96`, `::ffff:0:0:0/96`, NAT64 `64:ff9b::/96` and
  `64:ff9b:1::/48`, `100::/64`, `100:0:0:1::/64`, `2001::/23`, `2002::/16`, `3fff::/20`, `5f00::/16`, and ISATAP
  embedding blocked IPv4)
- HTTPS downgrade redirects
- cross-origin redirects (unless explicitly allowed)

The built-in HTTP clients for discovery, JWKS, Server Cards, OAuth token endpoints, and dynamic client registration
resolve DNS once per hop at connect time through `HttpClientOptions::dnsResolver` and `addressFilter`, connecting to
any allowed address of a dual-homed host and refusing hosts with no allowed addresses (preventing DNS rebinding).
Custom fetchers and executors retain strict pre-flight DNS validation (refusing a host if any resolved address is
blocked).

`requestTimeout` is the deadline of each discovery retrieval, redirects included, from the first connection to the last
body byte; zero disables it. The built-in fetcher enforces it and throws `AuthorizationDiscoveryError`
(`kNetworkFailure`) when it passes. A custom `DiscoveryHttpFetcher` receives it as `DiscoveryHttpRequest::timeout`,
together with `maxResponseBytes`, the largest body the caller accepts (`fetchDiscoveryResource(..., maxResponseBytes)`),
and should enforce both. DNS lookups are bounded only by the system resolver.

### Token request and dynamic registration execution defaults

`OAuthHttpSecurityPolicy` defaults:

- `requireHttps = true`
- `allowLoopbackHttp = false`
- `allowPrivateAndLocalAddresses = false`
- `dnsResolver` (unset; system DNS)
- `requireSameOriginRedirects = true` (retained for source compatibility; cross-origin redirects on token requests are
  always refused regardless of this flag)
- `maxRedirects = 2`

Additional hardening:

- unconditionally refuses cross-origin redirects on token requests regardless of `requireSameOriginRedirects`,
  preventing POST body credentials, grants, and assertions from leaking across origins
- enforces private/local address blocking on token endpoints and redirect hops; private-network authorization servers
  require setting `allowPrivateAndLocalAddresses = true`
- rejects redirects that can rewrite credential-bearing methods (for example, `POST` to `GET` rewriting classes)
- dynamic client registration (`resolveClientRegistration`) enforces `ResolveClientRegistrationRequest::securityPolicy`
  (`OAuthHttpSecurityPolicy`) and `requestTimeout` (default `30 s`, must be positive) on `registration_endpoint`, with
  connect-time IP filtering and a 1 MiB response body limit in the built-in HTTP executor

### Loopback opt-in

`allowLoopbackHttp` (off by default, on both policies) accepts plain `http` for a loopback host (`localhost`,
`127.0.0.0/8`, `[::1]`) although `requireHttps` stays true, and exempts exactly those hosts from the
private-address block on discovery, token endpoints, and dynamic client registration. Every other host still needs
HTTPS and a public address. It exists for local harnesses such as the MCP conformance suite; leave it off in
production.

- The authorization providers (`OAuthResourceAuthorizationOptions`) and `discoverAuthorizationMetadata()` ignore the
  opt-in unless the MCP endpoint is itself a loopback host, so a remote resource cannot use it to reach local ports or
  to receive credentials over plain HTTP. The token request path of the authorization-code client
  (`executeTokenRequestWithPolicy`) has no MCP endpoint to check and still honours the opt-in as configured.
- The public `parseProtectedResourceMetadata()` and `parseAuthorizationServerMetadata()` functions stay HTTPS-only.
- `JwksCache` narrows `allowLoopbackHttp` to loopback `jwks_uri` hosts so a remote JWKS endpoint cannot redirect to
  plain loopback HTTP; `requireHttps = false` does not admit plain `http`.
- `ServerCardClient` narrows `allowLoopbackHttp` to loopback top-level card or catalog URLs, also on redirects.
- Dynamic client registration (`resolveClientRegistration`) narrows `securityPolicy.allowLoopbackHttp` to loopback
  `http` or `https` `authorizationServerMetadata.issuer` hosts, so a remote issuer cannot use it to reach loopback HTTP
  or HTTPS `registration_endpoint` URLs.

## HTTP client deadlines, cancellation, and egress filtering

`mcp::transport::http::HttpClientOptions` (used by `Client::connectHttp()` and by the SDK's own HTTP fetchers):

- `connectTimeout = 30 s`: the TCP connect and, for `https`, the TLS handshake. Name resolution is bounded only by the
  system resolver. Zero disables it.
- `requestTimeout = 0` (none): the deadline of one whole exchange (connect, send, read a response that is read
  whole). MCP requests keep the default because a tool call or a `GET` listen stream may legitimately take long; set
  it for short exchanges. A response handed over as a live stream (`subscriptions/listen`) is bounded until its
  response header arrives, not while the stream is read.
- `maxResponseBodyBytes = 0`, which keeps the transport default of 8 MiB: a longer body, or a longer announced
  `Content-Length`, fails the request while it is read.
- `dnsResolver` and `addressFilter`: `HttpClientRuntime::execute()` resolves the target host once per request, passes
  each resolved numeric IP through `addressFilter` before opening a TCP socket (preserving the original `Host` header
  and TLS SNI/hostname verification), and throws `HttpClientAddressBlockedError` if every resolved candidate is
  rejected.
- `RequestCancellation` (`ServerRequest::cancellation`, with `waitFor()`) and `HttpClientRuntime::cancelInFlight()` cooperatively abort
  in-flight exchanges during DNS resolution, connect, TLS handshake, request write, header read, or whole-body read, and
  interrupt SSE reconnect and listen-poll backoff waits on `closeRequestStream()`, `closeLiveStreams()`, or transport `stop()`.

## Resource servers: bearer tokens and challenges

With `StreamableHttpServerOptions::http.authorization` set, every MCP request needs a bearer token that the
configured `OAuthTokenVerifier` accepts:

- No token: `401` with `WWW-Authenticate: Bearer resource_metadata="..."` (and `scope` when scopes are required),
  without an error code (RFC 6750 section 3.1).
- A token that was presented but failed verification, a verifier that threw, a token not bound to the resource's
  audience, or a result without a task isolation key: `401` with the same challenge plus `error="invalid_token"`.
  This applies to application verifiers as well as to the built-in one.
- Missing required scopes: `403` with `error="insufficient_scope"` and the required scopes.
- No thread waits for a slow token verification. The verification starts on the handler thread that handles the
  request. A verifier that implements `OAuthAsyncTokenVerifier` (the built-in JWT verifier does) answers through a
  callback when it has to wait; any other verifier can be moved to
  `OAuthServerAuthorizationOptions::tokenVerificationExecutor`. Either way the request is parked meanwhile, for at
  most `HttpServerOptions::deferredRequestTimeout` (30 s, then `503`). A verifier that is neither asynchronous nor on
  an executor runs on the handler thread and holds it until it returns.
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
  configured audience); `exp` is required; `sub` is required. `AccessTokenClaims` clamps out-of-range RFC 7519
  `NumericDate` values (`exp`, `nbf`, `iat`) to `std::chrono::system_clock::time_point` limits.
  `AccessTokenProfile::kRfc9068` adds the RFC 9068 `typ` check, which the default profile does not perform.
- JWKS retrieval uses the discovery policy above: HTTPS with certificate verification, same-origin redirects, no
  private or loopback addresses, 64 KiB (checked while the body is read) and 64 keys at most, at most one fetch per
  30 s. `JwksCache` rejects `jwksUri` values containing `#fragment` at construction with `std::invalid_argument`, and
  narrows `allowLoopbackHttp` to loopback `jwks_uri` hosts so remote endpoints cannot redirect to plain loopback HTTP;
  `requireHttps = false` does not relax this.
- `JwksCacheOptions::fetchTimeout` (default 10 s, must be positive) bounds each retrieval and each wait for a
  retrieval in flight; it replaces the policy's `requestTimeout`. A retrieval that fails, hangs past it, is dropped by
  its executor or meets a throwing clock never leaves the cache waiting: the cached set is kept and the outage rule
  applies.
- JWKS outage rule: while the JWKS endpoint is unreachable, tokens signed by a key already in the cache keep verifying
  until the cached set reaches `maximumAge` (default 3600 s since the last successful retrieval). Tokens whose key is
  not cached are refused at once, and past `maximumAge` every token is refused until a retrieval succeeds.
- Threads: the token is checked on the handler thread that handles the request, and that thread never waits for a
  key retrieval. A request that needs one (empty cache, unfamiliar `kid`, set past `maximumAge`) is parked and
  continues when the retrieval has ended; requests whose key is cached are answered meanwhile. Retrievals run on
  `JwksCacheOptions::refreshExecutor`, or without one on the blocking executor of `JwksCacheOptions::runtime`; the
  cache starts no thread. An unauthenticated caller can make the server retrieve the keys by sending tokens with
  unfamiliar `kid` values, at most once per `minimumFetchInterval` (30 s); such requests hold a connection, not a
  thread, until the retrieval ends.
- Diagnostics name the failure and the claim, never the token, its segments or claim values.

## Extensions

Every extension is off until the application enables it ([extensions.md](extensions.md)). Security-relevant behaviour:

- Extension settings and `_meta` from a peer are validated before use; on `2026-07-28` a server reads the client's
  declarations from the current request only.
- Skills: `SkillsClient` hands a file to the caller only after its size and SHA-256 digest match the manifest the
  server listed (and, for `SKILL.md`, the frontmatter); unlisted files are never requested, and listing entries that
  are invalid or listed twice are reported in `SkillListPage::problems` instead of being loaded. `SkillsClientOptions`
  caps `"dynamic"` skills at `maxDynamicSkillFiles` (512) and `maxDynamicSkillBytes` (16 MiB), and `readDirectory()`
  rejects entries with unsafe paths or outside the requested directory (direct children only). Approving a skill
  before it is used remains the host's job. On the server, `SkillCatalog` walks, reads, and re-hashes disk files
  through bounded no-follow descriptors/handles (pinned root fd with `openat(..., O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)`
  on POSIX; absolute roots and non-delete-shared pinned directory handles with final-path verification on Windows) to
  prevent symlink/reparse-point TOCTOU escapes, FIFO hangs, and unbounded reads, enforces hard directory-walk caps
  `SkillCatalogOptions::maxDirectoryFiles` (8192) and `maxDirectoryBytes` (256 MiB), and validates single-pass
  percent-decoded path segments (no empty, `.`, `..`, `\`, `:`, NUL, invalid UTF-8, trailing dots/spaces, or Windows
  reserved device names, plus a canonical `SKILL.md` guard on dynamic skills). Hosts must support skills of 16 MiB, so
  client and server transports need `limits.maxMessageSizeBytes` of at least `kRequiredMaxMessageSizeBytes` (24 MiB)
  instead of the 1 MiB default.
- Server Cards are served before authorization, so the publisher refuses cards that carry credentials or internal
  addresses; it does not inspect `_meta` or `extensionsInfo`. `ServerCard::parse()` bounds documents to
  `kMaxServerCardDocumentBytes` (1 MiB) and JSON nesting depth to `kMaxServerCardJsonNestingDepth` (64, shared with
  `discoverCatalog()`). `websiteUrl` and `repository.url` require `http`/`https`, and `icons[].src` requires
  `http`/`https` or base64-encoded `data:image/*`. Header names must be RFC 9110 tokens, and `resolveRemote()` refuses
  hop-by-hop and framing headers. `resolveRemote()` expands URL templates per URI component: templates declare a
  literal `http://`/`https://` scheme or start with a leading base-URL variable (`{baseUrl}`, `{baseUrl}/mcp`) that
  requires `https://` unless `RemoteInputValues::allowLoopbackHttp` opts in for loopback hosts; whole-host variables
  accept multi-label ASCII DNS names while partial or literal-adjacent host variables stay single DNS labels; path and
  query variables are RFC 3986 percent-encoded; fragments, userinfo, backslashes, unexpanded placeholders, raw or
  percent-encoded dot segments, malformed or variable-spliced `%` escapes, literal `%2f`/`%5c` in paths, empty
  collapsed path segments, numeric/`inet_aton` IPv4 host forms, and trailing DNS dots are refused across caller values
  and untrusted card `default`/`value`/`choices` alike. `discoverDomain()` accepts bare DNS host names only. A client
  trusts a remote's `extensionsInfo` only when the card came over HTTPS from the expanded remote origin without a
  cross-origin redirect. One catalog discovery fetches at most `maxCatalogEntryFetches` (16) entries and the card
  cache holds at most `maxCachedCards` (64) cards. The default card fetcher enforces
  `DiscoverySecurityPolicy::requestTimeout` (30 s, redirects included) and `maxDocumentBytes` (default 1 MiB; zero
  accepts no body), and resolves DNS once per hop at connect time through `HttpClientOptions::addressFilter`.
- MCP Apps: the SDK serves and links UI resources but does not render them; sandboxing the HTML and enforcing its CSP
  is the host's job. `apps::isUiResourceUri()` requires lowercase `ui://`, a non-empty authority (not `.` or `..`),
  RFC 3986 characters without whitespace, control bytes, backslashes, or malformed percent-escapes, and no raw or
  percent-decoded `..` path segments. `registerUiResource()` and `UiResourceMeta::toJson()` throw
  `std::invalid_argument` on CSP origin tokens failing `apps::isValidCspDomain()` (empty, `;`, `,`, whitespace, control
  characters, or quotes), while `UiResourceMeta::fromJson()` drops invalid peer CSP lists. A server whose tool links an
  unreadable UI resource refuses to start (stdio `run()` and the Streamable HTTP runner's `start()` throw).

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

- stdio and HTTP message parsing/size limits (`HttpServerRuntime` enforces `limits.maxMessageSizeBytes` on incoming
  plain and TLS request bodies, returning HTTP `413 Payload Too Large` with graceful close, alongside a fixed 64 KiB
  request header limit returning HTTP `431 Request Header Fields Too Large`)
- Streamable HTTP routing-header validation (duplicate `MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`, and
  `Mcp-Param-*` headers and comma-joined `MCP-Protocol-Version`/`Mcp-Method` values are rejected with HTTP `400` and
  `-32020` on `2026-07-28`; duplicate legacy `MCP-Protocol-Version` and `validateServerRequest()` return HTTP `400`)
- router in-flight request limits
- Streamable HTTP SSE parsing (`maxMessageSizeBytes` applies to each single SSE line and the combined `id` + `event` +
  `data` size of each event; zero accepts no event payload), SSE buffering, reconnect backpressure, and pre-activation
  subscription buffering (capped at 4096 pending messages per subscription; overflowing terminates the subscription with
  a JSON-RPC internal error and closes the HTTP SSE stream, including when `SubscriptionRegistry::close()`,
  `closeAll()`, or `Server::stop()` closes an overflowed subscription before activation drains it)
- task store TTL, per-auth-context active-task caps, and strict `InMemoryTaskStore` principal isolation (anonymous
  tasks are visible only to anonymous callers, and authenticated tasks only to the matching `authContext`)

Live `subscriptions/listen` streams (for example the ones that carry `notifications/tasks`) are bounded on both
sides. The server holds at most `maxSseBufferedBytes` (never less than one message of `maxMessageSizeBytes`) and
`maxSseBufferedMessages` events (zero sets no event limit) unread per stream: a reader that falls further behind has
its stream closed and its subscription ended, instead of growing server memory. The notifications a stateless request
emits while it is handled are held under the same limits. A live stream also ends at `maxSseStreamDuration`, checked
on delivery and on an idle stream, and a stream whose client goes away is freed and its subscription ended at once.
On the client, concurrent active `subscriptions/listen` streams are capped at `Client::kDefaultMaxConcurrentSubscriptions`
(default `64`; configure with `Client::setMaxConcurrentSubscriptions()`, which requires a positive limit, and exceeding
the cap throws `std::runtime_error`), and `ClientSubscription::cancel()` frees its cap slot immediately. The client
stops reading a streamed response while it holds `maxSseBufferedBytes` unread, so TCP flow control slows the server
down.

## Schema validation bounds

Schemas the SDK validates against can come from a peer, such as the requested schema of an elicitation. The schema validator
(`include/mcp/schema/validator.hpp`) analyses every schema before it compiles it and refuses, with a diagnostic, what
it cannot evaluate within bounded recursion: reference cycles that apply subschemas to the same instance location,
references nested deeper than `SchemaValidationBudget::maxSchemaDepth` (192), and the reference and identifier forms
whose resolution it does not reproduce. Evaluation runs inside the validator's error boundary, so a malformed schema
or instance yields a diagnostic, not an exception. Instances nested deeper than 1024 levels, `pattern`
expressions longer than 2048 bytes or with groups nested deeper than 32, and `const`, `enum` or `uniqueItems` values
compared deeper than 8 levels are refused. The full list of bounds is in
[Concurrency and Lifetime](concurrency.md#known-limits). Two costs are bounded only by the message size: `uniqueItems`
on a large array takes time quadratic in its length, and a backtracking `pattern` on a long string can take seconds.

## Minimal hardening checklist

- Keep HTTPS requirements enabled for OAuth discovery and token exchange, and leave `allowLoopbackHttp` off outside local test setups.
- Keep private/local-address blocking enabled outside localhost-only test setups.
- Require `Origin` for browser-facing HTTP deployments and configure allowlists.
- Replace in-memory token storage with secure persistent storage.
- Pin the authorization server issuer (`OAuthClientAuthentication::issuer`); a client secret requires it unless you opt in with `bindCredentialsOnFirstDiscovery`.
- Serve protected resources over HTTPS. Use a token verifier that does not block the handler threads: the built-in JWT verifier, your own `OAuthAsyncTokenVerifier`, or a blocking verifier behind `tokenVerificationExecutor`.
- Prefer `AccessTokenProfile::kRfc9068` for the JWT verifier when the authorization server issues RFC 9068 tokens.
- Keep the HTTP client's `connectTimeout`, and set `requestTimeout` for short exchanges you make with it.
- Tune runtime limits to expected traffic and payload sizes.

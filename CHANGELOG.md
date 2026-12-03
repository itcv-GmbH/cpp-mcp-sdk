# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

Every extension below is off until the application enables it. Identifiers, pinned specification commits,
protocol revisions and known limits are in [docs/extensions.md](docs/extensions.md); examples are in
[examples/](examples/README.md).

### Added

- **Extension framework**: `ext::ExtensionRegistry` binds methods, `Mcp-Name` header sources and `resultType` values to
  an extension id; `ServerCapabilities::setExtension()`, `ClientCapabilities::setExtension()`,
  `SimpleServer::extension()` and `Client::declareExtension()` opt in; `ext::clientDeclaresExtension()` and
  `ext::clientExtensionSettings()` read the caller's declaration (current request on `2026-07-28`, `initialize`
  otherwise); `Client::serverExtensions()` reads the server's advertisement; `RequestContext` carries
  `clientExtensions` and the raw request `_meta` (`requestMeta`); `ext::makeMissingExtensionError()` builds `-32021`.
- **HTTP routes**: `HttpRoute`, `StreamableHttpServer::addRoute()` and `StreamableHttpServerRunnerOptions::routes`
  serve extra `GET` routes next to the MCP endpoint, optionally before authorization. The HTTP runtime passes
  `OPTIONS` requests on: routes answer `204`, the MCP endpoint `405`.
- **Tasks** (`io.modelcontextprotocol/tasks`, `2026-07-28`): `CallToolResult::runAsTask()` with `ToolTaskContext`
  (status message, TTL, poll interval, in-task input with `requestInput()`, cooperative cancellation) and
  `ToolCallError` for the `failed` state; `ServerConfiguration::defaultTaskTtl`; `Mcp-Name: <taskId>` sent and checked
  on `tasks/get`, `tasks/update` and `tasks/cancel`. Client: `callToolOrTask()`, `fetchTask()`, `provideTaskInput()`,
  `requestTaskCancellation()`, `waitForTask()` (polls at `pollIntervalMs`, at most `TaskWaitOptions::maxPollInterval`,
  default 1 minute, and answers input requests), `listenTasks()`, a persistable `TaskHandle`, and
  `MissingRequiredCapabilityError` for `-32021`.
- **MCP Apps** (`io.modelcontextprotocol/ui`, stable revision `2026-01-26`): `apps::kStableRevision`,
  `apps::isValidCspDomain()`, `enableApps()` (for capabilities, a `SimpleServer` or a created `Server`),
  `registerUiResource()`, `linkTool()`, `registerAppTool()` (also for tools that answer `runAsTask()`), a start-time
  check that every linked UI resource is readable (`validateToolUiLinks()`, `requireReadableUiLinks()`), and
  `clientSupportsApps()` on the server; `declareAppsSupport()`, `serverSupportsApps()` and
  `resolveToolUiResourceUri()` on the client. `ext::ExtensionRegistry` pre-registers the `io.modelcontextprotocol/ui`
  descriptor (`knownRevisions = {"2026-01-26"}`) without enabling Apps. `ResourceDefinition::listed` keeps a resource
  out of `resources/list`.
- **Skills** (`io.modelcontextprotocol/skills`, beta): `SkillCatalog` (from a directory, from memory or generated;
  hard directory-walk caps `SkillCatalogOptions::maxDirectoryFiles` default `8192` and `maxDirectoryBytes` default
  `256 MiB`), `SkillsServer` (`skills/list`, `skills/get`, `resources/read`, optional `resources/directory/read`, also
  on `initialize`-based sessions) and `SkillsClient` (with `SkillsClientOptions::maxDynamicSkillFiles` default `512`
  and `maxDynamicSkillBytes` default `16 MiB`), which verifies size, SHA-256 digest and frontmatter before it hands
  out a file, never prefetches, and reports rejected listing entries in `SkillListPage::problems`
  (`SkillEntryProblem`). `SkillCatalogOptions::maxMessageSizeBytes` and `kRequiredMaxMessageSizeBytes` (24 MiB) size
  the transports for skills of up to 16 MiB; `SkillMarkdown::parseRemote()` reads a server's `SKILL.md`. New build
  option `MCP_SDK_ENABLE_SKILLS` (Conan `with_skills`), on by default.
- **Server Cards** (`io.modelcontextprotocol/server-card`, beta): `ServerCardBuilder`, `ServerCardPublisher` (card at
  `<endpoint>/server-card` with CORS, `Cache-Control`, strong `ETag` and `304`; optional AI Catalog; refuses cards that
  contradict `server/discover` or disclose credentials or internal addresses) and `ServerCardClient` (fetch, cache of
  at most `maxCachedCards` cards, revalidate, catalog discovery that fetches at most `maxCatalogEntryFetches` entries
  and returns the rest as `UnresolvedCatalogEntry` for `fetchCatalogEntry()`, trusted `extensionsInfo` only from the
  remote's HTTPS origin, `RemoteInputValues::allowLoopbackHttp`, `kMaxServerCardDocumentBytes` 1 MiB,
  `kMaxServerCardJsonNestingDepth` 64).
- **OAuth Client Credentials** (`io.modelcontextprotocol/oauth-client-credentials`): `OAuthClientCredentialsProvider`
  with `client_secret_basic`, `client_secret_post` or `private_key_jwt`, `connectOAuthClientCredentials()`, and the
  declare/advertise helpers. `OAuthResourceAuthorizationOptions::bindCredentialsOnFirstDiscovery` (default off) lets a
  client secret without a pinned issuer bind to the first authorization server the resource names;
  `tokenRequestTimeout` (default 30 s) bounds each request of the built-in token executor.
- **Enterprise-Managed Authorization** (`io.modelcontextprotocol/enterprise-managed-authorization`):
  `EnterpriseManagedAuthorizationProvider` (RFC 8693 token exchange for an ID-JAG at the IdP, then the jwt-bearer grant
  at the authorization server; the identity assertion comes from an application callback),
  `connectEnterpriseManagedAuthorization()`, and the declare/advertise helpers.
- **OAuth foundation**: token endpoint client (`requestToken()`, typed success and error responses), client
  authentication including `private_key_jwt` client assertions, JWS primitives for RS256 and ES256
  (`mcp::auth::jose`, with a `JwsSigner` interface for HSM or KMS keys), `AccessTokenProvider` (including optional
  atomic `accessTokenWithContext()` / `TokenWithContext`) and `CachingAccessTokenProvider` plugged into the HTTP client
  (`accessTokenProvider`), new authorization server metadata fields (`token_endpoint_auth_methods_supported`,
  `token_endpoint_auth_signing_alg_values_supported`, `grant_types_supported`,
  `authorization_grant_profiles_supported`, `jwks_uri`; `authorization_endpoint` is optional),
  `AuthorizationDiscoveryRequest::allowAuthorizationServerFallback` (default `true`),
  `OAuthHttpSecurityPolicy::allowPrivateAndLocalAddresses` (default `false`) and `dnsResolver`,
  `ResolveClientRegistrationRequest::securityPolicy` and `requestTimeout` (default `30 s`), and the default-off
  `allowLoopbackHttp` opt-in on `DiscoverySecurityPolicy` and `OAuthHttpSecurityPolicy`.
- **Built-in JWT access-token verifier** (`mcp::auth::jwt::AccessTokenVerifier`, an `OAuthTokenVerifier`) with a
  `JwksCache` (refresh, fetch throttle, bounded use of cached keys while the JWKS endpoint is unreachable) and an
  optional RFC 9068 profile. `JwksCacheOptions::fetchTimeout` (default 10 s) bounds every key retrieval and every wait
  for one; the optional `JwksCacheOptions::refreshExecutor` runs retrievals off the request path. Opt-in; application
  verifiers keep working unchanged.
- **Limits, cancellation, and egress filtering**: `RuntimeLimits::maxSseBufferedBytes` (default 4 MiB) caps what one
  live SSE stream holds for a slow reader, on the server and on the client. `HttpClientOptions::connectTimeout`
  (default 30 s), `requestTimeout` (default zero, no deadline), `maxResponseBodyBytes` (zero keeps 8 MiB),
  `dnsResolver`, `addressFilter`, and `HttpClientAddressBlockedError` (exported from `<mcp/transport/all.hpp>`).
  `mcp::transport::http::RequestCancellation` (`ServerRequest::cancellation`) and `HttpClientRuntime::cancelInFlight()`
  for thread-safe cancellation of in-flight HTTP client exchanges. `DiscoverySecurityPolicy::requestTimeout` (default
  30 s), passed to a custom fetcher as `DiscoveryHttpRequest::timeout` together with
  `DiscoveryHttpRequest::maxResponseBytes`, and a `maxResponseBytes` parameter on `fetchDiscoveryResource()`. Defaults
  are listed in [docs/security.md](docs/security.md).
- `Server::validateStart()` runs a server's start validators without starting it, including those registered for the
  extensions it advertises with `Server::setExtensionStartValidator()`.
- Lower-level transport, MRTR, and server APIs: `StreamableHttpServer::streamCount()` and `setStreamClosedHandler()`,
  `StreamableHttpServerRunner::streamCount()`, `Transport::closeRequestStream()` and
  `StreamableHttpClient::closeRequestStream()`, `SseStreamChannel(maxBufferedBytes, maxBufferedWrites)` and
  `bufferedBytes()`, `mcp::http::sse::EventStreamParser`, `jsonrpc::Router::stopOutboundRequests()`,
  `util::TaskReceiver::setErrorReporter()`, `TaskRecordResult::revision` and `TaskInputUpdateResult::revision`,
  `mrtr::makeInputFetcher(InputHandlerSet, ClientCapabilityKinds, RequestContext)` and
  `ClientCapabilityKinds::samplingTools`, and `SubscriptionScope`, with which `SubscriptionRegistry` keys a
  subscription by stream and records its owner (optional `stream` arguments, `cancelOwned()`, `cancelStream()`).
- Build options `MCP_SDK_CONFORMANCE_TESTS` (official conformance suite lane), `MCP_SDK_TS_INTEROP_TESTS`
  (TypeScript SDK interop lane), both off by default, and `MCP_SDK_CATCH2_JUNIT_DIR` (directory for per-executable
  Catch2 JUnit XML files produced by `ctest`, empty by default).
- Build option `MCP_SDK_SANITIZER` (`address` for AddressSanitizer with UndefinedBehaviorSanitizer, `thread` for
  ThreadSanitizer), off by default.
- Examples `tasks_extension`, `apps_extension`, `skills_extension`, `server_card`, `oauth_client_credentials`,
  `enterprise_managed_authorization` and `jwt_resource_server` (using separate bounded `boost::asio::thread_pool`
  pools joined on shutdown for JWT verification and JWKS refreshes); documentation in `docs/extensions.md`.

### Changed

- On `2026-07-28` connections, `tasks/cancel` for a task that already finished returns an empty acknowledgement
  instead of `-32602`. Sessions on `2025-11-25` keep `-32602`.
- `notifications/tasks` are delivered to `subscriptions/listen` streams whenever the tasks extension is enabled. The
  subscription acknowledgement lists only the caller's own tasks; it no longer echoes unknown or foreign task ids.
- `tools/list` for `2026-07-28` peers no longer carries `execution` (it is not part of that revision's `Tool`
  schema); `2025-11-25` sessions keep it.
- The `-32021` error for undeclared input kinds carries `data.requiredCapabilities` as a ClientCapabilities object
  (for example `{"elicitation": {"form": {}}}`) instead of an array of method names.
- Authorization server discovery compares the metadata `issuer` exactly (RFC 8414 section 3.3). A trailing slash,
  different letter case or an explicit default port is no longer tolerated, and an issuer with surrounding whitespace
  is refused. The `issuer` is kept exactly as published.
- `private_key_jwt` requires the authorization server to list the signer's algorithm in
  `token_endpoint_auth_signing_alg_values_supported`, including when `private_key_jwt` is selected explicitly; a server
  that omits the list is refused for that method.
- A bearer token that was presented but rejected (by any `OAuthTokenVerifier`, or because the verifier threw) gets
  `401` with `error="invalid_token"` in `WWW-Authenticate`. A request without credentials still gets no error code.
- `subscriptions/listen` responses stream live over SSE instead of being delivered when the stream closes.
- On `2026-07-28`, an HTTP error response (status 400 or higher) that carries a JSON-RPC error body is returned to the
  caller as that error instead of a transport exception.
- yaml-cpp (0.9) is a new default dependency, required while Skills is on. Because Skills needs OpenSSL, configuring
  `MCP_SDK_ENABLE_AUTH=OFF` or `MCP_SDK_ENABLE_TLS=OFF` now also needs `MCP_SDK_ENABLE_SKILLS=OFF`; with Conan,
  `with_auth=False` (or `with_tls=False`) now also needs `with_skills=False`.
- README and AGENTS.md state the language level as C++17, which the build has always pinned.
- `apps::linkTool()` takes the `Server` the definition is registered on (`linkTool(server, definition, link)` instead
  of `linkTool(definition, link)`) and installs the start-time link check there. All three `apps::enableApps()`
  overloads (`ServerCapabilities&`, `SimpleServer&`, `Server&`) register the process-wide check
  (`Server::setExtensionStartValidator()`), so every server that advertises Apps is checked, including one that writes
  `_meta.ui` itself and uses only core `registerTool()`. The check also covers the deprecated flat `ui/resourceUri`
  key, and its error messages name the tool and the key.
- `apps::isUiResourceUri()` now requires lowercase `ui://`, a non-empty authority (not `.` or `..`), RFC 3986
  characters without whitespace, control bytes, backslashes, or malformed percent-escapes, and no raw or
  percent-decoded `..` path segments. `UiResourceMeta::toJson()` and `apps::registerUiResource()` now throw
  `std::invalid_argument` on CSP origin tokens failing `apps::isValidCspDomain()` (empty strings, `;`, `,`, whitespace,
  control characters, or quotes), while `UiResourceMeta::fromJson()` drops peer CSP lists containing invalid entries.
- `OAuthClientCredentialsProvider` and `EnterpriseManagedAuthorizationProvider` refuse a client secret without
  `client.issuer` at construction (`OAuthClientError`, `kInvalidInput`, nothing sent). Set the issuer the secret is
  registered with, or set `bindCredentialsOnFirstDiscovery`. `OAuthClientCredentialsProvider` (and
  `client_credentials` token requests) always reject `ClientAuthenticationMethod::kNone`, even when a secret or signer
  is configured, and `OAuthClientCredentialsProvider` never falls back to a second listed authorization server.
  `EnterpriseManagedAuthorizationProvider` falls back across listed authorization servers only for unpinned portable
  Client ID Metadata Document clients without a client secret or `bindCredentialsOnFirstDiscovery`, and validates the
  resource authorization server's `token_endpoint` (URL, HTTPS, and `OAuthHttpSecurityPolicy` host/address rules) and
  authentication method before calling `identityAssertion` or contacting the IdP. Direct unpinned
  `discoverAuthorizationMetadata()` tries usable listed `authorization_servers` in order unless
  `allowAuthorizationServerFallback` is set to `false` (failing closed on `kSecurityPolicyViolation`).
- `AccessTokenProvider::authorizationContext()` is a new pure virtual function, so custom provider classes must
  implement it. The client scopes private cached results by it, so a result fetched with one token is never served for
  another (the scope used to follow only the static bearer token). While a provider is set, a static `bearerToken` on
  the same options is no longer sent.
- HTTP client connects, the MCP transport's included, give up after 30 s (`HttpClientOptions::connectTimeout`; zero
  waits as before). The built-in discovery fetcher gives up after 30 s and throws `AuthorizationDiscoveryError`
  (`kNetworkFailure`) instead of raw Boost errors; the providers' built-in token executor gives up after 30 s and stops
  reading a response at 1 MiB.
- The loopback-HTTP opt-ins of the authorization providers and of `discoverAuthorizationMetadata()` are ignored unless
  the MCP endpoint is itself a loopback host. `JwksCache` rejects `jwksUri` values containing `#fragment` at
  construction with `std::invalid_argument`, narrows `allowLoopbackHttp` to loopback `jwks_uri` hosts so remote
  endpoints cannot redirect to plain loopback HTTP, and no longer admits plain `http` via `requireHttps = false`. The
  JWKS size limit applies while the body is read.
- `StreamableHttpServerRunner::start()` calls the server factory once and runs that server's start validators before
  it binds. When one refuses (for example an MCP Apps tool linking an unreadable UI resource), `start()` reports the
  reason to `transportOptions.http.errorReporter` and throws, and the runner stays stopped; before, the first request
  failed instead. The validated server serves the first session or the stateless requests, so the number of factory
  calls is unchanged. `CombinedServerRunner` behaves the same.
- `tasks/update` refuses an outstanding key whose value is not a valid `InputResponse` (`-32602`, nothing applied) and
  ignores keys that are not outstanding, whatever their value. Before, any invalid value was refused at parse time with
  `-32600` (HTTP 400 over Streamable HTTP). An update that applied nothing notifies no subscriber.
- `SkillsClient::listSkills()` and `listAllSkills()` report invalid entries, and every copy of a URI listed more than
  once, in `SkillListPage::problems` instead of throwing; the other entries are returned.
- Skills message size: a skill may hold 16 MiB and each file travels whole in one `resources/read` response, so a
  Skills host and server need `limits.maxMessageSizeBytes` of at least `kRequiredMaxMessageSizeBytes` (24 MiB) instead
  of the 1 MiB default. Set it on the client transport (`HttpClientOptions::limits`, `StdioClientOptions::limits`), on
  the server transport (`StreamableHttpServerOptions::http.limits`, `StdioServerOptions::limits`) and in
  `SkillCatalogOptions::maxMessageSizeBytes`. The defaults are unchanged; a catalog now warns (through `onWarning`, else
  on standard error) about each file and skill whose response would exceed its limit, and server pages end before they
  would, so a page can hold fewer than `pageSize` entries.
- Skills: skill paths, manifest resource URIs, dynamic skill requests (with single-pass canonical percent-decoding,
  including the `SKILL.md` directory-read guard), and client directory listings (requiring direct-child entries) now
  reject empty, `.`, or `..` segments, `\`, `:`, NUL, invalid UTF-8, trailing dots or spaces, and Windows reserved
  device names; invalid dynamic requests are answered as unknown resources without invoking callbacks.
  `SkillCatalog::addDirectory()` now enforces hard walk caps `SkillCatalogOptions::maxDirectoryFiles` (default `8192`)
  and `maxDirectoryBytes` (default `256 MiB`), throwing `std::invalid_argument` if exceeded; `SkillsClient::readSkillFile()`
  enforces `SkillsClientOptions::maxDynamicSkillFiles` (default `512`) and `maxDynamicSkillBytes` (default `16 MiB`) on
  `"dynamic"` skills, throwing `SkillVerificationError` (`kSize`) if exceeded (raise those options if a directory or
  dynamic skill legitimately exceeds the defaults). `SkillsClient` accepts the YAML core-schema tags (`!!str`, `!!int`
  and so on) in a server's `SKILL.md`.
- Server Cards: `ServerCard::parse()` now caps documents at `kMaxServerCardDocumentBytes` (1 MiB) and JSON nesting
  depth at `kMaxServerCardJsonNestingDepth` (64, shared with `discoverCatalog()`). `websiteUrl` and `repository.url`
  require `http`/`https`, and `icons[].src` requires `http`/`https` or base64-encoded `data:image/*`.
  `ServerCardClient::discoverDomain()` now accepts bare DNS host names only (rejecting ports, schemes, userinfo, paths,
  queries, fragments, brackets, trailing dots, and numeric/`inet_aton` IPv4 host forms). `resolveRemote()` now expands
  URL templates per URI component: templates declare a literal `http://`/`https://` scheme or start with a leading
  base-URL variable (`{baseUrl}`, `{baseUrl}/mcp`) requiring `https://` unless `RemoteInputValues::allowLoopbackHttp`
  opts in for loopback hosts; whole-host variables accept multi-label ASCII DNS names while partial or literal-adjacent
  host variables stay single labels; path and query variables are RFC 3986 percent-encoded; fragments, userinfo,
  backslashes, unexpanded placeholders, raw or percent-encoded dot segments, malformed or variable-spliced `%` escapes,
  literal `%2f`/`%5c` in paths, empty collapsed path segments, numeric/`inet_aton` IPv4 host forms, and trailing DNS
  dots are refused across caller values and card `default`/`value`/`choices` alike. A catalog discovery fetches at most
  16 `url` entries by default (`maxCatalogEntryFetches`); the rest come back in `CatalogDiscoveryResult::unresolved`.
  The card cache holds at most 64 cards (`maxCachedCards`). Header names must be RFC 9110 tokens and `resolveRemote()`
  refuses hop-by-hop and framing headers. The publisher also refuses literal values or defaults of the variables a
  credential header refers to, credential queries in URLs that start with a template or have a templated port, and
  internal hosts written with a trailing dot. The card client honours `allowLoopbackHttp` when the top-level card or
  catalog URL is loopback.
- A slow reader of a live `subscriptions/listen` stream is disconnected once the server holds `maxSseBufferedBytes`
  (default 4 MiB, never less than one message of `maxMessageSizeBytes`) or `maxSseBufferedMessages` (1024; zero sets
  no event limit) unread for it, and its subscription ends, instead of growing server memory. The notifications a
  stateless request emits while it is handled are held under the same limits. A live stream also ends at
  `maxSseStreamDuration`. The client stops reading while it holds `maxSseBufferedBytes` unread, so TCP flow control
  slows the server down.
- Subscriptions are keyed by the request's stream and record their owner: `notifications/cancelled` cancels only the
  caller's own subscription, and on a shared stateless HTTP server an anonymous caller's cancellation is ignored
  (closing the stream cancels). On Streamable HTTP `ClientSubscription::cancel()` closes the listen stream and sends
  no `notifications/cancelled`. The server ends the subscription and frees the stream as soon as the client goes away
  or the runtime ends the stream at `maxSseStreamDuration`, not at the next delivery.
- `HttpClientOptions::requestTimeout` also bounds a streamed request (`ServerRequest::streamResponse`) until its
  response header arrives, and the whole read of a plain response. A `connectTimeout` or `requestTimeout` too large
  for the clock means no deadline instead of one already passed.
- On `2026-07-28`, `Server::sendRequest()` answers `-32600` (servers send no requests in that revision; use
  `InputRequiredResult` input requests), and a response stream carries only notifications while its request is
  handled.
- A tasks declaration counts only with a settings object and a known `revision`, as for other extensions (`true` or
  `{"revision": "9"}` declares nothing). `Mcp-Name` is required only when the request carries the mapped `params`
  member; a header that is sent must still match. A `2026-07-28` notification no longer falls back to the extensions
  negotiated by a legacy `initialize`.
- `waitForTask()` waits at most `TaskWaitOptions::maxPollInterval` (1 minute) between polls, whatever `pollIntervalMs`
  the server sends, and polls once more at its `timeout`.
- An authorization failure on a `2026-07-28` request is reported as such: HTTP 401 and 403 reach the caller as
  `transport::http::HttpStatusError` (status code and `WWW-Authenticate` values), and an exception thrown by an
  `AccessTokenProvider` reaches the caller with its own type. `Client::start()` can therefore throw when its
  `server/discover` probe is refused. Before, these failures made the client fall back to the `initialize` handshake
  and surfaced as `-32603`.
- Extension declarations made with `Client::declareExtension()` survive a later `setInitializeConfiguration()`; use
  `withdrawExtension()` to remove one.
- A client that is destroyed while a task-augmented `elicitation/create` is being handled now waits for that
  handler, as it does for all other in-flight work. Before, the handler's worker kept the client alive and its
  destruction finished later on a background thread, which could still be running when the process exited.
- `Client::listen()` and `Client::listenTasks()` no longer start detached threads or occupy the client's bounded
  request worker pool: non-blocking transports use completion-driven stream tracking and streaming sends run on
  dedicated joined subscription workers, so opening many concurrent streams no longer starves other requests. Stopping
  or destroying `Client` cancels open subscriptions, stops the transport, and aborts in-flight requests before joining
  workers, so teardown returns promptly across Streamable HTTP, subprocess stdio, and in-process transports. A
  `listen()` on a stopped client fails at once with "client is stopping".
- OAuth token requests now unconditionally refuse cross-origin redirects regardless of
  `OAuthHttpSecurityPolicy::requireSameOriginRedirects`. OAuth token endpoints (including redirect hops) and dynamic
  client registration (`resolveClientRegistration`, with a 30 s default `requestTimeout` and 1 MiB body limit in the
  built-in executor) now block private and local addresses by default; authorization servers on private networks
  require setting `OAuthHttpSecurityPolicy::allowPrivateAndLocalAddresses = true` (while `allowLoopbackHttp` continues
  to exempt loopback hosts). Outbound SSRF filtering across discovery, JWKS, Server Cards, token endpoints, and dynamic
  registration also blocks IPv6 transition, special-purpose, site-local, and scoped ranges (`::/96`, `::ffff:0:0:0/96`,
  NAT64 `64:ff9b::/96` and `64:ff9b:1::/48`, `100::/64`, `100:0:0:1::/64`, `2001::/23`, `2002::/16`, `3fff::/20`,
  `5f00::/16`, `fec0::/10`, ISATAP with private IPv4), IPv4 `192.88.99.0/24`, trailing-dot `localhost.`/`*.localhost.`
  names, and IPv6 zone IDs. Built-in HTTP clients resolve DNS once per hop at connect time and connect to any allowed
  address of a dual-homed host (refusing hosts with no allowed addresses); custom fetchers retain strict pre-flight DNS
  checks.
- `HttpServerRuntime` now enforces `limits.maxMessageSizeBytes` on incoming plain and TLS request bodies (returning
  HTTP `413 Payload Too Large` and closing the connection; raise `limits.maxMessageSizeBytes` if clients send bodies
  above 1 MiB) and enforces a fixed 64 KiB request header limit (returning HTTP `431 Request Header Fields Too Large`).
  Streamable HTTP request validation now rejects duplicate `MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`, and
  `Mcp-Param-*` headers as well as comma-joined `MCP-Protocol-Version` or `Mcp-Method` values with HTTP `400` and
  JSON-RPC `-32020` (`HeaderMismatch`) on `2026-07-28` requests, and rejects duplicate `MCP-Protocol-Version` headers
  with HTTP `400` on legacy requests and in `validateServerRequest()`.
- `Server::stop()` and `~Server()` now close open subscriptions, abort in-flight outbound requests, cancel in-flight
  legacy and modern tasks, and join all task workers before returning (avoiding deadlock if called from inside a
  worker, and reporting cancellation or teardown exceptions through the error reporter without skipping joins). A tool
  task handler that ignores cancellation and blocks indefinitely in user code will block `Server::stop()` and
  `~Server()` indefinitely; handlers should check `ToolTaskContext::isCancelled()` / `waitForCancellation()` or
  register `onCancel()`. `StreamableHttpServerRunner` offloads per-session `Server::stop()` calls triggered by HTTP
  `DELETE`, 404 cleanup, or idle/LRU eviction onto a background pool so unrelated sessions are not stalled.
- `InMemoryTaskStore` now requires exact `authContext` equality (`storedTask.authContext == callerAuthContext`):
  anonymous (`std::nullopt`) tasks are no longer visible to authenticated callers, and authenticated tasks remain
  invisible to anonymous callers; anonymous-to-anonymous access (such as stdio) still works.
- URL-mode elicitation now restricts target URLs to absolute `http://` and `https://` URLs without userinfo,
  whitespace, or control characters (rejecting `javascript:`, `file:`, `data:`, `ftp:`, and relative URLs) across both
  direct `elicitation/create` requests and `2026-07-28` MRTR/task `inputRequests`. `Client` MRTR and task
  `inputRequests` now enforce declared client capabilities (`elicitation.form`, `elicitation.url`, `sampling`,
  `sampling.tools`, `roots`), form-mode `requestedSchema` and `content` validation, and sampling request/result
  validation before invoking user callbacks or sending `tasks/update`. Form-mode elicitation now accepts untitled and
  titled multi-select enum schemas (`type: "array"` with `items.enum` or `items.anyOf[{const, title}]`), `string[]`
  answers, and finite fractional numbers (`NumberSchema`), while refusing `$ref`/`$defs`/unsupported-keyword or
  uncompilable schemas before running handlers (returning `-32602` on direct requests and declining the round on
  MRTR/task flows).
- Live Streamable HTTP SSE streams now discard unterminated trailing bytes at stream EOF per the WHATWG Server-Sent
  Events specification instead of failing with a JSON parse error (`sse::parseEvents()` keeps EOF flush for whole-body
  compatibility). Cancelling a Streamable HTTP request (`closeRequestStream()`) or stopping
  `StreamableHttpClientTransport` / `HttpClientRuntime` now aborts in-flight exchanges immediately even before response
  headers arrive; `closeRequestStream()` remembers a bounded set of modern request IDs cancelled before `send()`
  starts (cleared on `closeLiveStreams()` and `stop()`), and late cancellations after completion no longer abort a
  subsequent request reusing that ID.
- `jwt::verificationFailureName()` now returns the full set of stable `snake_case` failure names even when built with
  `MCP_SDK_ENABLE_AUTH=OFF`.

### Fixed

- Stateless request ids: a `2026-07-28` request that reused the JSON-RPC id of an earlier, finished request was
  refused with `-32600` (HTTP 400), because the router remembered every id and counted all stateless requests as
  one sender. An id is now refused only while an earlier request with that id is still in flight, and each stateless
  HTTP request is its own sender. `initialize`-based sessions still refuse any reused id.
- Stream routing: stateless HTTP requests had no `streamId`, so notifications a handler sent while answering a request
  never reached that request's response. They are now written to the response as SSE, ahead of the result.
- Modern task methods: `tasks/get`, `tasks/update` and `tasks/cancel` from `2026-07-28` peers were rejected at parse
  time (the pinned core schema has no task types; over HTTP the request got 400). Task messages and results are now
  validated against the vendored ext-tasks schema, which is embedded in the library.
- Schema refresh: the pinned `2026-07-28` core schema is refreshed to upstream `d1671b88` (three `description`
  strings changed, no validation keyword), and the digest the validator reports matches the embedded bytes.
- Stateless Streamable HTTP streams are freed once their response is built; they used to accumulate for the life of
  the server.
- Tools with a static task policy (`execution.taskSupport`) validate their arguments before a task is created.
- A completed task's inlined `CallToolResult` carries `resultType: "complete"`, which `2026-07-28` requires; the
  ext-tasks client rejected such tasks.
- A `2026-07-28` request that fails schema validation is answered with its own id when the id is readable, instead of
  `null`. Legacy requests keep `null`.
- MCP Apps tools that answer `runAsTask()` create a task or run inline instead of returning an error result.
- JWKS cache: a hung or failing retrieval, a refresh executor that drops its task, or a throwing clock no longer
  blocks later lookups; the outage rule applies instead.
- `jose::verifyJwsCompact()` refuses a header with duplicate members, comments or invalid UTF-8.
- JWT timestamp clamping and JWKS cache: fixed floating-point-to-integer overflow when converting far-future or
  far-past RFC 7519 `NumericDate` values (`exp`, `nbf`, `iat`), clamping out-of-range timestamps to
  `std::chrono::system_clock::time_point` limits; fixed a `JwksCache` race with `refreshExecutor` where a lookup whose
  background fetch completed before relocking could wait for a subsequent fetch, and fixed overflow on very large
  `refreshInterval`, `maximumAge`, `minimumFetchInterval`, and `fetchTimeout` durations.
- Token provider concurrency and lifetime clamping: `CachingAccessTokenProvider`, `OAuthClientCredentialsProvider`, and
  `EnterpriseManagedAuthorizationProvider` now coalesce concurrent token acquisitions and `401` discoveries without
  holding locks across HTTP I/O or callbacks; `rebind()` wakes waiting callers immediately; concurrent waiters on a
  failed acquisition or discovery receive independent exception instances; oversized or non-positive token, assertion,
  and ID-JAG lifetimes clamp safely instead of overflowing.
- URL parsing now terminates paths and queries at `#`, preventing fragment text after `?` from leaking into request
  targets.
- Live Streamable HTTP SSE parsing: fixed streams failing when an initial event spans the HTTP header read and
  subsequent stream reads; SSE parsing now discards `:` keep-alive comments without counting them toward
  `maxMessageSizeBytes`, strips an optional leading UTF-8 BOM across chunk boundaries, supports CR/LF/CRLF line
  endings, ignores `id:` fields containing NUL, ignores invalid `retry:` values without clearing earlier delays,
  preserves `Last-Event-ID`/`retry`/`responseStreamOpen`, and resumes pre-`2026-07-28` streams on clean EOF before the
  final response.
- HTTP server SSE and TLS teardown: live SSE responses now track per-write `connectionIoTimeout` deadlines
  independently of disconnect-watch reads; TLS error-drain teardown stops immediately on cancellation or TLS shutdown
  timeout; `SseStreamChannel` invokes availability callbacks outside its mutex, serializes concurrent writers with
  wake-up coalescing, prevents replacement callback overlap, and releases its stored callback once closed or finished.
- `StdioServerRunner` now serializes all stdout writes (responses, outbound notifications, subscription fan-out, and
  error responses) through one closed-on-exit output channel.
- `StreamableHttpServerRunner` and `SubscriptionRegistry` now buffer notifications emitted between
  `subscriptions/listen` acknowledgment queuing and activation in FIFO order (capped at 4096 messages per subscription;
  overflowing terminates the subscription with a JSON-RPC internal error and closes the HTTP SSE stream), and
  `SubscriptionRegistry::close()` waits for any in-progress drain so no buffered notification follows the final
  response.
- `TaskReceiver` status notifications now track monotonic per-task store revisions (with full-field fingerprint and
  sticky-terminal fallback for custom stores leaving `revision == 0`), delivering sub-second metadata updates (`ttl`,
  `pollInterval`, `statusMessage`, `inputRequests`) without delivering stale states after newer ones.
- `SimpleServer::build()` now infers `tools`, `resources`, `prompts`, and `tasks` capabilities from registrations added
  inside `SimpleServer::configure()` hooks as well as direct builder calls.
- Disk-backed `SkillCatalog` walks, reads, and re-hashing are hardened against symlink/reparse-point TOCTOU escapes
  (POSIX pinned root fd with `openat(..., O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)`, clearing `O_NONBLOCK` after `S_ISREG`;
  Windows absolute roots and non-delete-shared pinned directory handles with final-path verification), FIFO hangs, and
  unbounded reads past a file's registered size.
- `ServerCardClient` `304 Not Modified` revalidation now evicts entries when stored or revalidation `Cache-Control`
  headers contain `no-store`, combines multiple `Cache-Control` headers, updates `max-age`/`no-cache` per RFC 9111
  §4.3.4, refuses mismatched `ETag`s by refetching unconditionally, prevents an in-flight `304` from resurrecting a
  concurrently evicted entry or overwriting a newer `200`, and deducts `Age` and request delay when computing
  freshness.
- Client caching, startup probe, and paginated tool schemas: `listTools()`, `listResources()`, `readResource()`,
  `listResourceTemplates()`, and `listPrompts()` now store private responses under the authorization context that
  actually obtained the response (including after mid-call HTTP 401 token binding or rotation); concurrent initial
  requests on a stateless-configured client now wait for a single `server/discover` probe; paginated `listTools()`
  calls now retain `x-mcp-header` tool input schemas across continuation pages while still clearing disappeared tools
  on a fresh first-page listing.

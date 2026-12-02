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
- **MCP Apps** (`io.modelcontextprotocol/ui`, stable revision `2026-01-26`): `enableApps()` (for capabilities, a
  `SimpleServer` or a created `Server`), `registerUiResource()`, `linkTool()`, `registerAppTool()` (also for tools
  that answer `runAsTask()`), a start-time check that every linked UI resource is readable (`validateToolUiLinks()`,
  `requireReadableUiLinks()`), and `clientSupportsApps()` on the server; `declareAppsSupport()`,
  `serverSupportsApps()` and `resolveToolUiResourceUri()` on the client. `ResourceDefinition::listed` keeps a resource
  out of `resources/list`.
- **Skills** (`io.modelcontextprotocol/skills`, beta): `SkillCatalog` (from a directory, from memory or generated),
  `SkillsServer` (`skills/list`, `skills/get`, `resources/read`, optional `resources/directory/read`, also on
  `initialize`-based sessions) and `SkillsClient`, which verifies size, SHA-256 digest and frontmatter before it hands
  out a file, never prefetches, and reports rejected listing entries in `SkillListPage::problems`
  (`SkillEntryProblem`). `SkillCatalogOptions::maxMessageSizeBytes` and `kRequiredMaxMessageSizeBytes` (24 MiB) size
  the transports for skills of up to 16 MiB; `SkillMarkdown::parseRemote()` reads a server's `SKILL.md`. New build
  option `MCP_SDK_ENABLE_SKILLS` (Conan `with_skills`), on by default.
- **Server Cards** (`io.modelcontextprotocol/server-card`, beta): `ServerCardBuilder`, `ServerCardPublisher` (card at
  `<endpoint>/server-card` with CORS, `Cache-Control`, strong `ETag` and `304`; optional AI Catalog; refuses cards that
  contradict `server/discover` or disclose credentials or internal addresses) and `ServerCardClient` (fetch, cache of
  at most `maxCachedCards` cards, revalidate, catalog discovery that fetches at most `maxCatalogEntryFetches` entries
  and returns the rest as `UnresolvedCatalogEntry` for `fetchCatalogEntry()`, trusted `extensionsInfo` only from the
  remote's HTTPS origin).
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
  (`mcp::auth::jose`, with a `JwsSigner` interface for HSM or KMS keys), `AccessTokenProvider` and
  `CachingAccessTokenProvider` plugged into the HTTP client (`accessTokenProvider`), new authorization server metadata
  fields (`token_endpoint_auth_methods_supported`, `token_endpoint_auth_signing_alg_values_supported`,
  `grant_types_supported`, `authorization_grant_profiles_supported`, `jwks_uri`; `authorization_endpoint` is optional),
  and the default-off `allowLoopbackHttp` opt-in on `DiscoverySecurityPolicy` and `OAuthHttpSecurityPolicy`.
- **Built-in JWT access-token verifier** (`mcp::auth::jwt::AccessTokenVerifier`, an `OAuthTokenVerifier`) with a
  `JwksCache` (refresh, fetch throttle, bounded use of cached keys while the JWKS endpoint is unreachable) and an
  optional RFC 9068 profile. `JwksCacheOptions::fetchTimeout` (default 10 s) bounds every key retrieval and every wait
  for one; the optional `JwksCacheOptions::refreshExecutor` runs retrievals off the request path. Opt-in; application
  verifiers keep working unchanged.
- **Limits and deadlines**: `RuntimeLimits::maxSseBufferedBytes` (default 4 MiB) caps what one live SSE stream holds
  for a slow reader, on the server and on the client. `HttpClientOptions::connectTimeout` (default 30 s),
  `requestTimeout` (default zero, no deadline) and `maxResponseBodyBytes` (zero keeps 8 MiB).
  `DiscoverySecurityPolicy::requestTimeout` (default 30 s), passed to a custom fetcher as
  `DiscoveryHttpRequest::timeout` together with `DiscoveryHttpRequest::maxResponseBytes`, and a `maxResponseBytes`
  parameter on `fetchDiscoveryResource()`. Defaults are listed in [docs/security.md](docs/security.md).
- `Server::validateStart()` runs a server's start validators without starting it, including those registered for the
  extensions it advertises with `Server::setExtensionStartValidator()`.
- Lower-level transport and server APIs: `StreamableHttpServer::streamCount()` and `setStreamClosedHandler()`,
  `StreamableHttpServerRunner::streamCount()`, `Transport::closeRequestStream()` and
  `StreamableHttpClient::closeRequestStream()`, `SseStreamChannel(maxBufferedBytes, maxBufferedWrites)` and
  `bufferedBytes()`, and `SubscriptionScope`, with which `SubscriptionRegistry` keys a subscription by stream and
  records its owner (optional `stream` arguments, `cancelOwned()`, `cancelStream()`).
- Build options `MCP_SDK_CONFORMANCE_TESTS` (official conformance suite lane) and `MCP_SDK_TS_INTEROP_TESTS`
  (TypeScript SDK interop lane), both off by default.
- Build option `MCP_SDK_SANITIZER` (`address` for AddressSanitizer with UndefinedBehaviorSanitizer, `thread` for
  ThreadSanitizer), off by default.
- Examples `tasks_extension`, `apps_extension`, `skills_extension`, `server_card`, `oauth_client_credentials`,
  `enterprise_managed_authorization` and `jwt_resource_server`; documentation in `docs/extensions.md`.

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
  `token_endpoint_auth_signing_alg_values_supported`; a server that omits the list is refused for that method.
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
  of `linkTool(definition, link)`) and installs the start-time link check there. `apps::enableApps(capabilities)`
  registers the check for every server that advertises Apps, so a server that writes `_meta.ui` itself and uses only
  core `registerTool()` is checked too. The check also covers the deprecated flat `ui/resourceUri` key, and its error
  messages name the tool and the key.
- `OAuthClientCredentialsProvider` and `EnterpriseManagedAuthorizationProvider` refuse a client secret without
  `client.issuer` at construction (`OAuthClientError`, `kInvalidInput`, nothing sent). Set the issuer the secret is
  registered with, or set `bindCredentialsOnFirstDiscovery`. Clients with an assertion signer still bind to the first
  authorization server discovery selects.
- `AccessTokenProvider::authorizationContext()` is a new pure virtual function, so custom provider classes must
  implement it. The client scopes private cached results by it, so a result fetched with one token is never served for
  another (the scope used to follow only the static bearer token). While a provider is set, a static `bearerToken` on
  the same options is no longer sent.
- HTTP client connects, the MCP transport's included, give up after 30 s (`HttpClientOptions::connectTimeout`; zero
  waits as before). The built-in discovery fetcher gives up after 30 s and throws `AuthorizationDiscoveryError`
  (`kNetworkFailure`) instead of raw Boost errors; the providers' built-in token executor gives up after 30 s and stops
  reading a response at 1 MiB.
- The loopback-HTTP opt-ins of the authorization providers and of `discoverAuthorizationMetadata()` are ignored unless
  the MCP endpoint is itself a loopback host. The JWKS cache accepts plain `http` only for a loopback host with
  `allowLoopbackHttp`; `requireHttps = false` no longer admits it. The JWKS size limit applies while the body is read.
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
- Skills: paths containing `:`, `\`, NUL or invalid UTF-8 are answered as unknown resources and never reach a dynamic
  skill's `readFile` or `listDirectory`. `SkillsClient` accepts the YAML core-schema tags (`!!str`, `!!int` and so on)
  in a server's `SKILL.md`.
- Server Cards: a catalog discovery fetches at most 16 `url` entries by default (`maxCatalogEntryFetches`); the rest
  come back in `CatalogDiscoveryResult::unresolved`. The card cache holds at most 64 cards (`maxCachedCards`). Header
  names must be RFC 9110 tokens and `resolveRemote()` refuses hop-by-hop and framing headers. The publisher also
  refuses literal values or defaults of the variables a credential header refers to, credential queries in URLs that
  start with a template or have a templated port, and internal hosts written with a trailing dot. The card client
  honours `allowLoopbackHttp`.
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
- `Client::listen()` no longer starts a detached thread for each subscription. The end of a stream is now recorded by
  the client's own worker, which the destructor waits for: that thread could outlive the client, and could be the
  one that destroyed it. A `listen()` on a stopped client fails at once with "client is stopping".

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

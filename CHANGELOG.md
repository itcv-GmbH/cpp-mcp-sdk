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
  `requestTaskCancellation()`, `waitForTask()` (polls at `pollIntervalMs` and answers input requests), `listenTasks()`,
  a persistable `TaskHandle`, and `MissingRequiredCapabilityError` for `-32021`.
- **MCP Apps** (`io.modelcontextprotocol/ui`, stable revision `2026-01-26`): `enableApps()`, `registerUiResource()`,
  `linkTool()`, `registerAppTool()`, start-time check that every linked UI resource is readable, and
  `clientSupportsApps()` on the server; `declareAppsSupport()`, `serverSupportsApps()` and
  `resolveToolUiResourceUri()` on the client. `ResourceDefinition::listed` keeps a resource out of `resources/list`.
- **Skills** (`io.modelcontextprotocol/skills`, beta): `SkillCatalog` (from a directory, from memory or generated),
  `SkillsServer` (`skills/list`, `skills/get`, `resources/read`, optional `resources/directory/read`, also on
  `initialize`-based sessions) and `SkillsClient`, which verifies size, SHA-256 digest and frontmatter before it hands
  out a file and never prefetches. New build option `MCP_SDK_ENABLE_SKILLS` (Conan `with_skills`), on by default.
- **Server Cards** (`io.modelcontextprotocol/server-card`, beta): `ServerCardBuilder`, `ServerCardPublisher` (card at
  `<endpoint>/server-card` with CORS, `Cache-Control`, strong `ETag` and `304`; optional AI Catalog; refuses cards that
  contradict `server/discover` or disclose credentials or internal addresses) and `ServerCardClient` (fetch, cache,
  revalidate, catalog discovery, trusted `extensionsInfo` only from the remote's HTTPS origin).
- **OAuth Client Credentials** (`io.modelcontextprotocol/oauth-client-credentials`): `OAuthClientCredentialsProvider`
  with `client_secret_basic`, `client_secret_post` or `private_key_jwt`, `connectOAuthClientCredentials()`, and the
  declare/advertise helpers.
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
  optional RFC 9068 profile. Opt-in; application verifiers keep working unchanged.
- Build options `MCP_SDK_CONFORMANCE_TESTS` (official conformance suite lane) and `MCP_SDK_TS_INTEROP_TESTS`
  (TypeScript SDK interop lane), both off by default.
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

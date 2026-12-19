# MCP C++ SDK API Overview

This document defines the initial public API surface and module boundaries for the SDK.

## Module Boundaries

- JSON-RPC core:
  - `include/mcp/jsonrpc/all.hpp` (umbrella over `message.hpp`, `request.hpp`, `notification.hpp`, `response.hpp`, etc.) contains message-level types for requests, notifications, and responses.
  - `include/mcp/jsonrpc/router.hpp` contains method-based handler registration and dispatch contracts.
- Lifecycle session:
  - `include/mcp/lifecycle/session.hpp` contains `mcp::lifecycle::Session` (aliased as `mcp::Session` in `include/mcp/session.hpp`), lifecycle state, outbound lifecycle enforcement, and transport attachment.
- Schema validation:
  - `include/mcp/schema/validator.hpp` contains pinned MCP schema loading and validation APIs for method messages and tool schemas.
- Transports:
  - `include/mcp/transport/transport.hpp` defines the base transport contract (`attach`, `start`, `stop`, `send`).
  - `include/mcp/transport/stdio_transport.hpp` defines stdio transport options and type.
  - `include/mcp/transport/streamable_http_client_transport.hpp` defines the Streamable HTTP client transport factory (`makeStreamableHttpClientTransport`) and includes client options.
  - `include/mcp/transport/http/request_cancellation.hpp` defines `mcp::transport::http::RequestCancellation` (`ServerRequest::cancellation`, with `waitFor()` for interruptible waits, single-run hook consumption that destroys hook state before unblocking `clearHook()`, and reentrant-safe `clearHook()`), and `HttpClientRuntime::cancelInFlight()` cancels in-flight HTTP exchanges before or after response headers arrive.
  - `include/mcp/transport/http/http_client_address_blocked_error.hpp` (also exported from `include/mcp/transport/all.hpp`) defines `HttpClientAddressBlockedError`, thrown when `HttpClientOptions::addressFilter` rejects every resolved address.
  - `include/mcp/http/sse/event_stream_parser.hpp` defines `mcp::http::sse::EventStreamParser`, the incremental WHATWG Server-Sent Events parser shared by `parseEvents()` and live streams; `EventStreamParser(std::size_t maxMessageSizeBytes)` enforces a byte limit on each single line and on the combined `id` + `event` + `data` size of each event, discards data-less `event:` blocks, and treats empty `id:` fields as clearing `Last-Event-ID`.
- Role facades:
  - `include/mcp/server.hpp` defines `mcp::Server` as a server-facing facade over a shared session; `include/mcp/server/simple_server.hpp` defines `mcp::server::SimpleServer`, a registration-first server builder.
  - `include/mcp/client.hpp` defines `mcp::Client` as a client-facing facade over a shared session. `Client::stop()` stops the transport and the session, ends every subscription, answers every pending request with an error and returns once the handlers and callbacks that were running have returned, so nothing calls into the client afterwards. It may be called on any thread, also from a request handler, a notification handler, the handler of a `listen()` stream, a `sendRequestAsync` response callback and the work of a task-augmented request; called there, it does not wait for the call it was made from. `Client::stop(timeout)` gives up waiting after `timeout` and returns `false` when a call into the application was still running; a later `stop()` or the destructor waits for it. Dropping the last `std::shared_ptr<Client>` stops the client on that thread, also inside one of those calls; what the client holds is destroyed once that call has returned. Request handlers run side by side unless `SessionOptions::handlerConcurrency` is `jsonrpc::HandlerConcurrency::kSerial`.
  - `include/mcp/session.hpp` defines `mcp::Session` for lifecycle session management.
- Auth:
  - `include/mcp/auth/all.hpp` is the umbrella header for all auth types including async auth providers, verifiers, OAuth server/client types, protected resource metadata, the token endpoint client, the token providers and the authorization extension helpers. It includes `include/mcp/auth/jose/all.hpp` and, through the extension helpers, `include/mcp/client/client.hpp`; the JWT verifier has its own umbrella header (below).
  - `include/mcp/auth/oauth_token_endpoint.hpp` is the token endpoint client: `requestToken()` sends a form-encoded token request (any grant type, `resource` always included) with client authentication (`client_secret_basic`, `client_secret_post`, `private_key_jwt`, chosen from the server metadata) and parses the RFC 6749 success and error responses.
  - `include/mcp/auth/access_token_provider.hpp` defines `AccessTokenProvider`, the token source of the HTTP client transport (`HttpClientOptions::accessTokenProvider`, `StreamableHttpClientOptions::accessTokenProvider`): the transport asks it for a token before each request and reports a `401` through `handleUnauthorized()`. Implementations also provide `authorizationContext()`, an opaque key that changes with the token and scopes the client's private result cache, and may override `accessTokenWithContext()` (`TokenWithContext`) to return the token and authorization context atomically; for custom providers that do not override `accessTokenWithContext()`, the client fails closed and skips private-cache storage if a concurrent `401` rotation overlaps the read. `CachingAccessTokenProvider` caches a token, refreshes it before expiry and is bound to one issuer.
  - `OAuthClientCredentialsProvider` and `EnterpriseManagedAuthorizationProvider` implement it for the two authorization extensions; `include/mcp/auth/authorization_extensions.hpp` connects a client with one of them and declares or advertises the extension.
  - `include/mcp/auth/jose/all.hpp` holds the JWS primitives (RS256, ES256): compact parse, sign and verify, JWK and PEM key import, and the `JwsSigner` interface (`PemJwsSigner`, or an HSM/KMS-backed implementation).
  - `include/mcp/auth/jwt/all.hpp` holds the built-in JWT access-token verifier (`AccessTokenVerifier`, an `OAuthTokenVerifier` and `OAuthAsyncTokenVerifier`) and its `JwksCache` (`JwksCacheOptions::fetchTimeout` bounds each key retrieval; `resolveAsync()` looks keys up without waiting; an optional `refreshExecutor` chooses where retrievals run).
  - Deadlines of the HTTP clients: `HttpClientOptions::connectTimeout` (30 s), `requestTimeout` (none by default) and `maxResponseBodyBytes` (8 MiB when zero); `DiscoverySecurityPolicy::requestTimeout` (30 s) for discovery and Server Card fetches; `OAuthResourceAuthorizationOptions::tokenRequestTimeout` (30 s) for the providers' token requests; `ResolveClientRegistrationRequest::requestTimeout` (30 s) and `securityPolicy` (`OAuthHttpSecurityPolicy`) for dynamic client registration. Defaults are listed in [security.md](security.md).
  - With `MCP_SDK_ENABLE_AUTH=OFF` these headers stay available: constructors and token-endpoint, JOSE, and JWT key/parsing operations throw `OAuthClientError` (`kSecurityPolicyViolation`), while `jwt::verificationFailureName()` stays `noexcept` and returns the full `snake_case` names (and `KeySet::size()`/`empty()` and `AccessTokenVerifier::verify()`/`verifyToken()` do not throw).
- Core constants and protocol errors:
  - `include/mcp/sdk/version.hpp` defines protocol and SDK version constants and negotiated-version accessors.
  - `include/mcp/sdk/errors.hpp` defines structured JSON-RPC error data (`code`, `message`, `data`).
- Server runners (high-level transport orchestration):
  - `include/mcp/server/all.hpp` provides access to all server and runner types via convenience includes.
  - `include/mcp/server/server_factory.hpp` defines `mcp::server::ServerFactory` (`std::function<std::shared_ptr<Server>()>`), a session-agnostic factory for creating `Server` instances.
  - `include/mcp/server/stdio_runner.hpp` defines `mcp::server::StdioServerRunner` for STDIO transport.
  - `include/mcp/server/streamable_http_runner.hpp` defines `mcp::server::StreamableHttpServerRunner` for Streamable HTTP.
  - `include/mcp/server/combined_runner.hpp` defines `mcp::server::CombinedServerRunner` for multi-transport servers.
- Extensions (every extension is off until the application enables it; see [extensions.md](extensions.md)):
  - `include/mcp/ext/all.hpp` is the extension framework: `ExtensionRegistry` and `ExtensionDescriptor` (methods, `Mcp-Name` sources and `resultType` values bound to an extension id), `clientDeclaresExtension()`/`clientExtensionSettings()` for handlers, and `makeMissingExtensionError()` (`-32021`). `ExtensionRegistry` starts with the built-in `io.modelcontextprotocol/ui` descriptor (`knownRevisions = {"2026-01-26"}`) without enabling Apps. It does not include the extension modules below.
  - `include/mcp/ext/apps/all.hpp`: MCP Apps (`kStableRevision`, `isValidCspDomain`, `enableApps` for capabilities, `SimpleServer` or `Server`, `registerUiResource`, `linkTool(Server&, ToolDefinition&, const ToolUiLink&)`, `registerAppTool`, `validateToolUiLinks`, `requireReadableUiLinks`, `clientSupportsApps`; client `declareAppsSupport`, `resolveToolUiResourceUri`).
  - `include/mcp/ext/skills/all.hpp`: Skills (`SkillCatalog`, `SkillCatalogOptions`, `SkillsServer`, `SkillsClient`, `SkillsClientOptions`; listings report rejected entries in `SkillListPage::problems`; `kRequiredMaxMessageSizeBytes` is the transport limit hosts and servers need). Present only when built with `MCP_SDK_ENABLE_SKILLS=ON`.
  - `include/mcp/ext/server_card/all.hpp`: Server Cards (`ServerCardBuilder`, `ServerCardPublisher`, `ServerCardClient`; catalog entries past `maxCatalogEntryFetches` come back as `UnresolvedCatalogEntry` for `fetchCatalogEntry()`).
  - Tasks live in the server and client modules: `CallToolResult::runAsTask()` with `ToolTaskContext` (`include/mcp/server/tool_task_context.hpp`), `TaskRecordResult::revision` / `TaskInputUpdateResult::revision` and `TaskReceiver::setErrorReporter()`, `mrtr::makeInputFetcher(InputHandlerSet, ClientCapabilityKinds, RequestContext)` (`ClientCapabilityKinds::samplingTools`), and `Client::callToolOrTask()`, `fetchTask()`, `provideTaskInput()`, `requestTaskCancellation()`, `waitForTask()` (`TaskWaitOptions`) and `listenTasks()` with `TaskHandle`.
  - Capabilities: `ServerCapabilities::setExtension()`, `ClientCapabilities::setExtension()`, `SimpleServer::extension()` and `Client::declareExtension()` opt in; `Client::serverExtensions()` reads the server's advertisement.
  - `jsonrpc::RequestContext` carries `clientExtensions` (the caller's validated declarations) and `requestMeta` (the raw request `_meta`).
- Extra HTTP routes:
  - `include/mcp/transport/http/http_route.hpp` defines `HttpRoute` (path, handler, whether it is served before authorization, `OPTIONS` headers). Routes are added with `StreamableHttpServer::addRoute()` or `StreamableHttpServerRunnerOptions::routes`; they answer `GET` and `OPTIONS` next to the MCP endpoint.

## Runner Behavior Rules

The SDK provides runners for different transport types. The following rules define session isolation and lifecycle management:

### STDIO Runner

- Creates a `Server` instance from the `ServerFactory` at the start of each `run()` call.
- Serializes all stdout writes (responses, outbound notifications, subscription fan-out, and error responses) through one output channel.
- Calls `mcp::Server::start()` before processing messages within `run()`.
- Calls `mcp::Server::stop()` when `run()` exits (including on exceptions) and closes the output channel afterwards.

### Streamable HTTP Runner

- `start()` calls the `ServerFactory` once and runs that server's start validators (`Server::validateStart()`) before it accepts connections. When a validator refuses (for example the MCP Apps check that every linked UI resource is readable), the reason goes to `transportOptions.http.errorReporter`, `start()` rethrows it, and the runner stays stopped. The validated server serves the first session, or the stateless requests, so the number of factory calls is unchanged.
- Modern `2026-07-28` stateless requests do not use `MCP-Session-Id` regardless of `requireSessionId`; one shared stateless `Server` instance serves all modern requests concurrently.
- For legacy handshake requests (`2025-11-25` and earlier), `transportOptions.http.requireSessionId` (default `false`) selects between multi-client and single-client mode:

#### requireSessionId=true (multi-client mode)

- Creates a new `Server` instance per unique MCP-Session-Id (the first session gets the server `start()` validated).
- Session creation is triggered on the first accepted "initialize" request for a newly issued MCP-Session-Id.
- Uses `RequestContext.sessionId` as the key to track per-session servers.
- **Treats missing sessionId in requests as an internal error.**
- Each per-session `Server` instance must call `mcp::Server::start()` before handling any messages.
- Each per-session `Server` instance must call `mcp::Server::stop()` before being dropped.

#### requireSessionId=false (single-client mode)

- Uses exactly one `Server` instance for all legacy requests.
- Treats `RequestContext.sessionId` as `std::nullopt` (the header is ignored).
- The server instance is created by the runner's `start()` and started (`Server::start()`) on the first accepted "initialize" request.
- Does not provide per-session isolation; all clients share the same Server instance.
- Calls `mcp::Server::stop()` when the runner is stopped or destroyed.

### Combined Runner

- Creates one `Server` instance for STDIO transport per `runStdio()` call.
- Creates one `Server` instance per HTTP session when `requireSessionId=true` (and follows `StreamableHttpServerRunner` rules for `requireSessionId=false` and `2026-07-28` stateless requests).
- Uses the same lifecycle rules as individual runners for each transport; its HTTP part goes through the Streamable HTTP runner's `start()`, so a refused start validator stops it before it serves.

### Cleanup Triggers

- **HTTP DELETE**: When an HTTP DELETE request is accepted for a session, the runner marks the session closing (later requests for it get `404`), closes its outbound path and removes its transport state (streams, queued messages, legacy buffers). Requests of the session already admitted complete. When the last of them has ended, the session leaves the registry and its `Server` is stopped asynchronously, so no thread waits for its handlers or task work; the runner's `stop()` waits for servers that are still stopping.
- **HTTP 404 / eviction**: When the transport returns HTTP 404 for a session (expired or terminated) or evicts an idle/LRU session, the runner closes the session the same way. A session with a request in flight is never evicted. `StreamableHttpServer::enqueueServerMessage()` refuses session-targeted messages for inactive or removed sessions.

### Lifecycle Requirements

- **Start**: The runner must call `mcp::Server::start()` for every `Server` instance it creates before handling any messages. `Server::start()` first runs the start validators installed with `Server::setStartValidator()` and `Server::setExtensionStartValidator()` (in name order) and throws the first refusal; `Server::validateStart()` runs them without starting.
- **Stop**: The runner must call `mcp::Server::stop()` before dropping a `Server` instance due to HTTP DELETE, HTTP 404 cleanup, eviction, runner stop, or runner destruction. `Server::stop()` and `~Server()` cancel the server's tasks, end its in-flight outbound requests with an error (`jsonrpc::Router::stopOutboundRequests()`), close open subscriptions, and wait for the handlers and task work that are running, except the call they are made from; a user handler that ignores cancellation and blocks in user code blocks `Server::stop()` and `~Server()` for as long.

## Ownership Model

- `mcp::Client` and `mcp::Server` own a `std::shared_ptr<mcp::Session>` and their own `mcp::jsonrpc::Router`.
- `mcp::Session` owns lifecycle state (`SessionState`) and negotiated protocol version/capability state.
- `mcp::Client` owns the attached `mcp::transport::Transport` (via `connectStdio`, `connectHttp`, or `attachTransport`) and starts/stops it in `Client::start()` and `Client::stop()`. `Session::attachTransport()` only stores the transport pointer used by `Session::sendNotification()`; `Session::start()` and `Session::stop()` do not start or stop the transport.

## Handler and Request Model

- Incoming request and notification handlers are registered as `method -> handler` through `mcp::jsonrpc::Router` (exposed via `Client::registerRequestHandler()`, `Client::registerNotificationHandler()`, `Server::registerRequestHandler()`, and `Server::registerNotificationHandler()`).
- Outbound requests support two completion styles on `mcp::Client`:
  - `Client::sendRequest(...)` returns `std::future<mcp::jsonrpc::Response>`.
  - `Client::sendRequestAsync(...)` accepts a callback (`mcp::lifecycle::session::ResponseCallback`).
  - `Server::sendRequest(...)` sends legacy server-initiated requests and returns `std::future<mcp::jsonrpc::Response>` (`Session::sendRequest()` and `Session::sendRequestAsync()` are compatibility wrappers that only enforce lifecycle and return a placeholder `ErrorResponse`).
- Notifications are one-way and use `Client::sendNotification(...)` or `Server::sendNotification(...)` (which delegates to `Session::sendNotification(...)` on legacy sessions).

## Threading Model

[Concurrency and Lifetime](concurrency.md) describes it in full. In short:

- Every thread that runs application code belongs to a `mcp::runtime::Runtime` (`Runtime::shared()` unless an options struct names another). Handlers, callbacks and task work run on its handler executor, never on an I/O thread and never under a lock of the SDK.
- Client threading behavior:
  - Request handlers (`RootsProvider`, `SamplingCreateMessageHandler`, `FormElicitationHandler`, `UrlElicitationHandler`, `registerRequestHandler()`) run side by side on the handler executor; `SessionOptions::handlerConcurrency = jsonrpc::HandlerConcurrency::kSerial` runs them one at a time.
  - Notification handlers (`UrlElicitationCompletionHandler`, `registerNotificationHandler()`, `listen()` handlers) and `Client::sendRequestAsync(...)` response callbacks run one at a time, in arrival order, on the handler executor.
- Server threading behavior:
  - Request handlers and task work run side by side on the handler executor of the server's runtime, on stdio as on HTTP; `ServerConfiguration::sessionOptions.handlerConcurrency = jsonrpc::HandlerConcurrency::kSerial` runs request handlers one at a time.
  - `StdioServerRunner` handles notifications on the thread inside `run()`; `StreamableHttpServerRunner` hands each notification to the handler executor after the `202`.
- HTTP server threading behavior:
  - `HttpServerOptions::workerThreadCount` (default `0`): when it is greater than zero and no runtime is given, `StreamableHttpServerRunner` creates a private runtime with that many I/O threads; `0` uses `Runtime::shared()`. A standalone `HttpServerRuntime` runs on `HttpServerOptions::runtime`.
  - A request handler set with `HttpServerRuntime::setRequestHandler()` runs on the handler executor and holds that thread until it returns. One set with `setDeferrableRequestHandler()` may return no response and hand it in later through its `HttpResumeFunction`; the connection then waits without a thread, for at most `HttpServerOptions::deferredRequestTimeout` (30 s, then `503`). `StreamableHttpServerRunner` uses this for bearer tokens that cannot be verified at once (`StreamableHttpServer::handleRequestDeferrable()`), see [security.md](security.md#resource-servers-bearer-tokens-and-challenges).
  - `StreamableHttpServerRunnerOptions::sharedCompletionPool` and `sharedTimeoutPool` are deprecated and ignored; configure `StreamableHttpServerRunnerOptions::runtime` instead.

## Server Runners

Server runners provide high-level APIs for running MCP servers over various transports with minimal boilerplate. They encapsulate the transport lifecycle and use a `ServerFactory` to create `mcp::Server` instances.

### Runner Types

| Runner | Header | Use Case |
|--------|--------|----------|
| `mcp::server::StdioServerRunner` | `include/mcp/server/stdio_runner.hpp` | CLI tools, local processes |
| `mcp::server::StreamableHttpServerRunner` | `include/mcp/server/streamable_http_runner.hpp` | HTTP clients, web integrations |
| `mcp::server::CombinedServerRunner` | `include/mcp/server/combined_runner.hpp` | Servers supporting multiple transports |

### ServerFactory Contract

All runners use a `ServerFactory` (defined in `include/mcp/server/server_factory.hpp`) to create `mcp::Server` instances:

```cpp
namespace mcp::server
{
using ServerFactory = std::function<std::shared_ptr<Server>()>;
}
```

The factory is invoked by the runner to create Server instances:
- `mcp::server::StdioServerRunner`: creates one Server instance per `run()` call.
- `mcp::server::StreamableHttpServerRunner`: creates one Server in `start()`, validates it and uses it for the first session (or all stateless requests), then one per further session (when `requireSessionId=true`).
- `mcp::server::CombinedServerRunner`: creates one Server for STDIO per `runStdio()` call and delegates HTTP Server creation to `StreamableHttpServerRunner` (one per HTTP session when `requireSessionId=true`).

### STDIO Runner

The STDIO runner provides a blocking `run()` method that reads JSON-RPC messages from stdin and serializes all stdout writes (responses, outbound notifications, subscription fan-out, and error responses) through one output channel closed after `Server::stop()` when `run()` exits. Log messages are written to stderr by default to avoid polluting the JSON-RPC protocol stream.

```cpp
#include <mcp/server.hpp>
#include <mcp/server/stdio_runner.hpp>

// Create a ServerFactory that produces configured Server instances
mcp::server::ServerFactory makeServer = [] {
  auto server = mcp::Server::create();
  server->registerTool(/* ... */);
  return server;
};

mcp::server::StdioServerRunner runner(makeServer);
runner.run();
```

Custom streams can be specified:
```cpp
runner.run(customInput, customOutput, customError);
```

Options can be configured via `mcp::server::StdioServerRunnerOptions`:
```cpp
mcp::server::StdioServerRunnerOptions options;
options.transportOptions.allowStderrLogs = true;
options.transportOptions.limits.maxMessageSizeBytes = 1024 * 1024;
mcp::server::StdioServerRunner runner(makeServer, options);
```

### Streamable HTTP Runner

The HTTP runner provides `start()`/`stop()` methods for non-blocking operation, plus `streamCount()` and `pendingSessionCount()` (forwarding `StreamableHttpServer::streamCount()` and `StreamableHttpServer::pendingSessionCount()` to inspect active stream records and sessions with queued server messages awaiting a stream). It manages an underlying `mcp::transport::http::HttpServerRuntime` and handles SSE streaming for notifications.

```cpp
#include <iostream>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

// Create a ServerFactory
mcp::server::ServerFactory makeServer = [] {
  auto server = mcp::Server::create();
  server->registerTool(/* ... */);
  return server;
};

mcp::server::StreamableHttpServerRunner runner(makeServer);
runner.start();
std::cout << "Running on port " << runner.localPort() << std::endl;
// ... handle requests ...
runner.stop();
```

For multi-client deployments, enable session IDs:
```cpp
mcp::server::StreamableHttpServerRunnerOptions options;
options.transportOptions.http.requireSessionId = true;
```

This ensures each client receives a unique session ID, enabling proper request routing and isolation. See [Runner Behavior Rules](#runner-behavior-rules) for the complete session isolation contract.

### Combined Runner

The combined runner supports running multiple transports simultaneously:

```cpp
#include <mcp/server.hpp>
#include <mcp/server/combined_runner.hpp>

mcp::server::ServerFactory makeServer = [] {
  auto server = mcp::Server::create();
  server->registerTool(/* ... */);
  return server;
};

mcp::server::CombinedServerRunnerOptions options;
options.enableStdio = true;
options.enableHttp = true;
options.httpOptions.transportOptions.http.requireSessionId = true;

mcp::server::CombinedServerRunner runner(makeServer, options);
runner.start();  // Starts HTTP in background, runs STDIO in foreground (stops HTTP on STDIO EOF)
runner.stop();   // Stops HTTP if still running
```

### Relationship to Transport Primitives

Runners wrap the lower-level transport types:
- `mcp::server::StdioServerRunner` directly handles stdio I/O without using `StdioTransport::run()`.
- `mcp::server::StreamableHttpServerRunner` owns `mcp::transport::http::HttpServerRuntime` and delegates to `mcp::transport::http::StreamableHttpServer`.
- `mcp::server::CombinedServerRunner` orchestrates multiple runners.

Applications needing direct transport access can use the transport headers directly. Runners provide convenience; transports provide flexibility.

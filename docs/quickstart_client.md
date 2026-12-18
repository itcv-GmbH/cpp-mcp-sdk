# Quickstart: MCP Client

This quickstart covers:

- stdio client setup against the stdio server example
- HTTP auth flow example with discovery + PKCE + loopback redirect receiver
- bidirectional server-initiated requests (sampling/elicitation/tasks)

## Build the client-related examples

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target \
  mcp_sdk_example_http_client_auth \
  mcp_sdk_example_bidirectional_sampling_elicitation \
  mcp_sdk_example_stdio_server
```

## Stdio client pattern

There is no standalone stdio client binary in `examples/`; the API path is `mcp::Client::connectStdio`.

Minimal pattern:

```cpp
#include <mcp/client.hpp>
#include <mcp/transport/all.hpp>

auto client = mcp::Client::create();

mcp::transport::StdioClientOptions stdioOptions;
stdioOptions.executablePath = "./build/ci/examples/stdio_server/mcp_sdk_example_stdio_server";

client->connectStdio(stdioOptions);
client->start();
static_cast<void>(client->initialize().get());
// initialize() completes the handshake and sends notifications/initialized.

const auto tools = client->listTools();
client->stop();
```

Shutdown rules for `Client::stop()` and destruction:

- `Client::stop()` stops the transport and the session, ends every subscription, answers every pending request with an error, and returns once the handlers and callbacks that were running have returned.
- `Client::stop()` may be called on any thread, also from a request handler, a notification handler, the handler of a `listen()` stream, a `sendRequestAsync` response callback and the work of a task-augmented request. Called there, it does not wait for the call it was made from.
- When several threads call `Client::stop()`, the transport is stopped once and each call returns when the client has stopped. A call made from inside a handler, callback or transport hook while another `Client::stop()` is waiting returns without waiting for the other calls into the application; the other `Client::stop()` waits for them.
- `Client::stop(timeout)` waits no longer than `timeout` for a handler, callback or transport hook of the application that is running. It returns `false` when one was still running: the client has stopped for everything else, and `Client::stop()` or the destructor waits for that call.
- Dropping the last `std::shared_ptr<Client>` stops the client on that thread, also inside one of those calls. What the client holds (handlers, the transport) is destroyed once that call has returned.

Request handlers of different requests may run at the same time. With `SessionOptions::handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial` they run one at a time, in the order the requests arrived, in one queue with the notification handlers and response callbacks; a handler that blocks then holds back everything behind it.

Protocol modes and lifecycle ordering:

- **Legacy mode (`mcp::client::ClientProtocolMode::kLegacy`, default)** uses the `initialize` handshake (protocol revisions `2025-11-25` and earlier):
  1. `initialize`
  2. `notifications/initialized`
  3. normal requests (for example `tools/list`)

  If you bypass `Client::initialize()` and send lifecycle messages manually, use:

  ```cpp
  client->sendNotification("notifications/initialized");
  ```

  before calling request methods such as `listTools()`.
- **Stateless mode (`mcp::client::ClientProtocolMode::kStateless`, `2026-07-28`)** skips `initialize` and sends protocol, capability, and identity metadata on each request. Enable it before `start()` with `client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless)` (or by setting `ClientInitializeConfiguration::protocolVersion` to `"2026-07-28"`). `Client::start()` probes the peer with `server/discover` automatically (you can also call `client->discover()` explicitly); `activeProtocolMode()` and `selectedProtocolVersion()` report the resolved mode and version. If a running peer answers as legacy, the client falls back to `kLegacy` (where the `initialize` handshake applies). Authorization failures (`401`/`403` thrown as `mcp::transport::http::HttpStatusError`, or exceptions from an `AccessTokenProvider`) propagate from `start()`, `discover()`, and requests without falling back to `kLegacy`, leaving the mode unresolved for the next probe. See [Version Policy](version_policy.md) for details.

```cpp
client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
client->connectStdio(stdioOptions);
client->start();  // Probes server/discover; falls back to kLegacy on legacy peers.
if (client->activeProtocolMode() == mcp::client::ClientProtocolMode::kLegacy)
{
  static_cast<void>(client->initialize().get());
}
const auto tools = client->listTools();
```

## HTTP auth + loopback receiver example

Run the complete local flow:

```bash
./build/ci/examples/http_client_auth/mcp_sdk_example_http_client_auth
```

What this example demonstrates (`examples/http_client_auth/main.cpp`):

- RFC9728 protected resource metadata discovery
- RFC8414 authorization server metadata discovery
- PKCE code verifier/challenge generation
- loopback redirect capture via `mcp::auth::LoopbackRedirectReceiver`
- token exchange request generation and policy-controlled execution

Expected terminal output includes lines like:

- `discovered metadata:`
- `authorization URL: ...`
- `loopback callback status: 200`
- `authorization code received: ...`
- `token response status: 200`

Important: this example is local-only and relaxes discovery and token-request policy checks:

- `requireHttps = false`
- `allowPrivateAndLocalAddresses = true`

Do not use those relaxed settings in production.

## Legacy 2024-11-05 HTTP+SSE fallback (optional)

The HTTP client can fall back to the deprecated two-endpoint transport when a server does not support modern Streamable HTTP.

- Build default: `MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK=OFF`
- Runtime default: `mcp::transport::http::HttpClientOptions::enableLegacyHttpSseFallback = std::nullopt` (inherits build default)
- Fallback trigger: initialize `POST` returns HTTP `400`, `404`, or `405`
- No fallback trigger: auth and server errors (for example `401`, `403`, `5xx`)

Opt in per client:

```cpp
mcp::transport::http::HttpClientOptions options;
options.endpointUrl = "http://127.0.0.1:8000/mcp";
options.enableLegacyHttpSseFallback = true;
options.legacyFallbackSsePath = "/events";
options.legacyFallbackPostPath = "/rpc";
```

When fallback activates, the client opens the SSE endpoint and requires an initial `endpoint` event whose URI overrides the default POST path (`/rpc`).

## Host responsibility in OAuth login

In production, the host application is responsible for opening the authorization URL in the user agent and waiting for the loopback callback. The SDK provides building blocks (`buildAuthorizationUrl`, `LoopbackRedirectReceiver`, `buildTokenExchangeHttpRequest`) but does not open a browser for you.

## Bidirectional flow sample (client handlers)

Run:

```bash
./build/ci/examples/bidirectional_sampling_elicitation/mcp_sdk_example_bidirectional_sampling_elicitation
```

This standalone example drives an `mcp::server::Server` with an `OutboundMessageSender` acting as a simulated host to demonstrate server-initiated requests and task-augmented flow:

- `sampling/createMessage` (task-augmented)
- `tasks/result`
- `elicitation/create` (form mode)

In real `mcp::Client` code, register handlers with `setSamplingCreateMessageHandler`, `setFormElicitationHandler`, `setUrlElicitationHandler`, and `setRootsProvider` (for `2026-07-28` multi-round-trip and task `inputRequests`, the default MRTR fetcher dispatches to those same registered handlers, or you can override it with `setMrtrInputFetcher`). See [`examples/http_listen_example/`](../examples/http_listen_example/) for a `Client` wiring `setRootsProvider` over Streamable HTTP and [`examples/tasks_extension/`](../examples/tasks_extension/) for a `Client` wiring `setFormElicitationHandler` for `2026-07-28` in-task input.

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

Shutdown rules for `Client::stop()` and deferred destruction:

- Calling `Client::stop()` from an application thread stops the transport, router timeout worker, subscription workers, internal pools, and session before returning.
- Calling `Client::stop()` from a `sendRequestAsync` response callback completes shutdown and defers only the callback-pool join to the next external `stop()` or `~Client()`.
- Calling `Client::stop()` from any other client- or router-owned thread (inbound request/notification handlers, `listen()` handlers, task-augmented async workers, or router timeout callbacks) throws `std::logic_error` without modifying client or transport state.
- Dropping the last `std::shared_ptr<Client>` on a client- or router-owned thread defers destruction to a reaper thread; call `mcp::Client::waitForDeferredDeletions()` from an external thread to join deferred destructions deterministically (`waitForDeferredDeletions()` throws `std::logic_error` if called from any client- or router-owned thread).

Lifecycle ordering reminder for request-based APIs:

1. `initialize`
2. `notifications/initialized`
3. normal requests (for example `tools/list`)

If you bypass `Client::initialize()` and send lifecycle messages manually, use:

```cpp
client->sendNotification("notifications/initialized");
```

before calling request methods such as `listTools()`.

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

Important: this example is local-only and relaxes discovery policy checks:

- `requireHttps = false`
- `allowPrivateAndLocalAddresses = true`

Do not use those relaxed settings in production.

## Legacy 2024-11-05 HTTP+SSE fallback (optional)

The HTTP client can fall back to the deprecated two-endpoint transport when a server does not support modern Streamable HTTP.

- Build default: `MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK=OFF`
- Runtime default: `HttpClientOptions.enableLegacyHttpSseFallback = std::nullopt` (inherits build default)
- Fallback trigger: initialize `POST` returns HTTP `400`, `404`, or `405`
- No fallback trigger: auth and server errors (for example `401`, `403`, `5xx`)

Opt in per client:

```cpp
mcp::transport::HttpClientOptions options;
options.endpointUrl = "http://127.0.0.1:8000/mcp";
options.enableLegacyHttpSseFallback = true;
options.legacyFallbackSsePath = "/events";
options.legacyFallbackPostPath = "/rpc";
```

When fallback activates, the client opens the SSE endpoint and expects an initial `endpoint` event. If present, that event can override the default POST path (`/rpc`).

## Host responsibility in OAuth login

In production, the host application is responsible for opening the authorization URL in the user agent and waiting for the loopback callback. The SDK provides building blocks (`buildAuthorizationUrl`, `LoopbackRedirectReceiver`, `buildTokenExchangeHttpRequest`) but does not open a browser for you.

## Bidirectional flow sample (client handlers)

Run:

```bash
./build/ci/examples/bidirectional_sampling_elicitation/mcp_sdk_example_bidirectional_sampling_elicitation
```

This demonstrates server-initiated requests and task-augmented flow:

- `sampling/createMessage`
- `tasks/result`
- `elicitation/create`

Use this as the reference for wiring `setSamplingCreateMessageHandler`, `setFormElicitationHandler`, `setUrlElicitationHandler`, and task-capable request handling in client code.

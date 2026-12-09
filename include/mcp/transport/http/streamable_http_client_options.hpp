#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/security/limits.hpp>
#include <mcp/transport/http/client_tls_configuration.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/shared_header_state.hpp>

namespace mcp::transport::http
{

struct StreamableHttpClientOptions
{
  std::string endpointUrl;
  std::optional<std::string> bearerToken;
  /// Source of bearer tokens, consulted before every request; when set, `bearerToken` is not
  /// used. After an HTTP 401 the provider is told and the request is retried exactly once.
  std::shared_ptr<auth::AccessTokenProvider> accessTokenProvider;
  ClientTlsConfiguration tls;
  security::RuntimeLimits limits;
  std::shared_ptr<SharedHeaderState> headerState = std::make_shared<SharedHeaderState>();
  std::optional<bool> enableLegacyHttpSseFallback;
  std::string legacyFallbackPostPath = "/rpc";
  std::string legacyFallbackSsePath = "/events";
  /// The wait before a GET that polls or resumes a response stream when the server named none
  /// (the `retry` field of an SSE event), and the pause of the GET listen loop after a failure.
  /// Zero means the default of one second; `limits.maxRetryDelayMilliseconds` caps it.
  std::uint32_t defaultRetryMilliseconds = detail::kDefaultRetryMilliseconds;
  /// Makes the wait before a GET that polls or resumes a response stream instead of the SDK:
  /// it is called with the delay in milliseconds and returns when the reconnect may go on. It
  /// keeps a thread for that long: the calling thread of a synchronous call, else one of the
  /// runtime's blocking executor.
  std::function<void(std::uint32_t)> waitBeforeReconnect;

  /// Says how long the GET listen loop of the transport pauses after its @p attempt-th failure
  /// in a row (1 for the first) before it tries again, for example for a backoff that grows.
  /// Unset: `defaultRetryMilliseconds` each time. The answer is capped by
  /// `limits.maxRetryDelayMilliseconds`, and the pause keeps no thread. It is called on the
  /// runtime's blocking executor (on Runtime::manual() inside `poll()`). The transport's
  /// stop() waits for a call that is in progress and may be made from inside it. What it
  /// throws goes to `errorReporter` and ends the loop. A StreamableHttpClient that is used
  /// without the transport has no such loop and never calls it.
  std::function<std::chrono::milliseconds(std::uint32_t attempt)> reconnectDelay;

  /// How long the transport's stop() waits for the server to answer the HTTP DELETE that ends
  /// the session. After that the DELETE is given up and stop() returns. On Runtime::manual()
  /// stop() sends no DELETE: nothing would run the exchange while stop() waits, and stop() does
  /// not poll the runtime. The session then ends when the server gives it up. The same holds
  /// for a stop() that a RequestExecutor makes under `serializeExecutorCalls`: the DELETE
  /// would need the executor that is making the call, so stop() returns after this timeout.
  std::chrono::milliseconds sessionTerminationTimeout = detail::kDefaultSessionTerminationTimeout;

  // Enable GET SSE listen behavior for server-initiated messages.
  // When enabled, the client will use HTTP GET requests to listen for server messages
  // via SSE (Server-Sent Events), as specified in MCP 2025-11-25 transport spec section
  // "Listening for Messages from the Server". If the server returns HTTP 405 (Method Not
  // Allowed) for GET requests, this is treated as a supported configuration and the client
  // will fall back to POST-based message retrieval.
  bool enableGetListen = true;

  /// When true (default), the calls of a RequestExecutor take turns: one runs at a time, and
  /// no lock of the SDK is held while it runs. A call that waits on its thread for its turn
  /// ends with the stream-termination error when its request is cancelled or the streams are
  /// closed, and one that the executor itself makes on its thread fails at once: it would
  /// wait for the call it is made in. When false, several send() and listen calls may be in
  /// the executor at once. Disable only if the executor is reentrant and does not share
  /// mutable state across invocations.
  bool serializeExecutorCalls = true;

  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;

  /// Optional provider of `Mcp-Param-{name}` headers for 2026-07-28
  /// requests (SEP-2243): when set, it is consulted for every modern POST
  /// and its returned headers are appended to the request. The provider is
  /// expected to mirror `x-mcp-header`-annotated tool arguments
  /// (see extractMcpParamHeaders) and to omit headers whose values are
  /// absent. Leave unset for legacy peers or transports without custom
  /// header support.
  std::function<HeaderList(const jsonrpc::Message &)> headerAnnotationProvider;

  /// Receives the server messages of a response stream that send() reads
  /// live (a 2026-07-28 response stream that stays open, e.g.
  /// `subscriptions/listen`): each message is passed as soon as it arrives,
  /// on the thread blocked in send(), and is not repeated in
  /// StreamableHttpSendResult::messages. Without a handler those messages are
  /// collected into StreamableHttpSendResult::messages, returned once send()
  /// returns. The transport of makeStreamableHttpClientTransport() leaves it unset and
  /// hands the messages to its inbound message handler itself.
  std::function<void(const jsonrpc::Message &)> liveMessageHandler;
};

}  // namespace mcp::transport::http
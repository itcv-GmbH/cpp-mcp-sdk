#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/http/streamable_http_listen_result.hpp>
#include <mcp/transport/http/streamable_http_send_result.hpp>

namespace mcp::transport::http
{

namespace detail
{
struct StreamableHttpClientAccess;
}  // namespace detail

/// @par Thread Safety
///
/// @par Thread-Safety Classification: Thread-safe
///
/// @par Concurrency Guarantees:
/// - Every method may be called concurrently from multiple threads.
/// - send(), openListenStream(), pollListenStream(), resumeResponseStream() and
///   terminateSession() block the calling thread until they have their result. The
///   RequestExecutor, the access token provider, `waitBeforeReconnect` and
///   `liveMessageHandler` are called on that thread.
/// - With `serializeExecutorCalls = true` (default), all RequestExecutor
///   invocations are serialized. Independent POST requests complete
///   sequentially through the executor.
/// - With `serializeExecutorCalls = false`, executor invocations may
///   overlap. The executor **must** be reentrant when this mode is used.
/// - POST response SSE streams are request-scoped and independent of the
///   GET listen stream. Use resumeResponseStream() with lastEventId from
///   StreamableHttpSendResult to continue a POST stream; never mix the two.
/// - Legacy HTTP+SSE fallback mode handles one send() at a time.
/// - Destroying the client ends what closeLiveStreams() ends.
class MCP_SDK_EXPORT StreamableHttpClient
{
public:
  using RequestExecutor = std::function<ServerResponse(const ServerRequest &)>;

  explicit StreamableHttpClient(StreamableHttpClientOptions options, RequestExecutor requestExecutor);
  ~StreamableHttpClient();

  StreamableHttpClient(const StreamableHttpClient &) = delete;
  auto operator=(const StreamableHttpClient &) -> StreamableHttpClient & = delete;
  StreamableHttpClient(StreamableHttpClient &&other) noexcept;
  auto operator=(StreamableHttpClient &&other) noexcept -> StreamableHttpClient &;

  /// Sends @p message and waits for its answer. On 2026-07-28 a `notifications/cancelled`
  /// that names a `subscriptions/listen` request of this client that is still in flight is
  /// not posted: it ends the response stream of that request, also one its response has yet
  /// to open, which is the cancellation there (see closeRequestStream()). It does not wait
  /// for the executor call of that request.
  auto send(const jsonrpc::Message &message) -> StreamableHttpSendResult;
  auto openListenStream() -> StreamableHttpListenResult;
  auto pollListenStream() -> StreamableHttpListenResult;
  [[nodiscard]] auto hasActiveListenStream() const -> bool;

  /// Resume a request-scoped POST SSE response stream via GET + Last-Event-ID.
  /// Does not touch the GET listen stream state (openListenStream/pollListenStream).
  /// @param lastEventId Event id from a prior StreamableHttpSendResult::lastEventId
  /// @param awaitedRequestId When set, stops early once a matching JSON-RPC response arrives
  auto resumeResponseStream(std::string_view lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId = std::nullopt) -> StreamableHttpSendResult;

  // Explicitly terminates the MCP session by sending HTTP DELETE.
  // Servers may return HTTP 405 if they don't support client-initiated termination.
  // Returns true if termination was successful (2xx response), false if server doesn't support it (405).
  auto terminateSession() -> bool;

  /// Closes every open response stream send() is currently reading live
  /// (SseStreamResponse::live, e.g. a 2026-07-28 `subscriptions/listen`), so
  /// those send() calls return by throwing the stream-termination error.
  /// A send() whose request was issued before this call and whose live stream
  /// arrives afterwards is closed as well.
  auto closeLiveStreams() noexcept -> void;

  /// Cancels request @p requestId on 2026-07-28, where closing its response
  /// stream is the cancellation: closes the live stream send() reads for it,
  /// or, when its response has not arrived yet, the stream that response
  /// opens. The send() then throws the stream-termination error. Returns
  /// false, closing nothing, before 2026-07-28 is negotiated (a disconnect
  /// is not a cancellation there).
  auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool;

private:
  friend struct detail::StreamableHttpClientAccess;
  struct Impl;

  explicit StreamableHttpClient(std::shared_ptr<Impl> impl) noexcept;

  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http
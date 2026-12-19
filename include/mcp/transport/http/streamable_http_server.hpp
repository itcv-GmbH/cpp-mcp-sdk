#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/http/deferrable_request_handler.hpp>
#include <mcp/transport/http/http_route.hpp>
#include <mcp/transport/http/request_kind.hpp>
#include <mcp/transport/http/request_validation_options.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/session_directory.hpp>
#include <mcp/transport/http/session_lookup_state.hpp>
#include <mcp/transport/http/session_resolution.hpp>
#include <mcp/transport/http/streamable_http_server_options.hpp>
#include <mcp/transport/http/streamable_request_result.hpp>

namespace mcp::transport::http
{

using StreamableRequestHandler = std::function<StreamableRequestResult(const jsonrpc::RequestContext &, const jsonrpc::Request &)>;
using StreamableNotificationHandler = std::function<bool(const jsonrpc::RequestContext &, const jsonrpc::Notification &)>;
using StreamableResponseHandler = std::function<bool(const jsonrpc::RequestContext &, const jsonrpc::Response &)>;

/// Hands a deferred streamable request its eventual result. The result runs
/// through the same response-construction path a synchronous result takes
/// (status mapping, session upsert, SSE streams, legacy buffering), so there is
/// no duplicate mapping. May be called from any thread; only the first call
/// counts - the stored resume's first-wins covers resume vs timeout vs cancel,
/// and a call for a request already answered, timed out or gone is ignored.
using StreamableRequestResume = std::function<void(StreamableRequestResult)>;

/// A request handler that may answer later (StreamableHttpServer::setDeferrableRequestHandler):
/// it returns std::nullopt to defer the request and hands its result to
/// @p resume when the answer is ready. Nothing blocks: the thread that called
/// the handler is free once the handler returned, and the answer is delivered
/// through the stored resume. The runner's request path installs this form, so
/// neither its session lookup nor the start of the server's handler blocks a
/// thread.
using StreamableDeferrableRequestHandler =
  std::function<std::optional<StreamableRequestResult>(const jsonrpc::RequestContext &, const jsonrpc::Request &, StreamableRequestResume)>;

/// Invoked with no transport lock held, right after a stateless POST SSE
/// stream with a handler-chosen id is created and its initial (ack) events
/// are queued. The ack is already part of the stream, so nothing can precede
/// it. It may call back into the transport.
using StreamOpenedHandler = std::function<void(const std::string &streamId)>;

/// Invoked outside the transport lock when the reader of a live stream
/// (SseStreamResponse::live) closed it before the transport ended it:
/// the client went away, or the HTTP runtime ended the response at
/// `limits.maxSseStreamDuration`. On Streamable HTTP that is the request's
/// cancellation (streamable-http.md "Cancellation"). The transport has
/// already freed the stream. Also invoked for a stream with a handler-chosen
/// id that could not be opened (its initial events exceed the message size
/// limit), so whoever tracks the id can release it.
using StreamClosedHandler = std::function<void(const std::string &streamId)>;

/**
 * @brief The Streamable HTTP transport of a server: request validation, sessions and streams.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * Every public method may be called from any thread, also concurrently: the transport keeps
 * its state behind one internal lock that it holds only around its own bookkeeping. The
 * request, notification and response handlers, the stream callbacks, the scopes resolver and
 * the token verifier run with that lock released and may call back into the transport.
 * Destroy the transport only once no call into it is in progress and no continuation that
 * handleRequestDeferrable() handed out can still run; a callback that releases the last
 * handle while handleRequest() runs it is the exception (see handleRequest()).
 */
class MCP_SDK_EXPORT StreamableHttpServer
{
public:
  explicit StreamableHttpServer(StreamableHttpServerOptions options = {});
  /// Ends the live tail (SseStreamResponse::live) of every open stream.
  ~StreamableHttpServer();

  StreamableHttpServer(const StreamableHttpServer &) = delete;
  auto operator=(const StreamableHttpServer &) -> StreamableHttpServer & = delete;
  StreamableHttpServer(StreamableHttpServer &&other) noexcept;
  auto operator=(StreamableHttpServer &&other) noexcept -> StreamableHttpServer &;

  auto setRequestHandler(StreamableRequestHandler handler) -> void;
  auto setNotificationHandler(StreamableNotificationHandler handler) -> void;
  auto setResponseHandler(StreamableResponseHandler handler) -> void;
  auto setStreamOpenedHandler(StreamOpenedHandler handler) -> void;
  auto setStreamClosedHandler(StreamClosedHandler handler) -> void;

  /// Installs a request handler that may defer: it returns std::nullopt to
  /// hand the request to @p resume (a StreamableRequestResume) later. Replaces
  /// a handler set with setRequestHandler(); the two forms are mutually
  /// exclusive (the deferrable form wins when both are set). Used with
  /// handleRequestDeferrable() (the stored resume) or handleRequest() (whose
  /// caller blocks until the deferred answer arrives).
  auto setDeferrableRequestHandler(StreamableDeferrableRequestHandler handler) -> void;

  /// Registers an extra `GET` route next to the MCP endpoint (see HttpRoute).
  /// Throws std::invalid_argument for an invalid, colliding or duplicate path
  /// or a null handler.
  auto addRoute(HttpRoute route) -> void;

  auto upsertSession(std::string sessionId,
                     SessionLookupState state = SessionLookupState::kActive,
                     std::optional<std::string> negotiatedProtocolVersion = std::string(kLatestProtocolVersion)) -> void;
  auto setSessionState(std::string_view sessionId, SessionLookupState state) -> bool;

  /// The state of a session, kUnknown for one the transport does not hold (never created,
  /// or removed by an accepted DELETE or removeSession()).
  [[nodiscard]] auto sessionState(std::string_view sessionId) const -> SessionLookupState;

  /// Attaches the session directory the transport admits requests through
  /// (SessionDirectory). Passing nullptr restores the built-in default: the
  /// transport admits every request and serves session state from its own
  /// table.
  auto setSessionDirectory(std::shared_ptr<SessionDirectory> directory) -> void;

  /// Handles one HTTP request and returns its response. With authorization configured this
  /// waits on the calling thread for the token verifier. The server's last handle may be
  /// released inside a callback the call runs (the scopes resolver, the token verifier, a
  /// route or request handler): the call keeps the server's state until it returns.
  [[nodiscard]] auto handleRequest(const ServerRequest &request) -> ServerResponse;

  /// handleRequest() for an HttpDeferrableRequestHandler (HttpServerRuntime::setDeferrableRequestHandler).
  /// Returns std::nullopt when the request's bearer token cannot be verified at once: with a
  /// `tokenVerificationExecutor`, or with a `tokenVerifier` that implements
  /// auth::OAuthAsyncTokenVerifier and has to wait. The request was only checked up to that
  /// point: nothing was changed and no request handler ran. Once the verification is known,
  /// `resume` receives a continuation that handles the request from the start, with the
  /// verification result, and returns its response; `requiredScopesResolver` therefore runs
  /// twice for a deferred request and should return the same scopes both times.
  ///
  /// The continuation calls into this server: it must not run after the server is destroyed.
  /// HttpServerRuntime runs continuations only while it is running.
  [[nodiscard]] auto handleRequestDeferrable(const std::shared_ptr<const ServerRequest> &request, const HttpResumeFunction &resume) -> std::optional<ServerResponse>;
  [[nodiscard]] auto enqueueServerMessage(const jsonrpc::Message &message, const std::optional<std::string> &sessionId = std::nullopt) -> bool;

  /// Push a message onto a specific open request-scoped stream (stateless
  /// subscriptions/listen seam). Returns false when the stream id is unknown
  /// or already terminated, or when the consumer of the stream's live tail
  /// closed it (client disconnect). For a stream with a live tail
  /// (SseStreamResponse::live) the event goes straight to that tail; a
  /// response message delivers its event and then ends the stream. While the
  /// stream's request is still handled, only notifications are taken, up to
  /// the stream's buffer limits (RuntimeLimits::maxSseBufferedBytes, never
  /// less than one maximum-size message, and maxSseBufferedMessages, where
  /// zero sets no count limit); the same limits bound a live tail's unread
  /// events, and a tail that would exceed them is closed.
  auto enqueueServerMessageToStream(const std::string &streamId, const jsonrpc::Message &message) -> bool;

  /// Ends a request-scoped stream: live readers see the end of the stream and
  /// later enqueueServerMessageToStream calls for it return false. Returns
  /// false when the stream id is unknown or already terminated.
  auto terminateStream(const std::string &streamId) -> bool;

  /// Remove a session and all associated streams, pending messages,
  /// and legacy event buffers from the transport layer.
  auto removeSession(std::string_view sessionId) -> void;

  /// Number of stream records the transport holds: open streams, plus legacy
  /// streams kept for `Last-Event-ID` resumption. A stateless stream is freed
  /// once its response is built, when its live tail ends, or as soon as the
  /// tail's reader closes it.
  [[nodiscard]] auto streamCount() const -> std::size_t;

  /// Number of sessions for which server messages are currently queued without a stream.
  [[nodiscard]] auto pendingSessionCount() const -> std::size_t;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::transport::http
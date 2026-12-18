#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/request_cancellation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/http/streamable_http_listen_result.hpp"
#include "mcp/transport/http/streamable_http_send_result.hpp"

// Private to the SDK's own HTTP client transport: the operations of a StreamableHttpClient
// without a thread that waits. Its public methods run the same operations and wait for them.

namespace mcp::transport::http::detail
{

struct StreamableHttpClientAccess
{
  /// Starts one HTTP exchange and returns at once; completes from any thread.
  using AsyncRequestExecutor = std::function<void(ServerRequest, ::mcp::detail::Completion<ServerResponse>)>;
  /// Gets the server messages of a response stream that is read live, one by one, in order.
  /// It is called on a thread of the runtime's I/O executor and must not block.
  using LiveSink = std::function<void(jsonrpc::Message)>;
  /// Who started an operation: true once that has stopped. An operation it started is then
  /// ended like those its closeLiveStreams() ends, also one that registers only after that
  /// call. May be null.
  using Origin = std::shared_ptr<const std::atomic<bool>>;

  /// A client whose operations, started through this struct, run on @p runtime (the shared
  /// runtime when null). @p executor is called from several threads at once;
  /// `serializeExecutorCalls` does not apply to it. @p onWaitingThread is the same executor as
  /// a call that blocks and needs no thread of a runtime for a response that is read whole
  /// (HttpClientRuntime::execute()); may be empty. With it, an operation whose thread waits for
  /// it (a synchronous method, a legacy HTTP+SSE send) makes such exchanges on that thread.
  static auto make(StreamableHttpClientOptions options,
                   AsyncRequestExecutor executor,
                   StreamableHttpClient::RequestExecutor onWaitingThread,
                   std::shared_ptr<runtime::Runtime> runtime) -> StreamableHttpClient;
  /// The same for an executor that blocks: it is called on the runtime's blocking executor.
  static auto make(StreamableHttpClientOptions options, StreamableHttpClient::RequestExecutor executor, std::shared_ptr<runtime::Runtime> runtime) -> StreamableHttpClient;

  /// send() with @p liveSink in the place of `liveMessageHandler`: it is called on the calling
  /// thread, inside this call.
  static auto send(StreamableHttpClient &client, const jsonrpc::Message &message, LiveSink liveSink, Origin origin) -> StreamableHttpSendResult;

  /// send() without waiting. @p tokenProvider replaces the client's own provider for this
  /// message when set. The application's hooks (token provider, waitBeforeReconnect, a blocking
  /// executor) run on the runtime's blocking executor; `headerAnnotationProvider` runs inside
  /// this call. Server messages that arrive on a live response stream go to @p liveSink, or
  /// into the result when it is empty; `liveMessageHandler` is not used. @p completion runs on
  /// whatever thread ends the operation and must not block.
  static auto asyncSend(StreamableHttpClient &client,
                        jsonrpc::Message message,
                        std::shared_ptr<auth::AccessTokenProvider> tokenProvider,
                        LiveSink liveSink,
                        Origin origin,
                        ::mcp::detail::Completion<StreamableHttpSendResult> completion) -> void;

  /// openListenStream() and pollListenStream() without waiting.
  static auto asyncOpenListenStream(StreamableHttpClient &client, Origin origin, ::mcp::detail::Completion<StreamableHttpListenResult> completion) -> void;
  static auto asyncPollListenStream(StreamableHttpClient &client, Origin origin, ::mcp::detail::Completion<StreamableHttpListenResult> completion) -> void;

  /// terminateSession() without waiting. @p cancellation ends the DELETE from any thread;
  /// closeLiveStreams() does not.
  static auto asyncTerminateSession(StreamableHttpClient &client, std::shared_ptr<RequestCancellation> cancellation, ::mcp::detail::Completion<bool> completion) -> void;

  /// Returns once no hook of the application (token provider, waitBeforeReconnect, a
  /// RequestExecutor that blocks) is being called, or at @p deadline when that is set and
  /// comes first: false then. After closeLiveStreams() no further call starts for an
  /// operation in flight, other than for a terminateSession() whose @p cancellation is not
  /// cancelled. A hook that the calling thread is itself inside of is not waited for.
  [[nodiscard]] static auto waitForHookCalls(StreamableHttpClient &client, const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool;

  /// True when the calling thread is inside a call of such a hook that waitForHookCalls() counts.
  [[nodiscard]] static auto isInHookCall(const StreamableHttpClient &client) noexcept -> bool;
};

}  // namespace mcp::transport::http::detail

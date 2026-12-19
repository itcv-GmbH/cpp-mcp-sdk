#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/server_response.hpp"

// Private to the HTTP runtime sources (http_server_runtime.cpp) and the
// Streamable HTTP authorization sources (streamable_http_server_authorization.cpp):
// the per-request settle record the frame-holding request path carries from the
// authorization step to the runtime's deferred wait (row G-79), the result a
// second pass returns when it deferred the request again, and the answers both
// sources give in place of a handler's. ServerRequest forward-declares the
// record; only a shared_ptr reference travels through the public header, so the
// definition stays out of it.

namespace mcp::transport::http::detail
{

struct DeferredSettleRecord
{
  /// Set by the authorization step when it deferred the request for token
  /// verification: the request's wait is server-settleable, and the stop path
  /// may settle it with a stop-error answer instead of waiting for the kept
  /// verification task (row G-79), until a pass over the request goes on to
  /// its handler (handlerEntered).
  bool serverSettleable = false;

  /// The resume the handler was given (runner-wrapped). The stop path settles
  /// the request through it with a stop-error continuation, so the answer goes
  /// through the ONE construction/send path (afterResponse runs as for any
  /// answer). Written on the handler-executor thread, read on the session
  /// strand; the strand post that carries the record orders the two.
  HttpResumeFunction settleResume;

  /// Set on the session strand by the stop path's settle before it settles
  /// (row G-79), and by the hand-over of a continuation of the request that
  /// got no handler-scope hold because stop() had closed that scope, before it
  /// is handed over. A verification task the executor kept checks it before
  /// calling the user's verifier, so no verifier call starts once it is set;
  /// a pass over the request checks it before authorizing the request and
  /// then answers that the server is shutting down, so no handler starts
  /// either. Read by the verification task's thread and by the thread that
  /// runs the pass.
  std::atomic<bool> verifierGate {false};

  /// Set by the authorization step of a pass over the request when it accepted
  /// a verification and the request goes on to its handler. From then on the
  /// stop path no longer settles the request's wait: stop() waits for the
  /// handler's answer as for any running handler, until that answer is
  /// delivered or the deferred-request timeout ends the request. Written by the
  /// thread that runs the pass, read on the session strand.
  std::atomic<bool> handlerEntered {false};

  /// Calls of the request's resume beyond its first, each announced here before
  /// it is made: the completion of a repeated verification, the answer of a
  /// handler a pass deferred the request again for, and the stop path's settle.
  /// The request's deferred wait delivers the resume's first call and one more
  /// per announcement, and drops every other call unrun, so a resume called
  /// again delivers nothing more. Incremented by the thread that makes the call,
  /// read on the session strand.
  std::atomic<std::uint32_t> announcedResumes {0U};
};

/// Status of the result a second pass returns when it deferred its request again instead of
/// answering it (a repeated verification, or a handler that defers). 0 is no HTTP status code
/// (RFC 9110 section 15 defines 100 to 599), so no answer carries it. The result travels the
/// pass's own delivery, never a shared flag: the deferred wait of a request the authorization step
/// made server-settleable drops a result with this status and keeps standing, so the answer
/// delivered through the resume chain, the stop path's settle or the deadline still completes it,
/// in whatever order the results reach the connection. Only a pass produces it: an application
/// result enters the delivery through applicationAnswer().
inline constexpr std::uint16_t kReDeferredStatus = 0U;

[[nodiscard]] inline auto reDeferredResult() -> ServerResponse
{
  ServerResponse result;
  result.statusCode = kReDeferredStatus;
  return result;
}

[[nodiscard]] inline auto isReDeferredResult(const ServerResponse &result) noexcept -> bool
{
  return result.statusCode == kReDeferredStatus;
}

/// An application's result as the answer it gives: a status 0, which is no HTTP status code,
/// becomes 500 as for a handler that failed. Applied where application results enter the
/// delivery - a second pass's handler result before the deferred wait reads it, and every
/// response before it is written - so no application result reads as the re-deferral marker and
/// no status 0 reaches the wire.
[[nodiscard]] inline auto applicationAnswer(ServerResponse result) -> ServerResponse
{
  if (!isReDeferredResult(result))
  {
    return result;
  }

  constexpr std::uint16_t kInternalServerError = 500U;
  ServerResponse failed;
  failed.statusCode = kInternalServerError;
  failed.body = "Internal server error";
  setHeader(failed.headers, kHeaderContentType, "text/plain");
  return failed;
}

/// The answer to a request the server no longer serves: stop() closed it to new work, or the
/// server a deferred request continues on is gone.
[[nodiscard]] inline auto shuttingDownResponse() -> ServerResponse
{
  constexpr std::uint16_t kServiceUnavailable = 503U;
  ServerResponse shuttingDown;
  shuttingDown.statusCode = kServiceUnavailable;
  shuttingDown.body = "Server is shutting down.";
  setHeader(shuttingDown.headers, kHeaderContentType, "text/plain");
  return shuttingDown;
}

}  // namespace mcp::transport::http::detail

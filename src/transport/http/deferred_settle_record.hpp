#pragma once

#include <atomic>
#include <memory>

#include "mcp/transport/http/deferrable_request_handler.hpp"

// Private to the HTTP runtime sources (http_server_runtime.cpp) and the
// Streamable HTTP authorization sources (streamable_http_server_authorization.cpp):
// the per-request settle record the frame-holding request path carries from the
// authorization step to the runtime's deferred wait (row G-79). ServerRequest
// forward-declares the type; only a shared_ptr reference travels through the
// public header, so the definition stays out of it.

namespace mcp::transport::http::detail
{

struct DeferredSettleRecord
{
  /// Set by the authorization step when it deferred the request for token
  /// verification: the request's wait is server-settleable, and the stop path
  /// may settle it with a stop-error answer instead of waiting for the kept
  /// verification task (row G-79).
  bool serverSettleable = false;

  /// The resume the handler was given (runner-wrapped). The stop path settles
  /// the request through it with a stop-error continuation, so the answer goes
  /// through the ONE construction/send path (afterResponse runs as for any
  /// answer). Written on the handler-executor thread, read on the session
  /// strand; the strand post that carries the record orders the two.
  HttpResumeFunction settleResume;

  /// Flipped by the stop path's settle before it settles (row G-79): a
  /// verification task the executor kept checks it before calling the user's
  /// verifier, so no verifier call starts once stop() has settled the request.
  /// Written on the session strand, read by the verification task's thread.
  std::atomic<bool> verifierGate {false};

  /// Set by the authorization second pass when the streamable handler defers
  /// inside it (second-pass restructure): the second pass returns without an
  /// answer instead of blocking on it, and the delivery path re-establishes
  /// the wait so the eventual streamableResume - delivered through the resume
  /// chain - or the cancel-settle completes it. Written and checked-and-cleared
  /// on the session strand (the second pass runs inside the delivered
  /// continuation), so a plain strand-confined handshake; atomic for the shared
  /// record's cross-thread readers.
  std::atomic<bool> reDeferred {false};
};

}  // namespace mcp::transport::http::detail
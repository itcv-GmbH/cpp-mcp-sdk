#pragma once

#include <functional>
#include <memory>
#include <optional>

#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

namespace mcp::transport::http
{

/// Produces the response of a deferred request. The runtime runs it on the
/// strand of the request's connection, which is a thread of the runtime's I/O
/// executor, so it should return quickly; with a hop installed
/// (HttpServerRuntime::setGuardedSecondPassHop()) it runs on the handler
/// executor instead.
using HttpResponseContinuation = std::function<ServerResponse()>;

/// Hands a deferred request back to the runtime. May be called from any
/// thread and never blocks: the continuation is queued on the request's
/// connection. Only the first call counts: a later call, and a call for a
/// request that was answered at once, has timed out
/// (HttpServerOptions::deferredRequestTimeout) or whose connection or runtime
/// is gone or shut down, is ignored, and its continuation is destroyed unrun.
/// A continuation still queued when the runtime shuts down is destroyed,
/// unrun, on the thread that shuts the runtime down.
using HttpResumeFunction = std::function<void(HttpResponseContinuation)>;

/// Request handler that may answer later (HttpServerRuntime::setDeferrableRequestHandler).
/// Called on the handler executor of the server's runtime, never on an I/O thread.
///
/// - A returned response is sent at once.
/// - std::nullopt defers the request: the connection stays open, no thread
///   waits, and the runtime sends what the continuation passed to `resume`
///   returns. Without a resume before the deferred request timeout the
///   runtime answers 503.
///
/// `request` stays valid for as long as a copy of the pointer is held.
using HttpDeferrableRequestHandler = std::function<std::optional<ServerResponse>(const std::shared_ptr<const ServerRequest> &request, const HttpResumeFunction &resume)>;

}  // namespace mcp::transport::http

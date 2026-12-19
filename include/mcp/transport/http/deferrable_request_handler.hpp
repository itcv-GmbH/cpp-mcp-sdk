#pragma once

#include <functional>
#include <memory>
#include <optional>

#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

namespace mcp::transport::http
{

/// Produces the response of a deferred request. The runtime runs it on an I/O
/// worker, serialized with the other handlers of the request's connection.
using HttpResponseContinuation = std::function<ServerResponse()>;

/// Hands a deferred request back to the runtime. May be called from any
/// thread and never blocks: the continuation is queued for an I/O worker. Only
/// the first call counts: a later call, and a call for a request that was
/// answered at once, has timed out (HttpServerOptions::deferredRequestTimeout)
/// or whose connection or runtime is gone, is ignored, and its continuation is
/// destroyed unrun.
using HttpResumeFunction = std::function<void(HttpResponseContinuation)>;

/// Request handler that may answer later (HttpServerRuntime::setDeferrableRequestHandler).
/// Called on an I/O worker.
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

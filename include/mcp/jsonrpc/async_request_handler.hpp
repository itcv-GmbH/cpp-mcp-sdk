#pragma once

#include <functional>

#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/request_context.hpp>
#include <mcp/jsonrpc/responder.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief Asynchronous handler for JSON-RPC requests.
 *
 * Invoked on the runtime's handler executor. The handler completes the request by passing a
 * `Response` to @p responder (synchronously or later from another asynchronous operation).
 * Uncaught exceptions thrown synchronously by the handler are caught and converted to JSON-RPC
 * `-32603` internal error responses if @p responder has not already been completed.
 */
using AsyncRequestHandler = std::function<void(const RequestContext &, const Request &, Responder)>;

}  // namespace mcp::jsonrpc

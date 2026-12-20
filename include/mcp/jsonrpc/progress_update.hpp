#pragma once

#include <functional>
#include <optional>
#include <string>

#include <mcp/jsonrpc/request_context.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief Progress update information for long-running operations.
 */
struct ProgressUpdate
{
  RequestId progressToken;
  double progress = 0.0;
  std::optional<double> total;
  std::optional<std::string> message;
  JsonValue additionalProperties = JsonValue::object();
};

/**
 * @brief Callback for progress updates.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: User-implemented
 *
 * ProgressCallback is a type alias for std::function. Thread safety depends on the
 * implementation provided by the user.
 *
 * @par Callback Threading Rules:
 * - Runs on the handler executor of the router's runtime, in the router's ordered callback
 *   queue: one callback at a time, in the order the notifications arrived, never on an I/O
 *   thread and never under a lock of the router (on runtime::Runtime::manual(): when the
 *   runtime is polled)
 * - Must be fast and non-blocking: a callback that blocks holds back every callback queued
 *   behind it
 * - Exceptions are caught and reported via the error reporter
 *
 * @section Exceptions
 *
 * Exceptions thrown by the callback are caught and reported via the error reporter.
 */
using ProgressCallback = std::function<void(const RequestContext &, const ProgressUpdate &)>;

}  // namespace mcp::jsonrpc

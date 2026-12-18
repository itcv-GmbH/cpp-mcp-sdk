#pragma once

#include <cstdint>

namespace mcp::jsonrpc
{

/**
 * @brief How the handlers of the requests a peer sends run.
 */
enum class HandlerConcurrency : std::uint8_t
{
  /// Handlers of different requests may run at the same time, on the handler executor.
  kConcurrent,
  /// One handler at a time, in the order the requests arrived, in one queue with the
  /// notification handlers and the response callbacks. A handler that blocks holds back
  /// every handler and callback behind it.
  kSerial,
};

}  // namespace mcp::jsonrpc

#pragma once

#include <mcp/export.hpp>
#include <mcp/jsonrpc/message.hpp>

namespace mcp::server
{

/**
 * @brief Transport-agnostic delivery endpoint for one subscription stream.
 *
 * Implementations write serialized JSON-RPC messages to the underlying
 * transport (stdio channel or HTTP POST SSE stream). All methods must be
 * safe to call from any thread.
 */
class MCP_SDK_EXPORT SubscriptionSink
{
public:
  SubscriptionSink() = default;
  virtual ~SubscriptionSink() = default;
  SubscriptionSink(const SubscriptionSink &) = delete;
  auto operator=(const SubscriptionSink &) -> SubscriptionSink & = delete;
  SubscriptionSink(SubscriptionSink &&) = delete;
  auto operator=(SubscriptionSink &&) -> SubscriptionSink & = delete;

  /// Deliver one server-to-client message (notification or response).
  /// Returns false when the stream is closed and the message was dropped.
  virtual auto write(const jsonrpc::Message &message) -> bool = 0;
};

}  // namespace mcp::server

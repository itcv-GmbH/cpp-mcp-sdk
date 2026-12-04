#pragma once

#include <optional>
#include <string>

namespace mcp::server
{

/**
 * @brief Where a `subscriptions/listen` subscription lives and who opened it.
 *
 * The subscription id stamped on the stream is the listen request's JSON-RPC
 * id, which only has to be unique per sender: on a shared stateless server
 * two callers may both use id 1. A SubscriptionRegistry therefore keys a
 * subscription by its stream and request id, and records its owner.
 */
struct SubscriptionScope
{
  /// The transport stream that carries the subscription, unique per request
  /// on Streamable HTTP (RequestContext::streamId). Empty for transports with
  /// one channel per peer (stdio, in-process).
  std::string stream;

  /// Authorization context of the caller that opened the subscription
  /// (RequestContext::authContext); std::nullopt for an anonymous caller.
  std::optional<std::string> owner;
};

}  // namespace mcp::server

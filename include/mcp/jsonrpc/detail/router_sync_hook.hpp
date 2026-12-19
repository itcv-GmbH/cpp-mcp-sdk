#pragma once

#include <cstdint>
#include <functional>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/request.hpp>

namespace mcp::jsonrpc::detail
{

/// Test hook, with no API or ABI stability promise: the point of a router's inbound request
/// path at which a hook installed with setRouterSyncHook() runs.
enum class RouterSyncPoint : std::uint8_t
{
  /// A thread is about to call the handler of an inbound request the router has handed to it:
  /// the request is in flight and its handler has not been called yet. The hook runs on that
  /// thread, outside every lock of the router.
  kInboundHandlerStarting,
};

/// Test hook, with no API or ABI stability promise: installs or clears (empty callable) the
/// process-wide hook every router runs at each RouterSyncPoint, with the request concerned.
/// Never install one outside tests. While none is installed a router pays one atomic load per
/// point. Safe to call concurrently; a hook runs outside every lock of the router, and an
/// exception it throws is reported to the router's ErrorReporter.
MCP_SDK_EXPORT auto setRouterSyncHook(std::function<void(RouterSyncPoint, const Request &)> hook) -> void;

}  // namespace mcp::jsonrpc::detail

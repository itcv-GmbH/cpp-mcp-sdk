#pragma once

#include "mcp/jsonrpc/router.hpp"

// Private to the SDK sources: what the owner of a Router needs to know about it beyond its
// public interface.

namespace mcp::jsonrpc::detail
{

struct RouterAccess
{
  /// True when the calling thread is inside a request handler, a notification handler or a
  /// queued callback that @p router is running.
  [[nodiscard]] static auto isCallingThreadInside(const Router &router) noexcept -> bool;
};

}  // namespace mcp::jsonrpc::detail

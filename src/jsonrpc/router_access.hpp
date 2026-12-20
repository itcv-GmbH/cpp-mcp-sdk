#pragma once

#include <functional>
#include <string_view>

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

  /// Router::stopOutboundRequests() without its wait: fails the outbound requests in flight and
  /// refuses later ones with @p reason exactly as that does, and returns.
  static auto stopOutboundRequestsWithoutWaiting(Router &router, std::string_view reason) -> void;

  /// Runs @p callback once, when no thread runs a handler, sender, callback or completion of
  /// @p router and no queued callback is left to run (AsyncScope::onIdle on its activity): at
  /// once on the calling thread when that holds now, otherwise on the thread that ends the last
  /// of them. A handler that is queued on the handler executor but has not started does not hold
  /// it back. It never runs on a thread inside the shutdown of the router's runtime: what that
  /// thread ends, and a call made on it, leave @p callback to the next thread that drains the
  /// router (its stop(), waitForActiveCallbacks() or destruction, a whenIdle() or a callback
  /// queued on another thread).
  static auto whenIdle(Router &router, std::function<void()> callback) -> void;
};

}  // namespace mcp::jsonrpc::detail

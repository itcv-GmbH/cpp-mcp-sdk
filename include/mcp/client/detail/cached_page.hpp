#pragma once

#include <chrono>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::client::detail
{

/**
 * @brief A single cached response page for a cacheable list/read method.
 *
 * Freshness is measured from the time the response was received, per
 * spec revision 2026-07-28 (server/utilities/caching): a response is fresh
 * while now < receivedAt + ttl.
 */
struct CachedPage
{
  jsonrpc::JsonValue resultJson;
  std::chrono::steady_clock::time_point receivedAt;
  server::CacheControl cacheControl;
};

}  // namespace mcp::client::detail

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <mcp/jsonrpc/router_options.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/server/cache_control.hpp>
#include <mcp/session.hpp>
#include <mcp/util/all.hpp>

namespace mcp::server
{

/**
 * @brief Ordering of tools in tools/list results (spec revision 2026-07-28:
 * deterministic tool listing).
 *
 * Unset: modern (2026-07-28+) mode sorts by name deterministically; legacy
 * mode preserves registration order. An explicit value applies in both modes.
 */
enum class ToolListOrdering : std::uint8_t
{
  /// Preserve the order in which tools were registered.
  kRegistrationOrder,
  /// Sort tools by name (byte-wise) before pagination.
  kByName,
};

struct ServerConfiguration
{
  lifecycle::session::SessionOptions sessionOptions;
  lifecycle::session::ServerCapabilities capabilities;
  std::optional<lifecycle::session::Implementation> serverInfo;
  std::optional<std::string> instructions;
  std::shared_ptr<util::TaskStore> taskStore;
  std::optional<std::int64_t> defaultTaskPollInterval = util::kDefaultTaskPollIntervalMs;
  bool emitTaskStatusNotifications = false;

  /// Optional override for RouterOptions (e.g., shared thread pools).
  /// When set, these options are merged into the Router constructed for this Server.
  std::optional<jsonrpc::RouterOptions> routerOptionsOverride;

  /// Caching hints (ttlMs / cacheScope) applied to modern (2026-07-28+)
  /// results of the five cacheable list/read methods. When unset, modern
  /// results carry ttlMs 0 (immediately stale) and cacheScope "private".
  /// Legacy results never carry caching hints.
  std::optional<CacheControl> toolsListCacheControl;
  std::optional<CacheControl> promptsListCacheControl;
  std::optional<CacheControl> resourcesListCacheControl;
  std::optional<CacheControl> resourceTemplatesListCacheControl;
  std::optional<CacheControl> resourcesReadCacheControl;

  /// Deterministic tools/list ordering; see ToolListOrdering.
  std::optional<ToolListOrdering> toolListOrdering;
};

}  // namespace mcp::server

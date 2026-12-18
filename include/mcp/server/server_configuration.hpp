#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <mcp/jsonrpc/router_options.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/runtime/runtime.hpp>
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
  /// Time-to-live (ms) of tasks created by tools/call when the tool sets
  /// none (ToolTaskOptions::ttlMs); unset means unlimited. Expired tasks are
  /// discarded and `tasks/get` answers -32602.
  std::optional<std::int64_t> defaultTaskTtl;
  /// Legacy (2025-11-25) `notifications/tasks/status` push to the session.
  /// 2026-07-28 `notifications/tasks` are delivered to `subscriptions/listen`
  /// streams whenever the tasks extension is enabled.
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

  /// Execution runtime used by this server's JSON-RPC router (and task/subscription scheduling
  /// once server core migration completes). When empty, `sessionOptions.runtime` or
  /// `runtime::Runtime::shared()` is used.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server

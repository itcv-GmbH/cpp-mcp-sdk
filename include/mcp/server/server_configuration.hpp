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

  /// Optional RouterOptions for this server's router. Only maxConcurrentInFlightRequests, a
  /// non-empty errorReporter and a non-empty runtime are taken from it; the handler concurrency
  /// comes from sessionOptions, and the deprecated pool fields are ignored. The router runs on
  /// the server's runtime (see `runtime`): a runtime named here selects it only when `runtime`
  /// and `sessionOptions.runtime` are both empty, and one that differs from the one of those two
  /// that is set is refused with std::invalid_argument when the server is constructed.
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

  /// The one runtime this server and its router run on: its request handlers, task work and
  /// ordered callbacks. When empty, `sessionOptions.runtime`, then `routerOptionsOverride->runtime`,
  /// then `runtime::Runtime::shared()` is used. A `routerOptionsOverride->runtime` that differs
  /// from this field, or from `sessionOptions.runtime` when this field is empty, makes the server's
  /// construction (Server::create() included) throw std::invalid_argument naming both fields.
  /// Server::create(ServerConfiguration) builds the server's session on the runtime so chosen
  /// when `sessionOptions.runtime` is empty; when both are set, the server runs on this one and
  /// its session on `sessionOptions.runtime`.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server

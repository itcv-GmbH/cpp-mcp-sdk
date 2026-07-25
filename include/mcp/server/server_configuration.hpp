#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <mcp/jsonrpc/router_options.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/session.hpp>
#include <mcp/util/all.hpp>

namespace mcp::server
{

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
};

}  // namespace mcp::server

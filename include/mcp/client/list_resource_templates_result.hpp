#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/server/cache_control.hpp>
#include <mcp/server/resource_template_definition.hpp>

namespace mcp::client
{

struct ListResourceTemplatesResult
{
  std::vector<server::ResourceTemplateDefinition> resourceTemplates;
  std::optional<std::string> nextCursor;

  /// Caching hints from the server (ttlMs / cacheScope). Defaults to ttl 0
  /// (immediately stale) and private scope when the server provided none.
  server::CacheControl cacheControl;

  /// Parsed modern resultType ("complete" when absent, i.e. legacy peers).
  std::string resultType {"complete"};

  /// Server identity echoed in result _meta (io.modelcontextprotocol/serverInfo).
  std::optional<lifecycle::session::Implementation> serverInfo;
};

}  // namespace mcp::client

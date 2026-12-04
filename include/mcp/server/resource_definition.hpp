#pragma once

#include <optional>
#include <string>

#include <mcp/jsonrpc/all.hpp>

namespace mcp::server
{

struct ResourceDefinition
{
  std::string uri;
  std::string name;
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::optional<jsonrpc::JsonValue> icons;
  std::optional<std::string> mimeType;
  std::optional<std::uint64_t> size;
  std::optional<jsonrpc::JsonValue> annotations;
  std::optional<jsonrpc::JsonValue> metadata;
  /// False keeps the resource readable but out of `resources/list` and its
  /// list-changed notification (for example MCP Apps UI resources, which
  /// hosts discover through tool metadata).
  bool listed = true;
};

}  // namespace mcp::server

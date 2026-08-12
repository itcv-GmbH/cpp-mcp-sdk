#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/server/prompt_message.hpp>

namespace mcp::server
{

struct PromptGetResult
{
  std::optional<std::string> description;
  std::vector<PromptMessage> messages;
  std::optional<jsonrpc::JsonValue> metadata;

  /// Parsed modern resultType ("complete" when absent, i.e. legacy peers).
  std::string resultType {"complete"};

  /// Server identity echoed in result _meta (io.modelcontextprotocol/serverInfo).
  std::optional<lifecycle::session::Implementation> serverInfo;
};

}  // namespace mcp::server

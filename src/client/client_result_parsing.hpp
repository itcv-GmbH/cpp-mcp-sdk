#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <jsoncons/json.hpp>

#include "mcp/client/discover_result.hpp"
#include "mcp/client/list_prompts_result.hpp"
#include "mcp/client/list_resource_templates_result.hpp"
#include "mcp/client/list_resources_result.hpp"
#include "mcp/client/list_tools_result.hpp"
#include "mcp/client/read_resource_result.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/server/prompt_message.hpp"

namespace mcp::client::detail
{
auto parseDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult;

/**
 * @brief Parsed modern result fields shared by every typed success path.
 *
 * ``resultType`` is "complete" when absent (legacy peers), per the 2026-07-28
 * backward-compatibility rule; when ``enforce`` is set (stateless mode) an
 * absent or malformed resultType is a hard error, and any unrecognized value
 * (anything outside complete/input_required/task) is always rejected.
 */
struct ModernResultFields
{
  std::string resultType;
  std::optional<lifecycle::session::Implementation> serverInfo;
  jsoncons::json meta = jsoncons::json::object();
};

/// F1-07: decides whether a non-core `resultType` value was registered by an
/// extension both peers negotiated for the method being parsed.
using ExtensionResultTypePredicate = std::function<bool(std::string_view)>;

auto extractModernResultFields(const jsonrpc::JsonValue &result, std::string_view method, bool enforce, const ExtensionResultTypePredicate &isExtensionResultType = {})
  -> ModernResultFields;

template<typename ResultType>
auto applyResultMetadata(ResultType &parsed, const jsonrpc::JsonValue &result, std::string_view method, bool enforce) -> void
{
  const ModernResultFields fields = extractModernResultFields(result, method, enforce);
  parsed.resultType = fields.resultType;
  parsed.serverInfo = std::move(fields.serverInfo);
}

auto ensureValidResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void;
auto ensureValidTaskResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void;
auto responseToResultOrThrow(const jsonrpc::Response &response, std::string_view method) -> const jsonrpc::JsonValue &;
auto parseListToolsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListToolsResult;
auto filterToolsWithInvalidHeaderAnnotations(ListToolsResult &parsedResult, bool modern) -> void;
auto parseListResourcesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourcesResult;
auto parseReadResourcePage(const jsonrpc::JsonValue &result, bool requireHints) -> ReadResourceResult;
auto parseListResourceTemplatesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourceTemplatesResult;
auto parseListPromptsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListPromptsResult;
auto parsePromptMessage(const jsonrpc::JsonValue &messageJson) -> server::PromptMessage;
}  // namespace mcp::client::detail

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "client/client_result_parsing.hpp"

#include "mcp/client/discover_result.hpp"
#include "mcp/client/list_prompts_result.hpp"
#include "mcp/client/list_resource_templates_result.hpp"
#include "mcp/client/list_resources_result.hpp"
#include "mcp/client/list_tools_result.hpp"
#include "mcp/client/missing_required_capability_error.hpp"
#include "mcp/client/read_resource_result.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/validation_result.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/server/cache_control.hpp"
#include "mcp/server/prompt_argument_definition.hpp"
#include "mcp/server/prompt_definition.hpp"
#include "mcp/server/prompt_message.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_content_kind.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_template_definition.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/transport/http/header_annotations.hpp"

namespace mcp::client::detail
{
auto parseDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult
{
  if (!result.is_object() || !result.contains("supportedVersions") || !result["supportedVersions"].is_array())
  {
    throw std::runtime_error("Invalid server/discover response: supportedVersions must be an array");
  }

  DiscoverResult parsed;
  parsed.resultType =
    result.contains(sdk::kResultTypeKey) && result[sdk::kResultTypeKey].is_string() ? result[sdk::kResultTypeKey].as<std::string>() : std::string(sdk::kResultTypeComplete);

  parsed.supportedVersions.reserve(result["supportedVersions"].size());
  for (const auto &versionJson : result["supportedVersions"].array_range())
  {
    if (!versionJson.is_string())
    {
      throw std::runtime_error("Invalid server/discover response: supportedVersions entries must be strings");
    }

    parsed.supportedVersions.push_back(versionJson.as<std::string>());
  }

  if (result.contains("capabilities") && result["capabilities"].is_object())
  {
    parsed.capabilities = ::mcp::detail::parseServerCapabilities(result["capabilities"]);
  }

  if (result.contains("_meta") && result["_meta"].is_object())
  {
    parsed.metadata = result["_meta"];
    const auto serverInfoJson = sdk::getMetaServerInfo(parsed.metadata);
    if (serverInfoJson.has_value())
    {
      parsed.serverInfo = ::mcp::detail::parseImplementation(*serverInfoJson, std::string {}, std::string {});
    }
  }

  if (result.contains("instructions") && result["instructions"].is_string())
  {
    parsed.instructions = result["instructions"].as<std::string>();
  }

  return parsed;
}

auto extractModernResultFields(const jsonrpc::JsonValue &result, std::string_view method, bool enforce, const ExtensionResultTypePredicate &isExtensionResultType)
  -> ModernResultFields
{
  ModernResultFields fields;

  if (result.contains("_meta") && result["_meta"].is_object())
  {
    fields.meta = result["_meta"];
    const auto serverInfoJson = sdk::getMetaServerInfo(fields.meta);
    if (serverInfoJson.has_value())
    {
      fields.serverInfo = ::mcp::detail::parseImplementation(*serverInfoJson, std::string {}, std::string {});
    }
  }

  if (!result.contains(sdk::kResultTypeKey))
  {
    if (enforce)
    {
      throw std::runtime_error("Invalid '" + std::string(method) + "' response: modern results must include a resultType");
    }

    fields.resultType = std::string(sdk::kResultTypeComplete);
    return fields;
  }

  const auto &typeValue = result[sdk::kResultTypeKey];
  if (!typeValue.is_string() || typeValue.as_string_view().empty())
  {
    if (enforce)
    {
      throw std::runtime_error("Invalid '" + std::string(method) + "' response: resultType must be a non-empty string");
    }

    fields.resultType = std::string(sdk::kResultTypeComplete);
    return fields;
  }

  const std::string_view type = typeValue.as_string_view();
  const bool core = type == sdk::kResultTypeComplete || type == sdk::kResultTypeInputRequired;
  // 2026-07-28 basic/index: "A `resultType` of any value unrecognized by the
  // client MUST be considered invalid." Extension values (the tasks
  // extension's "task" included) are recognized only through the
  // extension registry, for a negotiated extension and this method.
  if (!core && !(isExtensionResultType && isExtensionResultType(type)))
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: unrecognized resultType '" + std::string(type) + "'");
  }

  fields.resultType = std::string(type);
  return fields;
}

static auto parseToolDefinition(const jsonrpc::JsonValue &toolJson) -> server::ToolDefinition;

// The validators are never destroyed: while the process exits, a result
// validates against a definition compiled before while the bounded
// compiled-schema cache still holds it. A definition the cache has evicted, like
// one never compiled, needs a compile, which is refused once the schema
// library's statics are being destroyed.
static auto mcpSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator *const validator = std::make_unique<const schema::Validator>(schema::Validator::loadPinnedMcpSchema()).release();
  return *validator;
}

auto ensureValidResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void
{
  const schema::ValidationResult validationResult = mcpSchemaValidator().validateInstance(result, definitionName);
  if (!validationResult.valid)
  {
    throw std::runtime_error("Schema validation failed for '" + std::string(method) + "' result: " + schema::formatDiagnostics(validationResult));
  }
}

/// The vendored io.modelcontextprotocol/tasks schema (task results).
static auto tasksSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator *const validator = std::make_unique<const schema::Validator>(schema::Validator::loadTasksExtensionSchema()).release();
  return *validator;
}

auto ensureValidTaskResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void
{
  const schema::ValidationResult validationResult = tasksSchemaValidator().validateInstance(result, definitionName);
  if (!validationResult.valid)
  {
    throw std::runtime_error("Schema validation failed for '" + std::string(method) + "' result: " + schema::formatDiagnostics(validationResult));
  }
}

auto responseToResultOrThrow(const jsonrpc::Response &response, std::string_view method) -> const jsonrpc::JsonValue &
{
  if (std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
    std::ostringstream stream;
    stream << "Request '" << method << "' failed with code " << errorResponse.error.code;
    if (!errorResponse.error.message.empty())
    {
      stream << ": " << errorResponse.error.message;
    }

    if (errorResponse.error.code == static_cast<std::int32_t>(JsonRpcErrorCode::kMissingRequiredClientCapability))
    {
      jsonrpc::JsonValue required = jsonrpc::JsonValue::object();
      if (errorResponse.error.data.has_value() && errorResponse.error.data->is_object() && errorResponse.error.data->contains("requiredCapabilities"))
      {
        required = (*errorResponse.error.data)["requiredCapabilities"];
      }
      throw MissingRequiredCapabilityError(stream.str(), std::move(required));
    }

    throw std::runtime_error(stream.str());
  }

  return std::get<jsonrpc::SuccessResponse>(response).result;
}

static auto parseCursor(const jsonrpc::JsonValue &result, std::string_view method) -> std::optional<std::string>
{
  if (!result.contains("nextCursor"))
  {
    return std::nullopt;
  }

  if (!result["nextCursor"].is_string())
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: nextCursor must be a string when present");
  }

  return result["nextCursor"].as<std::string>();
}

// Validates and parses the caching hints (ttlMs / cacheScope). Modern
// complete cacheable results require both fields; legacy omissions use the
// conservative defaults of immediately stale and private.
static auto parseCacheControl(const jsonrpc::JsonValue &result, bool requireHints) -> server::CacheControl
{
  server::CacheControl cacheControl;

  if (result.contains("ttlMs"))
  {
    if (!result["ttlMs"].is_int64())
    {
      throw std::runtime_error("Invalid cacheable result: ttlMs must be an integer");
    }

    const std::int64_t ttlMs = result["ttlMs"].as<std::int64_t>();
    if (ttlMs < 0)
    {
      cacheControl.ttl = std::chrono::milliseconds(0);
    }
    else
    {
      cacheControl.ttl = std::chrono::milliseconds(ttlMs);
    }
  }
  else if (requireHints)
  {
    throw std::runtime_error("Invalid modern cacheable result: required field ttlMs is missing");
  }

  if (result.contains("cacheScope"))
  {
    if (!result["cacheScope"].is_string())
    {
      throw std::runtime_error("Invalid cacheable result: cacheScope must be a string");
    }

    const auto scope = server::parseCacheScope(result["cacheScope"].as<std::string>());
    if (!scope.has_value())
    {
      throw std::runtime_error(R"(Invalid cacheable result: cacheScope must be "public" or "private")");
    }

    cacheControl.scope = *scope;
  }
  else if (requireHints)
  {
    throw std::runtime_error("Invalid modern cacheable result: required field cacheScope is missing");
  }

  return cacheControl;
}

auto parseListToolsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListToolsResult
{
  if (!result.contains("tools") || !result["tools"].is_array())
  {
    throw std::runtime_error("Invalid tools/list response: tools must be an array");
  }

  ListToolsResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.tools.reserve(result["tools"].size());
  for (const auto &toolJson : result["tools"].array_range())
  {
    parsedResult.tools.push_back(parseToolDefinition(toolJson));
  }

  return parsedResult;
}

static auto parseToolDefinition(const jsonrpc::JsonValue &toolJson) -> server::ToolDefinition
{
  if (!toolJson.is_object() || !toolJson.contains("name") || !toolJson["name"].is_string() || !toolJson.contains("inputSchema") || !toolJson["inputSchema"].is_object())
  {
    throw std::runtime_error("Invalid tools/list response: tool definition is missing required fields");
  }

  server::ToolDefinition definition;
  definition.name = toolJson["name"].as<std::string>();
  definition.inputSchema = toolJson["inputSchema"];

  if (toolJson.contains("title") && toolJson["title"].is_string())
  {
    definition.title = toolJson["title"].as<std::string>();
  }

  if (toolJson.contains("description") && toolJson["description"].is_string())
  {
    definition.description = toolJson["description"].as<std::string>();
  }

  if (toolJson.contains("icons"))
  {
    definition.icons = toolJson["icons"];
  }

  if (toolJson.contains("outputSchema") && toolJson["outputSchema"].is_object())
  {
    definition.outputSchema = toolJson["outputSchema"];
  }

  if (toolJson.contains("annotations"))
  {
    definition.annotations = toolJson["annotations"];
  }

  if (toolJson.contains("execution"))
  {
    definition.execution = toolJson["execution"];
  }

  if (toolJson.contains("_meta"))
  {
    definition.metadata = toolJson["_meta"];
  }

  return definition;
}

// 2026-07-28 (SEP-2243): clients MUST exclude tools whose x-mcp-header
// annotations violate the mirroring constraints from tools/list. The
// annotation validation predicate lives in the transport layer. Applied in
// stateless mode only (legacy peers predate the annotation concept).
auto filterToolsWithInvalidHeaderAnnotations(ListToolsResult &parsedResult, bool modern) -> void
{
  if (!modern)
  {
    return;
  }

  std::vector<server::ToolDefinition> filtered;
  filtered.reserve(parsedResult.tools.size());
  for (auto &tool : parsedResult.tools)
  {
    if (transport::http::validateXMcpHeaderAnnotations(tool.inputSchema).empty())
    {
      filtered.push_back(std::move(tool));
    }
  }

  parsedResult.tools = std::move(filtered);
}

static auto parseResourceDefinition(const jsonrpc::JsonValue &resourceJson) -> server::ResourceDefinition
{
  if (!resourceJson.is_object() || !resourceJson.contains("uri") || !resourceJson["uri"].is_string() || !resourceJson.contains("name") || !resourceJson["name"].is_string())
  {
    throw std::runtime_error("Invalid resources/list response: resource definition is missing required fields");
  }

  server::ResourceDefinition definition;
  definition.uri = resourceJson["uri"].as<std::string>();
  definition.name = resourceJson["name"].as<std::string>();

  if (resourceJson.contains("title") && resourceJson["title"].is_string())
  {
    definition.title = resourceJson["title"].as<std::string>();
  }

  if (resourceJson.contains("description") && resourceJson["description"].is_string())
  {
    definition.description = resourceJson["description"].as<std::string>();
  }

  if (resourceJson.contains("icons"))
  {
    definition.icons = resourceJson["icons"];
  }

  if (resourceJson.contains("mimeType") && resourceJson["mimeType"].is_string())
  {
    definition.mimeType = resourceJson["mimeType"].as<std::string>();
  }

  if (resourceJson.contains("size") && (resourceJson["size"].is_uint64() || resourceJson["size"].is_int64()))
  {
    definition.size = resourceJson["size"].as<std::uint64_t>();
  }

  if (resourceJson.contains("annotations"))
  {
    definition.annotations = resourceJson["annotations"];
  }

  if (resourceJson.contains("_meta"))
  {
    definition.metadata = resourceJson["_meta"];
  }

  return definition;
}

auto parseListResourcesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourcesResult
{
  if (!result.contains("resources") || !result["resources"].is_array())
  {
    throw std::runtime_error("Invalid resources/list response: resources must be an array");
  }

  ListResourcesResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.resources.reserve(result["resources"].size());
  for (const auto &resourceJson : result["resources"].array_range())
  {
    parsedResult.resources.push_back(parseResourceDefinition(resourceJson));
  }

  return parsedResult;
}

static auto parseResourceContent(const jsonrpc::JsonValue &contentJson) -> server::ResourceContent
{
  if (!contentJson.is_object() || !contentJson.contains("uri") || !contentJson["uri"].is_string())
  {
    throw std::runtime_error("Invalid resources/read response: content is missing required uri field");
  }

  server::ResourceContent content;
  content.uri = contentJson["uri"].as<std::string>();

  if (contentJson.contains("mimeType") && contentJson["mimeType"].is_string())
  {
    content.mimeType = contentJson["mimeType"].as<std::string>();
  }

  if (contentJson.contains("annotations"))
  {
    content.annotations = contentJson["annotations"];
  }

  if (contentJson.contains("_meta"))
  {
    content.metadata = contentJson["_meta"];
  }

  if (contentJson.contains("text") && contentJson["text"].is_string())
  {
    content.kind = server::ResourceContentKind::kText;
    content.value = contentJson["text"].as<std::string>();
    return content;
  }

  if (contentJson.contains("blob") && contentJson["blob"].is_string())
  {
    content.kind = server::ResourceContentKind::kBlobBase64;
    content.value = contentJson["blob"].as<std::string>();
    return content;
  }

  throw std::runtime_error("Invalid resources/read response: content must include either text or blob");
}

auto parseReadResourcePage(const jsonrpc::JsonValue &result, bool requireHints) -> ReadResourceResult
{
  if (!result.contains("contents") || !result["contents"].is_array())
  {
    throw std::runtime_error("Invalid resources/read response: contents must be an array");
  }

  ReadResourceResult parsedResult;
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.contents.reserve(result["contents"].size());
  for (const auto &contentJson : result["contents"].array_range())
  {
    parsedResult.contents.push_back(parseResourceContent(contentJson));
  }

  return parsedResult;
}

static auto parseResourceTemplateDefinition(const jsonrpc::JsonValue &templateJson) -> server::ResourceTemplateDefinition
{
  if (!templateJson.is_object() || !templateJson.contains("uriTemplate") || !templateJson["uriTemplate"].is_string() || !templateJson.contains("name")
      || !templateJson["name"].is_string())
  {
    throw std::runtime_error("Invalid resources/templates/list response: resource template is missing required fields");
  }

  server::ResourceTemplateDefinition definition;
  definition.uriTemplate = templateJson["uriTemplate"].as<std::string>();
  definition.name = templateJson["name"].as<std::string>();

  if (templateJson.contains("title") && templateJson["title"].is_string())
  {
    definition.title = templateJson["title"].as<std::string>();
  }

  if (templateJson.contains("description") && templateJson["description"].is_string())
  {
    definition.description = templateJson["description"].as<std::string>();
  }

  if (templateJson.contains("icons"))
  {
    definition.icons = templateJson["icons"];
  }

  if (templateJson.contains("mimeType") && templateJson["mimeType"].is_string())
  {
    definition.mimeType = templateJson["mimeType"].as<std::string>();
  }

  if (templateJson.contains("annotations"))
  {
    definition.annotations = templateJson["annotations"];
  }

  if (templateJson.contains("_meta"))
  {
    definition.metadata = templateJson["_meta"];
  }

  return definition;
}

static auto parsePromptArgument(const jsonrpc::JsonValue &argumentJson) -> server::PromptArgumentDefinition
{
  if (!argumentJson.is_object() || !argumentJson.contains("name") || !argumentJson["name"].is_string())
  {
    throw std::runtime_error("Invalid prompts/list response: prompt argument is missing required name field");
  }

  server::PromptArgumentDefinition argument;
  argument.name = argumentJson["name"].as<std::string>();

  if (argumentJson.contains("title") && argumentJson["title"].is_string())
  {
    argument.title = argumentJson["title"].as<std::string>();
  }

  if (argumentJson.contains("description") && argumentJson["description"].is_string())
  {
    argument.description = argumentJson["description"].as<std::string>();
  }

  if (argumentJson.contains("required") && argumentJson["required"].is_bool())
  {
    argument.required = argumentJson["required"].as<bool>();
  }

  if (argumentJson.contains("_meta"))
  {
    argument.metadata = argumentJson["_meta"];
  }

  return argument;
}

auto parseListResourceTemplatesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourceTemplatesResult
{
  if (!result.contains("resourceTemplates") || !result["resourceTemplates"].is_array())
  {
    throw std::runtime_error("Invalid resources/templates/list response: resourceTemplates must be an array");
  }

  ListResourceTemplatesResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.resourceTemplates.reserve(result["resourceTemplates"].size());
  for (const auto &templateJson : result["resourceTemplates"].array_range())
  {
    parsedResult.resourceTemplates.push_back(parseResourceTemplateDefinition(templateJson));
  }

  return parsedResult;
}

static auto parsePromptDefinition(const jsonrpc::JsonValue &promptJson) -> server::PromptDefinition
{
  if (!promptJson.is_object() || !promptJson.contains("name") || !promptJson["name"].is_string())
  {
    throw std::runtime_error("Invalid prompts/list response: prompt definition is missing required name field");
  }

  server::PromptDefinition definition;
  definition.name = promptJson["name"].as<std::string>();

  if (promptJson.contains("title") && promptJson["title"].is_string())
  {
    definition.title = promptJson["title"].as<std::string>();
  }

  if (promptJson.contains("description") && promptJson["description"].is_string())
  {
    definition.description = promptJson["description"].as<std::string>();
  }

  if (promptJson.contains("icons"))
  {
    definition.icons = promptJson["icons"];
  }

  if (promptJson.contains("arguments"))
  {
    if (!promptJson["arguments"].is_array())
    {
      throw std::runtime_error("Invalid prompts/list response: prompt arguments must be an array when present");
    }

    for (const auto &argumentJson : promptJson["arguments"].array_range())
    {
      definition.arguments.push_back(parsePromptArgument(argumentJson));
    }
  }

  if (promptJson.contains("_meta"))
  {
    definition.metadata = promptJson["_meta"];
  }

  return definition;
}

auto parseListPromptsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListPromptsResult
{
  if (!result.contains("prompts") || !result["prompts"].is_array())
  {
    throw std::runtime_error("Invalid prompts/list response: prompts must be an array");
  }

  ListPromptsResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.prompts.reserve(result["prompts"].size());
  for (const auto &promptJson : result["prompts"].array_range())
  {
    parsedResult.prompts.push_back(parsePromptDefinition(promptJson));
  }

  return parsedResult;
}

auto parsePromptMessage(const jsonrpc::JsonValue &messageJson) -> server::PromptMessage
{
  if (!messageJson.is_object() || !messageJson.contains("role") || !messageJson["role"].is_string() || !messageJson.contains("content") || !messageJson["content"].is_object())
  {
    throw std::runtime_error("Invalid prompts/get response: message must include role and object content");
  }

  server::PromptMessage message;
  message.role = messageJson["role"].as<std::string>();
  message.content = messageJson["content"];
  return message;
}

}  // namespace mcp::client::detail

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

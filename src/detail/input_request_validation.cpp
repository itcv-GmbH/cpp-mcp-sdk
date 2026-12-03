#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mcp/detail/input_request_validation.hpp"

#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/validation_result.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/version.hpp"

namespace mcp::detail
{

static constexpr std::uint32_t kDecimalBase = 10U;
static constexpr std::uint32_t kMaxValidPort = 65535U;

static auto validateFormSchemaPrimitiveProperty(const jsonrpc::JsonValue &propertySchema) -> bool
{
  if (!propertySchema.is_object())
  {
    return false;
  }

  if (propertySchema.contains("properties") || propertySchema.contains("items") || propertySchema.contains("additionalProperties"))
  {
    return false;
  }

  if (!propertySchema.contains("type") || !propertySchema["type"].is_string())
  {
    return false;
  }

  const std::string type = propertySchema["type"].as<std::string>();
  return type == "string" || type == "integer" || type == "number" || type == "boolean";
}

auto validateFormRequestedSchemaObject(const jsonrpc::JsonValue &requestedSchema) -> std::optional<std::string>
{
  if (!requestedSchema.is_object())
  {
    return "elicitation/create form mode requires object params.requestedSchema";
  }

  if (!requestedSchema.contains("type") || !requestedSchema["type"].is_string() || requestedSchema["type"].as<std::string>() != "object")
  {
    return "elicitation/create form mode requires requestedSchema.type to be 'object'";
  }

  if (!requestedSchema.contains("properties") || !requestedSchema["properties"].is_object())
  {
    return "elicitation/create form mode requires requestedSchema.properties to be an object";
  }

  for (const auto &property : requestedSchema["properties"].object_range())
  {
    if (!validateFormSchemaPrimitiveProperty(property.value()))
    {
      return "elicitation/create form mode only supports flat primitive properties";
    }
  }

  if (requestedSchema.contains("required"))
  {
    if (!requestedSchema["required"].is_array())
    {
      return "elicitation/create form mode requires requestedSchema.required to be an array when present";
    }

    for (const auto &requiredEntry : requestedSchema["required"].array_range())
    {
      if (!requiredEntry.is_string())
      {
        return "elicitation/create form mode requires requestedSchema.required entries to be strings";
      }
    }
  }

  return std::nullopt;
}

auto validateFormRequestedSchema(const jsonrpc::JsonValue &params) -> std::optional<std::string>
{
  if (!params.is_object() || !params.contains("requestedSchema") || !params["requestedSchema"].is_object())
  {
    return "elicitation/create form mode requires object params.requestedSchema";
  }

  return validateFormRequestedSchemaObject(params["requestedSchema"]);
}

static auto validateFormContentValue(const jsonrpc::JsonValue &value) -> bool
{
  return value.is_string() || value.is_int64() || value.is_uint64() || value.is_double() || value.is_bool();
}

auto validateFormResultContent(const jsonrpc::JsonValue &content) -> bool
{
  if (!content.is_object())
  {
    return false;
  }

  return std::all_of(content.object_range().begin(), content.object_range().end(), [](const auto &property) -> bool { return validateFormContentValue(property.value()); });
}

auto validateFormResultContentAgainstSchema(const jsonrpc::JsonValue &requestedSchema, const jsonrpc::JsonValue &content) -> std::optional<std::string>
{
  const schema::ValidationResult validationResult = schema::Validator::validateInstanceAgainstSchema(requestedSchema, content);
  if (!validationResult.valid)
  {
    return schema::formatDiagnostics(validationResult);
  }

  return std::nullopt;
}

static auto containsAsciiWhitespaceOrControl(std::string_view value) -> bool
{
  return std::any_of(value.begin(),
                     value.end(),
                     [](char character) -> bool
                     {
                       const auto unsignedCharacter = static_cast<unsigned char>(character);
                       return std::isspace(unsignedCharacter) != 0 || std::iscntrl(unsignedCharacter) != 0;
                     });
}

static auto equalsAsciiIgnoreCase(std::string_view left, std::string_view right) noexcept -> bool
{
  if (left.size() != right.size())
  {
    return false;
  }

  for (std::size_t index = 0; index < left.size(); ++index)
  {
    const auto lhs = static_cast<unsigned char>(left[index]);
    const auto rhs = static_cast<unsigned char>(right[index]);
    if (std::tolower(lhs) != std::tolower(rhs))
    {
      return false;
    }
  }

  return true;
}

static auto isValidPort(std::string_view portText) -> bool
{
  if (portText.empty())
  {
    return false;
  }

  std::uint32_t port = 0;
  for (const char character : portText)
  {
    const auto unsignedCharacter = static_cast<unsigned char>(character);
    if (std::isdigit(unsignedCharacter) == 0)
    {
      return false;
    }

    port = (port * kDecimalBase) + static_cast<std::uint32_t>(character - '0');
    if (port > kMaxValidPort)
    {
      return false;
    }
  }

  return true;
}

auto isValidAbsoluteUrlForElicitation(std::string_view url) -> bool
{
  if (url.empty() || containsAsciiWhitespaceOrControl(url))
  {
    return false;
  }

  const std::size_t schemeSeparator = url.find("://");
  if (schemeSeparator == std::string_view::npos || schemeSeparator == 0)
  {
    return false;
  }

  const std::string_view scheme = url.substr(0, schemeSeparator);
  if (!equalsAsciiIgnoreCase(scheme, "http") && !equalsAsciiIgnoreCase(scheme, "https"))
  {
    return false;
  }

  const std::size_t authorityStart = schemeSeparator + 3;
  std::size_t authorityEnd = url.find_first_of("/?#", authorityStart);
  if (authorityEnd == std::string_view::npos)
  {
    authorityEnd = url.size();
  }

  const std::string_view authority = url.substr(authorityStart, authorityEnd - authorityStart);
  if (authority.empty() || authority.find('@') != std::string_view::npos)
  {
    return false;
  }

  if (authority.front() == '[')
  {
    const std::size_t closingBracket = authority.find(']');
    if (closingBracket == std::string_view::npos || closingBracket <= 1)
    {
      return false;
    }

    const std::string_view remainder = authority.substr(closingBracket + 1);
    if (remainder.empty())
    {
      return true;
    }

    if (remainder.front() != ':')
    {
      return false;
    }

    return isValidPort(remainder.substr(1));
  }

  if (authority.find('[') != std::string_view::npos || authority.find(']') != std::string_view::npos)
  {
    return false;
  }

  const std::size_t firstColon = authority.find(':');
  const std::size_t lastColon = authority.rfind(':');
  if (firstColon == std::string_view::npos)
  {
    return !authority.empty();
  }

  if (firstColon != lastColon)
  {
    return false;
  }

  const std::string_view host = authority.substr(0, firstColon);
  const std::string_view port = authority.substr(firstColon + 1);
  if (host.empty())
  {
    return false;
  }

  return isValidPort(port);
}

static auto contentType(const jsonrpc::JsonValue &contentBlock) -> std::optional<std::string>
{
  if (!contentBlock.is_object() || !contentBlock.contains("type") || !contentBlock["type"].is_string())
  {
    return std::nullopt;
  }

  return contentBlock["type"].as<std::string>();
}

static auto enumerateContentBlocks(const jsonrpc::JsonValue &content, const std::function<void(const jsonrpc::JsonValue &)> &visitor) -> bool
{
  if (content.is_object())
  {
    visitor(content);
    return true;
  }

  if (content.is_array())
  {
    for (const auto &contentBlock : content.array_range())
    {
      visitor(contentBlock);
    }

    return true;
  }

  return false;
}

static auto messageContainsOnlyToolResults(const jsonrpc::JsonValue &message) -> bool
{
  if (!message.is_object() || !message.contains("content"))
  {
    return false;
  }

  bool hasAtLeastOneToolResult = false;
  bool hasNonToolResult = false;
  const bool contentWasEnumerable = enumerateContentBlocks(message["content"],
                                                           [&hasAtLeastOneToolResult, &hasNonToolResult](const jsonrpc::JsonValue &contentBlock) -> void
                                                           {
                                                             const auto blockType = contentType(contentBlock);
                                                             if (!blockType.has_value())
                                                             {
                                                               hasNonToolResult = true;
                                                               return;
                                                             }

                                                             if (*blockType == "tool_result")
                                                             {
                                                               hasAtLeastOneToolResult = true;
                                                             }
                                                             else
                                                             {
                                                               hasNonToolResult = true;
                                                             }
                                                           });

  return contentWasEnumerable && hasAtLeastOneToolResult && !hasNonToolResult;
}

static auto collectToolUseIds(const jsonrpc::JsonValue &message) -> std::vector<std::string>
{
  std::vector<std::string> toolUseIds;
  if (!message.is_object() || !message.contains("content"))
  {
    return toolUseIds;
  }

  static_cast<void>(enumerateContentBlocks(message["content"],
                                           [&toolUseIds](const jsonrpc::JsonValue &contentBlock) -> void
                                           {
                                             const auto blockType = contentType(contentBlock);
                                             if (!blockType.has_value() || *blockType != "tool_use")
                                             {
                                               return;
                                             }

                                             if (!contentBlock.contains("id") || !contentBlock["id"].is_string())
                                             {
                                               toolUseIds.emplace_back();
                                               return;
                                             }

                                             toolUseIds.push_back(contentBlock["id"].as<std::string>());
                                           }));

  return toolUseIds;
}

static auto collectToolResultIds(const jsonrpc::JsonValue &message) -> std::vector<std::string>
{
  std::vector<std::string> toolResultIds;
  if (!messageContainsOnlyToolResults(message))
  {
    return toolResultIds;
  }

  static_cast<void>(enumerateContentBlocks(message["content"],
                                           [&toolResultIds](const jsonrpc::JsonValue &contentBlock) -> void
                                           {
                                             if (!contentBlock.contains("toolUseId") || !contentBlock["toolUseId"].is_string())
                                             {
                                               toolResultIds.emplace_back();
                                               return;
                                             }

                                             toolResultIds.push_back(contentBlock["toolUseId"].as<std::string>());
                                           }));

  return toolResultIds;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex semantic validation required by MCP spec
static auto hasBalancedToolUseSequence(const jsonrpc::JsonValue &messages) -> bool
{
  if (!messages.is_array())
  {
    return false;
  }

  for (std::size_t index = 0; index < messages.size(); ++index)
  {
    const auto &message = messages[index];
    if (!message.is_object() || !message.contains("role") || !message["role"].is_string())
    {
      return false;
    }

    const std::string role = message["role"].as<std::string>();
    const auto toolUseIds = collectToolUseIds(message);
    const bool hasToolUses = !toolUseIds.empty();
    const bool hasToolResults = messageContainsOnlyToolResults(message);

    if (role == "user" && hasToolResults)
    {
      if (index == 0)
      {
        return false;
      }

      const auto &previousMessage = messages[index - 1];
      if (!previousMessage.is_object() || !previousMessage.contains("role") || !previousMessage["role"].is_string() || previousMessage["role"].as<std::string>() != "assistant")
      {
        return false;
      }

      const auto previousToolUseIds = collectToolUseIds(previousMessage);
      if (previousToolUseIds.empty())
      {
        return false;
      }

      const auto toolResultIds = collectToolResultIds(message);
      if (toolResultIds.size() != previousToolUseIds.size())
      {
        return false;
      }

      std::vector<std::string> sortedToolUseIds = previousToolUseIds;
      std::vector<std::string> sortedToolResultIds = toolResultIds;
      std::sort(sortedToolUseIds.begin(), sortedToolUseIds.end());
      std::sort(sortedToolResultIds.begin(), sortedToolResultIds.end());
      if (sortedToolUseIds != sortedToolResultIds)
      {
        return false;
      }
    }

    if (role == "assistant" && hasToolUses)
    {
      if (index + 1 >= messages.size())
      {
        return false;
      }

      const auto &nextMessage = messages[index + 1];
      if (!nextMessage.is_object() || !nextMessage.contains("role") || !nextMessage["role"].is_string() || nextMessage["role"].as<std::string>() != "user")
      {
        return false;
      }

      if (!messageContainsOnlyToolResults(nextMessage))
      {
        return false;
      }
    }
  }

  return true;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex semantic validation required by MCP spec
auto validateSamplingRequestSemantics(bool samplingToolsEnabled, const jsonrpc::JsonValue &params) -> std::optional<std::string>
{
  if (!params.is_object())
  {
    return "sampling/createMessage requires object params";
  }

  if (!params.contains("messages") || !params["messages"].is_array())
  {
    return "sampling/createMessage requires array params.messages";
  }

  if ((params.contains("tools") || params.contains("toolChoice")) && !samplingToolsEnabled)
  {
    return "sampling/createMessage tools and toolChoice require negotiated sampling.tools capability";
  }

  for (const auto &message : params["messages"].array_range())
  {
    if (!message.is_object() || !message.contains("role") || !message["role"].is_string())
    {
      return "sampling/createMessage messages must include string role";
    }

    const std::string role = message["role"].as<std::string>();
    if (role != "user" && role != "assistant")
    {
      return "sampling/createMessage messages must use role 'user' or 'assistant'";
    }

    if (role == "user" && message.contains("content") && !messageContainsOnlyToolResults(message))
    {
      bool hasToolResult = false;
      static_cast<void>(enumerateContentBlocks(message["content"],
                                               [&hasToolResult](const jsonrpc::JsonValue &contentBlock) -> void
                                               {
                                                 const auto blockType = contentType(contentBlock);
                                                 if (blockType.has_value() && *blockType == "tool_result")
                                                 {
                                                   hasToolResult = true;
                                                 }
                                               }));

      if (hasToolResult)
      {
        return "sampling/createMessage user messages with tool_result must contain only tool_result blocks";
      }
    }
  }

  if (!hasBalancedToolUseSequence(params["messages"]))
  {
    return "sampling/createMessage tool_use and tool_result blocks must be balanced in sequence";
  }

  return std::nullopt;
}

static auto modernMcpSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator validator = schema::Validator::loadPinnedMcpSchemaForRevision(sdk::kProtocolVersion20260728);
  return validator;
}

auto validateModernElicitResultSchema(const jsonrpc::JsonValue &result) -> std::optional<std::string>
{
  const schema::ValidationResult validationResult = modernMcpSchemaValidator().validateInstance(result, "ElicitResult");
  if (!validationResult.valid)
  {
    return schema::formatDiagnostics(validationResult);
  }

  return std::nullopt;
}

auto validateModernCreateMessageResultSchema(const jsonrpc::JsonValue &result) -> std::optional<std::string>
{
  const schema::ValidationResult validationResult = modernMcpSchemaValidator().validateInstance(result, "CreateMessageResult");
  if (!validationResult.valid)
  {
    return schema::formatDiagnostics(validationResult);
  }

  return std::nullopt;
}

auto isFileUri(std::string_view uri) noexcept -> bool
{
  static constexpr std::string_view kFileUriPrefix = "file://";
  return uri.size() >= kFileUriPrefix.size() && uri.compare(0, kFileUriPrefix.size(), kFileUriPrefix) == 0;
}

}  // namespace mcp::detail

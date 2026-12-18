#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/server/detail/helpers.hpp"

#include "mcp/detail/base64url.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/meta_keys.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/mrtr/codec.hpp"
#include "mcp/schema/validation_diagnostic.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/errors.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/log_level.hpp"
#include "mcp/server/tool_call_context.hpp"
#include "mcp/server/tool_call_error.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/server/tool_handler.hpp"
#include "mcp/server/tool_task_context.hpp"

namespace mcp::server::detail
{

constexpr std::uint32_t kBase64Shift18 = 18U;
constexpr std::uint32_t kBase64Shift16 = 16U;
constexpr std::uint32_t kBase64Shift12 = 12U;
constexpr std::uint32_t kBase64Shift8 = 8U;
constexpr std::uint32_t kBase64Shift6 = 6U;
constexpr std::uint32_t kBase64Mask6Bit = 0x3FU;
constexpr std::uint32_t kBase64Mask8Bit = 0xFFU;

constexpr std::uint32_t kBase64LowercaseOffset = 26U;
constexpr std::uint32_t kBase64DigitOffset = 52U;
constexpr std::uint32_t kBase64DashValue = 62U;
constexpr std::uint32_t kBase64UnderscoreValue = 63U;

constexpr int kLogLevelWeightDebug = 0;
constexpr int kLogLevelWeightInfo = 1;
constexpr int kLogLevelWeightNotice = 2;
constexpr int kLogLevelWeightWarning = 3;
constexpr int kLogLevelWeightError = 4;
constexpr int kLogLevelWeightCritical = 5;
constexpr int kLogLevelWeightAlert = 6;
constexpr int kLogLevelWeightEmergency = 7;

struct SchemaValidationResult
{
  bool valid = false;
  std::vector<schema::ValidationDiagnostic> diagnostics;
};

auto validateJsonInstanceAgainstSchema(const jsonrpc::JsonValue &schemaObject, const jsonrpc::JsonValue &instance, schema::ToolSchemaMode mode = schema::ToolSchemaMode::kLegacy)
  -> SchemaValidationResult;

constexpr std::array<std::pair<std::string_view, LogLevel>, 8> kLogLevelMappings {
  std::pair<std::string_view, LogLevel> {"debug", LogLevel::kDebug},
  std::pair<std::string_view, LogLevel> {"info", LogLevel::kInfo},
  std::pair<std::string_view, LogLevel> {"notice", LogLevel::kNotice},
  std::pair<std::string_view, LogLevel> {"warning", LogLevel::kWarning},
  std::pair<std::string_view, LogLevel> {"error", LogLevel::kError},
  std::pair<std::string_view, LogLevel> {"critical", LogLevel::kCritical},
  std::pair<std::string_view, LogLevel> {"alert", LogLevel::kAlert},
  std::pair<std::string_view, LogLevel> {"emergency", LogLevel::kEmergency},
};

auto makeReadyResponseFuture(jsonrpc::Response response) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

auto makePingResponse(const jsonrpc::RequestId &requestId) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

auto makeMethodNotFoundResponse(const jsonrpc::RequestId &requestId, std::string_view method) -> jsonrpc::Response
{
  const std::string message = "Method '" + std::string(method) + "' is not available for the negotiated server capabilities.";
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, message), requestId);
}

auto makeInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message, std::optional<jsonrpc::JsonValue> data) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::move(data), std::move(message)), requestId);
}

auto parseToolTaskSupport(const ToolDefinition &definition) -> ToolTaskSupport
{
  if (!definition.execution.has_value() || !definition.execution->is_object() || !definition.execution->contains("taskSupport")
      || !(*definition.execution)["taskSupport"].is_string())
  {
    return ToolTaskSupport::kForbidden;
  }

  const std::string taskSupport = (*definition.execution)["taskSupport"].as<std::string>();
  if (taskSupport == "optional")
  {
    return ToolTaskSupport::kOptional;
  }

  if (taskSupport == "required")
  {
    return ToolTaskSupport::kRequired;
  }

  return ToolTaskSupport::kForbidden;
}

auto makeResourceNotFoundResponse(const jsonrpc::RequestContext &context, const jsonrpc::RequestId &requestId, const std::string &uri) -> jsonrpc::Response
{
  jsonrpc::JsonValue data = jsonrpc::JsonValue::object();
  data["uri"] = uri;
  const auto code = context.protocolVersion == sdk::kProtocolVersion20260728 ? JsonRpcErrorCode::kResourceNotFoundModern : JsonRpcErrorCode::kResourceNotFound;
  return jsonrpc::makeErrorResponse(jsonrpc::makeJsonRpcError(code, "Resource not found", std::move(data)), requestId);
}

auto sessionKeyForContext(const jsonrpc::RequestContext &context) -> std::string
{
  return context.sessionId.value_or(std::string {});
}

auto encodeStandardBase64(std::string_view bytes) -> std::string
{
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

  std::string encoded;
  encoded.reserve(((bytes.size() + 2) / 3) * 4);

  std::size_t index = 0;
  while (index + 3 <= bytes.size())
  {
    const std::uint32_t chunk = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << kBase64Shift16)
      | (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 1])) << kBase64Shift8) | static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 2]));

    encoded.push_back(alphabet[(chunk >> kBase64Shift18) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[(chunk >> kBase64Shift12) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[(chunk >> kBase64Shift6) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[chunk & kBase64Mask6Bit]);
    index += 3;
  }

  const std::size_t remaining = bytes.size() - index;
  if (remaining == 1)
  {
    const std::uint32_t chunk = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << kBase64Shift16;
    encoded.push_back(alphabet[(chunk >> kBase64Shift18) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[(chunk >> kBase64Shift12) & kBase64Mask6Bit]);
    encoded.push_back('=');
    encoded.push_back('=');
  }
  else if (remaining == 2)
  {
    const std::uint32_t chunk = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index])) << kBase64Shift16)
      | (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[index + 1])) << kBase64Shift8);
    encoded.push_back(alphabet[(chunk >> kBase64Shift18) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[(chunk >> kBase64Shift12) & kBase64Mask6Bit]);
    encoded.push_back(alphabet[(chunk >> kBase64Shift6) & kBase64Mask6Bit]);
    encoded.push_back('=');
  }

  return encoded;
}

auto makeTextContentBlock(std::string_view text) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue content = jsonrpc::JsonValue::array();
  jsonrpc::JsonValue textBlock = jsonrpc::JsonValue::object();
  textBlock["type"] = "text";
  textBlock["text"] = text;
  content.push_back(std::move(textBlock));
  return content;
}

auto makeSchemaValidationErrorResult(std::string_view message, const std::vector<schema::ValidationDiagnostic> &diagnostics) -> mcp::server::CallToolResult
{
  mcp::server::CallToolResult result;
  result.content = makeTextContentBlock(message);
  result.isError = true;

  if (!diagnostics.empty())
  {
    jsonrpc::JsonValue metadata = jsonrpc::JsonValue::object();
    jsonrpc::JsonValue diagnosticArray = jsonrpc::JsonValue::array();
    for (const auto &diagnostic : diagnostics)
    {
      jsonrpc::JsonValue entry = jsonrpc::JsonValue::object();
      entry["instanceLocation"] = diagnostic.instanceLocation;
      entry["evaluationPath"] = diagnostic.evaluationPath;
      entry["schemaLocation"] = diagnostic.schemaLocation;
      entry["error"] = diagnostic.message;
      diagnosticArray.push_back(std::move(entry));
    }

    metadata["validationErrors"] = std::move(diagnosticArray);
    result.metadata = std::move(metadata);
  }

  return result;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - One switch over the input request kinds.
auto filterInputRequestsByClientCapabilities(const mcp::mrtr::InputRequests &requests,
                                             const std::optional<jsonrpc::JsonValue> &clientCapabilities,
                                             mcp::mrtr::InputRequests &kept,
                                             jsonrpc::JsonValue &requiredCapabilities) -> bool
{
  mcp::mrtr::ClientCapabilityKinds kinds;
  mcp::mrtr::parseClientCapabilityKinds(clientCapabilities.value_or(jsonrpc::JsonValue::object()), kinds);

  requiredCapabilities = jsonrpc::JsonValue::object();
  bool wellFormed = true;
  for (const auto &[key, value] : requests)
  {
    mcp::mrtr::InputRequestKind kind = mcp::mrtr::InputRequestKind::kOther;
    std::string error;
    if (!mcp::mrtr::classifyInputRequest(value, &kind, &error) || kind == mcp::mrtr::InputRequestKind::kOther)
    {
      wellFormed = false;
      continue;
    }

    // requiredCapabilities is a ClientCapabilities object naming what is
    // missing (2026-07-28 MissingRequiredClientCapabilityError).
    switch (kind)
    {
      case mcp::mrtr::InputRequestKind::kElicit:
      {
        mcp::mrtr::ElicitRequest elicit;
        const bool urlMode = mcp::mrtr::parseElicitRequest(value, elicit, &error) && elicit.mode == mcp::mrtr::ElicitationMode::kUrl;
        if (mcp::mrtr::supportsInputRequest(kind, kinds)
            && mcp::mrtr::supportsElicitationMode(urlMode ? mcp::mrtr::ElicitationMode::kUrl : mcp::mrtr::ElicitationMode::kForm, kinds))
        {
          kept.emplace(key, value);
          break;
        }

        if (!requiredCapabilities.contains("elicitation"))
        {
          requiredCapabilities["elicitation"] = jsonrpc::JsonValue::object();
        }
        requiredCapabilities["elicitation"][urlMode ? "url" : "form"] = jsonrpc::JsonValue::object();
        break;
      }
      case mcp::mrtr::InputRequestKind::kSampling:
      case mcp::mrtr::InputRequestKind::kRoots:
        if (mcp::mrtr::supportsInputRequest(kind, kinds))
        {
          kept.emplace(key, value);
        }
        else
        {
          requiredCapabilities[kind == mcp::mrtr::InputRequestKind::kSampling ? "sampling" : "roots"] = jsonrpc::JsonValue::object();
        }
        break;
      case mcp::mrtr::InputRequestKind::kOther:
        break;
    }
  }

  return wellFormed;
}

auto makeMissingInputCapabilityError(jsonrpc::JsonValue requiredCapabilities) -> JsonRpcError
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["requiredCapabilities"] = std::move(requiredCapabilities);
  return jsonrpc::makeMissingRequiredClientCapabilityError(std::move(errorData), "Tool requires client input capabilities not declared by the client");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto makeToolCallResponse(const jsonrpc::RequestContext &context,
                          const jsonrpc::RequestId &requestId,
                          const std::string &toolName,
                          const ToolDefinition &definition,
                          CallToolResult result) -> jsonrpc::Response
{
  const schema::ToolSchemaMode schemaMode = schema::toolSchemaModeForProtocolVersion(context.protocolVersion);

  if (result.inputRequired.has_value())
  {
    // Multi round-trip requests exist only on the 2026-07-28+ protocol.
    if (schemaMode != schema::ToolSchemaMode::kModern)
    {
      result.content = detail::makeTextContentBlock("Tool requested additional input, but the peer protocol revision does not support multi round-trip requests");
      result.isError = true;
      result.inputRequired.reset();
    }
    else
    {
      mcp::mrtr::InputRequiredResult inputRequired = std::move(*result.inputRequired);
      if (inputRequired.inputRequests.has_value())
      {
        mcp::mrtr::InputRequests kept;
        jsonrpc::JsonValue requiredCapabilities;
        if (!filterInputRequestsByClientCapabilities(*inputRequired.inputRequests, context.clientCapabilities, kept, requiredCapabilities))
        {
          return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Tool produced a malformed input request"), requestId);
        }

        if (!requiredCapabilities.empty())
        {
          // Spec requirement: a server MUST NOT send inputRequests the client
          // did not declare support for. All-or-nothing: fail with -32021
          // rather than send a partial map the client cannot fulfill.
          return jsonrpc::makeErrorResponse(makeMissingInputCapabilityError(std::move(requiredCapabilities)), requestId);
        }
        inputRequired.inputRequests = std::move(kept);
      }

      if (!inputRequired.inputRequests.has_value() && !inputRequired.requestState.has_value())
      {
        return detail::makeInvalidParamsResponse(requestId, "Tool produced an input_required result without inputRequests or requestState");
      }

      jsonrpc::SuccessResponse response;
      response.id = requestId;
      mcp::mrtr::serializeInputRequiredResult(inputRequired, response.result);
      return response;
    }
  }

  if (!result.content.is_array())
  {
    result.content = detail::makeTextContentBlock("Tool returned invalid content payload");
    result.isError = true;
  }

  if (definition.outputSchema.has_value())
  {
    if (!result.structuredContent.has_value())
    {
      result.content = detail::makeTextContentBlock(schemaMode == schema::ToolSchemaMode::kLegacy ? "Tool output schema requires structuredContent object"
                                                                                                  : "Tool output schema requires structuredContent");
      result.isError = true;
    }
    else if (schemaMode == schema::ToolSchemaMode::kLegacy && !result.structuredContent->is_object())
    {
      result.content = detail::makeTextContentBlock("Tool output schema requires structuredContent object");
      result.isError = true;
    }
    else
    {
      const detail::SchemaValidationResult outputValidation = detail::validateJsonInstanceAgainstSchema(*definition.outputSchema, *result.structuredContent, schemaMode);
      if (!outputValidation.valid)
      {
        const CallToolResult validationError = detail::makeSchemaValidationErrorResult("Tool output validation failed for '" + toolName + "'", outputValidation.diagnostics);
        result.content = validationError.content;
        result.metadata = validationError.metadata;
        result.structuredContent.reset();
        result.isError = true;
      }
    }
  }

  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = jsonrpc::JsonValue::object();
  response.result["content"] = result.content;
  if (result.structuredContent.has_value())
  {
    response.result["structuredContent"] = *result.structuredContent;
  }
  if (result.metadata.has_value())
  {
    response.result["_meta"] = *result.metadata;
  }
  if (result.isError)
  {
    response.result["isError"] = true;
  }

  return response;
}

auto invokeToolTaskWork(const ToolTaskWork &work, ToolTaskContext &taskContext) -> CallToolResult
{
  try
  {
    if (!work)
    {
      return CallToolResult::errorText("Tool execution failed: the task has no work");
    }
    return work(taskContext);
  }
  catch (const ToolCallError &)
  {
    throw;
  }
  catch (const std::exception &exception)
  {
    return CallToolResult::errorText(std::string("Tool execution failed: ") + exception.what());
  }
  catch (...)
  {
    return CallToolResult::errorText("Tool execution failed: unknown error");
  }
}

auto validateToolArguments(const jsonrpc::RequestContext &context,
                           const jsonrpc::RequestId &requestId,
                           const std::string &toolName,
                           const ToolDefinition &definition,
                           const jsonrpc::JsonValue &arguments) -> std::optional<jsonrpc::Response>
{
  const schema::ToolSchemaMode schemaMode = schema::toolSchemaModeForProtocolVersion(context.protocolVersion);
  const detail::SchemaValidationResult inputValidation = detail::validateJsonInstanceAgainstSchema(definition.inputSchema, arguments, schemaMode);
  if (inputValidation.valid)
  {
    return std::nullopt;
  }

  const CallToolResult validationError = detail::makeSchemaValidationErrorResult("Tool input validation failed for '" + toolName + "'", inputValidation.diagnostics);

  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = jsonrpc::JsonValue::object();
  response.result["content"] = validationError.content;
  if (validationError.metadata.has_value())
  {
    response.result["_meta"] = *validationError.metadata;
  }
  response.result["isError"] = true;
  return jsonrpc::Response {std::move(response)};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto executeToolCall(const jsonrpc::RequestContext &context,
                     const jsonrpc::RequestId &requestId,
                     const std::string &toolName,
                     const ToolDefinition &definition,
                     const ToolHandler &handler,
                     jsonrpc::JsonValue arguments,
                     std::optional<mcp::mrtr::InputResponses> inputResponses,
                     std::optional<mcp::mrtr::RequestState> requestState,
                     std::optional<ToolTaskLaunch> *taskLaunch) -> jsonrpc::Response
{
  if (std::optional<jsonrpc::Response> invalidArguments = validateToolArguments(context, requestId, toolName, definition, arguments); invalidArguments.has_value())
  {
    return std::move(*invalidArguments);
  }

  CallToolResult result;
  try
  {
    ToolCallContext callContext;
    callContext.requestContext = context;
    callContext.toolName = toolName;
    callContext.arguments = arguments;
    callContext.inputResponses = std::move(inputResponses);
    callContext.requestState = std::move(requestState);
    callContext.taskCreationAllowed = taskLaunch != nullptr;
    result = handler(callContext);
  }
  catch (const ToolCallError &error)
  {
    return jsonrpc::makeErrorResponse(error.error(), requestId);
  }
  catch (const std::exception &exception)
  {
    result = CallToolResult {};
    result.content = detail::makeTextContentBlock(std::string("Tool execution failed: ") + exception.what());
    result.isError = true;
  }
  catch (...)
  {
    result = CallToolResult {};
    result.content = detail::makeTextContentBlock("Tool execution failed: unknown error");
    result.isError = true;
  }

  if (result.task.has_value())
  {
    if (taskLaunch != nullptr)
    {
      // The caller creates the task and answers with CreateTaskResult.
      *taskLaunch = std::move(result.task);
      jsonrpc::SuccessResponse placeholder;
      placeholder.id = requestId;
      placeholder.result = jsonrpc::JsonValue::object();
      return placeholder;
    }

    // No task may be created for this request: the work runs inline.
    const ToolTaskLaunch launch = std::move(*result.task);
    ToolTaskContext inlineContext(std::string {}, context, toolName, std::move(arguments), nullptr);
    try
    {
      result = invokeToolTaskWork(launch.work, inlineContext);
    }
    catch (const ToolCallError &error)
    {
      return jsonrpc::makeErrorResponse(error.error(), requestId);
    }
    result.task.reset();
  }

  return makeToolCallResponse(context, requestId, toolName, definition, std::move(result));
}

auto validateJsonInstanceAgainstSchema(const jsonrpc::JsonValue &schemaObject, const jsonrpc::JsonValue &instance, schema::ToolSchemaMode mode) -> SchemaValidationResult
{
  SchemaValidationResult result;

  schema::SchemaValidationOptions options;
  options.mode = mode;

  const schema::ValidationResult validationResult = schema::Validator::validateInstanceAgainstSchema(schemaObject, instance, options);

  result.valid = validationResult.valid;
  result.diagnostics = validationResult.diagnostics;
  return result;
}

// Never destroyed: while the process exits, a tool validates against schemas
// compiled before while the bounded compiled-schema cache still holds them. A
// schema the cache has evicted, like one never compiled, needs a compile, which
// is refused once the schema library's statics are being destroyed.
auto mcpSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator *const validator = std::make_unique<const schema::Validator>(schema::Validator::loadPinnedMcpSchema()).release();
  return *validator;
}

auto makeLifecycleRejectedResponse(const jsonrpc::RequestId &requestId, std::string_view method) -> jsonrpc::Response
{
  const std::string message = "Method '" + std::string(method) + "' is not valid before initialization completes.";
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, message), requestId);
}

auto defaultServerInfo() -> lifecycle::session::Implementation
{
  return {std::string(detail::kDefaultServerName), std::string(kSdkVersion)};
}

auto endpointToCursorLabel(ListEndpoint endpoint) -> std::string_view
{
  switch (endpoint)
  {
    case ListEndpoint::kTools:
      return "tools";
    case ListEndpoint::kResources:
      return "resources";
    case ListEndpoint::kResourceTemplates:
      return "resource_templates";
    case ListEndpoint::kPrompts:
      return "prompts";
    case ListEndpoint::kTasks:
      return "tasks";
  }

  throw std::invalid_argument("Unsupported list endpoint");
}

auto isValidCursorChar(char value) -> bool
{
  return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '-' || value == '_';
}

auto encodeCursorPayload(std::string_view payload) -> std::string
{
  return ::mcp::detail::encodeBase64UrlNoPad(payload);
}

auto decodeCursorPayload(std::string_view encoded) -> std::optional<std::string>
{
  return ::mcp::detail::decodeBase64UrlNoPad(encoded);
}

auto makePaginationCursor(ListEndpoint endpoint, std::size_t startIndex) -> std::string
{
  const std::string payload = std::string(kCursorPrefix) + std::string(endpointToCursorLabel(endpoint)) + ":" + std::to_string(startIndex);
  return encodeCursorPayload(payload);
}

auto parsePaginationCursor(ListEndpoint endpoint, std::string_view cursor) -> std::optional<std::size_t>
{
  if (cursor.empty())
  {
    return std::nullopt;
  }

  if (!std::all_of(cursor.begin(), cursor.end(), isValidCursorChar))
  {
    return std::nullopt;
  }

  const auto decoded = decodeCursorPayload(cursor);
  if (!decoded.has_value())
  {
    return std::nullopt;
  }

  const std::string expectedPrefix = std::string(kCursorPrefix) + std::string(endpointToCursorLabel(endpoint)) + ":";
  if (decoded->rfind(expectedPrefix, 0) != 0)
  {
    return std::nullopt;
  }

  const std::string indexText = decoded->substr(expectedPrefix.size());
  if (indexText.empty())
  {
    return std::nullopt;
  }

  std::size_t consumed = 0;
  std::uint64_t parsedIndex = 0;
  try
  {
    parsedIndex = std::stoull(indexText, &consumed);
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }

  if (consumed != indexText.size() || parsedIndex > std::numeric_limits<std::size_t>::max())
  {
    return std::nullopt;
  }

  return static_cast<std::size_t>(parsedIndex);
}

auto logLevelToString(LogLevel level) -> std::string_view
{
  for (const auto &[name, mappedLevel] : kLogLevelMappings)
  {
    if (mappedLevel == level)
    {
      return name;
    }
  }

  return "debug";
}

auto parseLogLevel(std::string_view level) -> std::optional<LogLevel>
{
  for (const auto &[name, mappedLevel] : kLogLevelMappings)
  {
    if (level == name)
    {
      return mappedLevel;
    }
  }

  return std::nullopt;
}

auto logLevelWeight(LogLevel level) -> int
{
  switch (level)
  {
    case LogLevel::kDebug:
      return kLogLevelWeightDebug;
    case LogLevel::kInfo:
      return kLogLevelWeightInfo;
    case LogLevel::kNotice:
      return kLogLevelWeightNotice;
    case LogLevel::kWarning:
      return kLogLevelWeightWarning;
    case LogLevel::kError:
      return kLogLevelWeightError;
    case LogLevel::kCritical:
      return kLogLevelWeightCritical;
    case LogLevel::kAlert:
      return kLogLevelWeightAlert;
    case LogLevel::kEmergency:
      return kLogLevelWeightEmergency;
  }

  return kLogLevelWeightDebug;
}

auto capabilityForMethod(std::string_view method) -> std::optional<std::string_view>
{
  if (method == "tools/list" || method == "tools/call")
  {
    return "tools";
  }

  if (method == "resources/list" || method == "resources/read" || method == "resources/templates/list" || method == "resources/subscribe" || method == "resources/unsubscribe")
  {
    return "resources";
  }

  if (method == "prompts/list" || method == "prompts/get")
  {
    return "prompts";
  }

  if (method == "completion/complete")
  {
    return "completions";
  }

  if (method == "logging/setLevel")
  {
    return "logging";
  }

  if (method == "tasks/get" || method == "tasks/result" || method == "tasks/list" || method == "tasks/cancel" || method == "tasks/update")
  {
    return "tasks";
  }

  return std::nullopt;
}

auto endpointName(ListEndpoint endpoint) -> std::string_view
{
  switch (endpoint)
  {
    case ListEndpoint::kTools:
      return "tools";
    case ListEndpoint::kResources:
      return "resources";
    case ListEndpoint::kResourceTemplates:
      return "resource_templates";
    case ListEndpoint::kPrompts:
      return "prompts";
    case ListEndpoint::kTasks:
      return "tasks";
  }

  return "unknown";
}

auto validateParamsObject(const jsonrpc::Request &request, std::string_view methodName) -> std::optional<jsonrpc::Response>
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, std::string(methodName) + " requires params object");
  }
  return std::nullopt;
}

auto parseModernRequestMeta(const std::optional<jsonrpc::JsonValue> &params) -> ModernRequestMeta
{
  ModernRequestMeta meta;
  if (!params.has_value() || !params->is_object() || !params->contains("_meta") || !(*params)["_meta"].is_object())
  {
    return meta;
  }

  const jsonrpc::JsonValue &metaJson = (*params)["_meta"];
  if (!metaJson.contains(mcp::jsonrpc::meta::kProtocolVersionKey) || !metaJson[mcp::jsonrpc::meta::kProtocolVersionKey].is_string())
  {
    return meta;
  }

  meta.present = true;
  meta.protocolVersion = metaJson[mcp::jsonrpc::meta::kProtocolVersionKey].as<std::string>();

  if (metaJson.contains(mcp::jsonrpc::meta::kClientCapabilitiesKey) &&
      metaJson[mcp::jsonrpc::meta::kClientCapabilitiesKey].is_object())
  {
    meta.validCapabilities = true;
    meta.clientCapabilities = metaJson[mcp::jsonrpc::meta::kClientCapabilitiesKey];
  }

  if (metaJson.contains(mcp::jsonrpc::meta::kClientInfoKey) && metaJson[mcp::jsonrpc::meta::kClientInfoKey].is_object())
  {
    meta.clientInfo = metaJson[mcp::jsonrpc::meta::kClientInfoKey];
  }

  if (metaJson.contains(mcp::jsonrpc::meta::kLogLevelKey))
  {
    const jsonrpc::JsonValue &logLevelJson = metaJson[mcp::jsonrpc::meta::kLogLevelKey];
    if (logLevelJson.is_string())
    {
      const std::string level = logLevelJson.as<std::string>();
      if (parseLogLevel(level).has_value())
      {
        meta.logLevel = level;
      }
      else
      {
        meta.validLogLevel = false;
      }
    }
    else
    {
      meta.validLogLevel = false;
    }
  }

  return meta;
}

auto isModernRequest(const std::optional<jsonrpc::JsonValue> &params) -> bool
{
  if (!params.has_value() || !params->is_object() || !params->contains("_meta") || !(*params)["_meta"].is_object())
  {
    return false;
  }

  const jsonrpc::JsonValue &metaJson = (*params)["_meta"];
  if (!metaJson.contains(mcp::jsonrpc::meta::kProtocolVersionKey) || !metaJson[mcp::jsonrpc::meta::kProtocolVersionKey].is_string())
  {
    return false;
  }

  return metaJson[mcp::jsonrpc::meta::kProtocolVersionKey].as_string_view() == mcp::sdk::kProtocolVersion20260728;
}

auto makeUnsupportedProtocolVersionResponse(const jsonrpc::RequestId &requestId, std::string_view requested) -> jsonrpc::Response
{
  const std::vector<std::string_view> supported(mcp::sdk::kSupportedProtocolVersions.begin(), mcp::sdk::kSupportedProtocolVersions.end());
  return jsonrpc::makeErrorResponse(jsonrpc::makeUnsupportedProtocolVersionError(requested, supported, std::nullopt), requestId);
}

auto isRemovedModernMethod(std::string_view method) -> bool
{
  // Methods removed from the 2026-07-28 revision, plus initialize, which is a
  // legacy-only method under the stateless protocol. Tasks moved to the
  // io.modelcontextprotocol/tasks extension: tasks/list and the blocking
  // tasks/result no longer exist in modern mode (tasks/get|cancel|update
  // remain and self-gate on the extension declaration).
  return method == kPingMethod || method == kLoggingSetLevelMethod || method == kResourcesSubscribeMethod || method == kResourcesUnsubscribeMethod || method == kInitializeMethod
    || method == kTasksListMethod || method == kTasksResultMethod;
}

auto isRemovedModernNotification(std::string_view method) -> bool
{
  return method == kInitializedNotificationMethod || method == kRootsListChangedNotificationMethod;
}

auto serializeServerCapabilitiesForDiscover(const lifecycle::session::ServerCapabilities &capabilities) -> jsoncons::json  // NOLINT(readability-function-cognitive-complexity)
{
  jsoncons::json capabilitiesJson = jsoncons::json::object();

  if (capabilities.experimental().has_value())
  {
    capabilitiesJson["experimental"] = *capabilities.experimental();
  }

  if (capabilities.logging().has_value())
  {
    capabilitiesJson["logging"] = jsoncons::json::object();
  }

  if (capabilities.completions().has_value())
  {
    capabilitiesJson["completions"] = jsoncons::json::object();
  }

  if (capabilities.prompts().has_value())
  {
    jsoncons::json promptsJson = jsoncons::json::object();
    if (capabilities.prompts()->listChanged)
    {
      promptsJson["listChanged"] = true;
    }

    capabilitiesJson["prompts"] = std::move(promptsJson);
  }

  if (capabilities.resources().has_value())
  {
    jsoncons::json resourcesJson = jsoncons::json::object();
    if (capabilities.resources()->subscribe)
    {
      resourcesJson["subscribe"] = true;
    }

    if (capabilities.resources()->listChanged)
    {
      resourcesJson["listChanged"] = true;
    }

    capabilitiesJson["resources"] = std::move(resourcesJson);
  }

  if (capabilities.tools().has_value())
  {
    jsoncons::json toolsJson = jsoncons::json::object();
    if (capabilities.tools()->listChanged)
    {
      toolsJson["listChanged"] = true;
    }

    capabilitiesJson["tools"] = std::move(toolsJson);
  }

  // TasksExtension: the tasks extension moved out of core. Advertise it
  // when configured via the modern `extensions` map OR the legacy `tasks`
  // capability (bridge). The general `extensions` map is emitted below.
  if (capabilities.tasks().has_value())
  {
    jsoncons::json extensionsJson = capabilitiesJson.contains("extensions") ? capabilitiesJson["extensions"] : jsoncons::json::object();
    if (!extensionsJson.is_object())
    {
      extensionsJson = jsoncons::json::object();
    }

    extensionsJson[kTasksExtensionIdentifier] = jsoncons::json::object();
    capabilitiesJson["extensions"] = std::move(extensionsJson);
  }

  // TasksExtension: emit the negotiated `extensions` map verbatim so a
  // server configured with `capabilities.extensions` (e.g. the tasks
  // extension without the legacy `tasks` capability) advertises it to
  // modern peers via server/discover.
  if (capabilities.extensions().has_value())
  {
    jsoncons::json extensionsJson = capabilitiesJson.contains("extensions") ? capabilitiesJson["extensions"] : jsoncons::json::object();
    if (!extensionsJson.is_object())
    {
      extensionsJson = jsoncons::json::object();
    }

    for (const auto &[identifier, settings] : *capabilities.extensions())
    {
      if (mcp::sdk::isValidExtensionIdentifier(identifier) && settings.is_object())
      {
        extensionsJson[identifier] = settings;
      }
    }

    if (!extensionsJson.empty())
    {
      capabilitiesJson["extensions"] = std::move(extensionsJson);
    }
  }

  return capabilitiesJson;
}

auto decorateModernSuccessResponse(jsonrpc::SuccessResponse &response, const std::optional<lifecycle::session::Implementation> &serverInfo) -> void
{
  if (!response.result.is_object())
  {
    return;
  }

  // Set resultType only when the handler did not (MRTR/tasks set their own).
  if (!response.result.contains(mcp::jsonrpc::meta::kResultTypeKey))
  {
    response.result[mcp::jsonrpc::meta::kResultTypeKey] = std::string(mcp::jsonrpc::meta::kResultTypeComplete);
  }

  if (!serverInfo.has_value())
  {
    return;
  }

  if (!response.result.contains("_meta"))
  {
    response.result["_meta"] = jsoncons::json::object();
  }

  jsoncons::json &resultMeta = response.result["_meta"];
  if (!resultMeta.is_object())
  {
    return;
  }

  if (!resultMeta.contains(mcp::jsonrpc::meta::kServerInfoKey))
  {
    jsoncons::json serverInfoJson = jsoncons::json::object();
    serverInfoJson["name"] = serverInfo->name();
    serverInfoJson["version"] = serverInfo->version();
    resultMeta[mcp::jsonrpc::meta::kServerInfoKey] = std::move(serverInfoJson);
  }
}

auto decorateModernResponse(jsonrpc::Response &response, const std::optional<lifecycle::session::Implementation> &serverInfo) -> void
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    decorateModernSuccessResponse(std::get<jsonrpc::SuccessResponse>(response), serverInfo);
  }
}

auto isRequiredClientCapabilityDeclared(const jsonrpc::RequestContext &context, std::string_view capability) -> bool
{
  if (!context.clientCapabilities.has_value() || !context.clientCapabilities->is_object())
  {
    return false;
  }

  return context.clientCapabilities->contains(capability) && (*context.clientCapabilities)[capability].is_object();
}

}  // namespace mcp::server::detail

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/server/server.hpp"

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/server/cache_control.hpp"
#include "mcp/server/completion_request.hpp"
#include "mcp/server/completion_result.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/detail/list_handler_helpers.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/prompt_argument_definition.hpp"
#include "mcp/server/prompt_definition.hpp"
#include "mcp/server/prompt_get_context.hpp"
#include "mcp/server/prompt_get_result.hpp"
#include "mcp/server/prompt_handler.hpp"
#include "mcp/server/registered_prompt.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "server/server_core.hpp"

namespace mcp::server
{

auto Server::Core::setCompletionHandler(CompletionHandler handler) -> void
{
  // Declared before the lock: the handler this call replaces is destroyed
  // after the lock is released.
  CompletionHandler replaced = std::move(handler);
  const std::scoped_lock lock(utilityMutex_);
  std::swap(replaced, completionHandler_);
}

auto Server::Core::registerPrompt(PromptDefinition definition, PromptHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Prompt handler must not be null");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Prompt name must not be empty");
  }

  for (const auto &argument : definition.arguments)
  {
    if (argument.name.empty())
    {
      throw std::invalid_argument("Prompt argument name must not be empty");
    }
  }

  {
    const std::scoped_lock lock(promptsMutex_);
    detail::throwIfDuplicateExists(
      prompts_, definition.name, [](const RegisteredPrompt &registeredPrompt) -> std::string_view { return registeredPrompt.definition.name; }, "Prompt");

    for (std::size_t argumentIndex = 0; argumentIndex < definition.arguments.size(); ++argumentIndex)
    {
      const auto duplicate =
        std::find_if(definition.arguments.begin() + static_cast<std::ptrdiff_t>(argumentIndex + 1),
                     definition.arguments.end(),
                     [&definition, argumentIndex](const PromptArgumentDefinition &argument) -> bool { return argument.name == definition.arguments[argumentIndex].name; });
      if (duplicate != definition.arguments.end())
      {
        throw std::invalid_argument("Prompt argument names must be unique: " + definition.arguments[argumentIndex].name);
      }
    }

    prompts_.push_back(RegisteredPrompt {std::move(definition), std::move(handler)});
  }

  static_cast<void>(notifyPromptsListChanged());
}

auto Server::Core::unregisterPrompt(std::string_view name) -> bool
{
  bool removed = false;
  // Destroyed after the lock is released, with the removed prompt's handler.
  std::optional<RegisteredPrompt> removedPrompt;

  {
    const std::scoped_lock lock(promptsMutex_);
    const auto promptIter =
      std::find_if(prompts_.begin(), prompts_.end(), [name](const RegisteredPrompt &registeredPrompt) -> bool { return registeredPrompt.definition.name == name; });
    if (promptIter != prompts_.end())
    {
      removedPrompt.emplace(std::move(*promptIter));
      prompts_.erase(promptIter);
      removed = true;
    }
  }

  if (removed)
  {
    static_cast<void>(notifyPromptsListChanged());
  }

  return removed;
}

auto Server::Core::notifyPromptsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyPromptsListChanged());
  }

  if (!configuration_.capabilities.prompts().has_value() || !configuration_.capabilities.prompts()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kPromptsListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kPromptsListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::Core::handlePromptsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kPrompts, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<PromptDefinition> promptDefinitions;
  {
    const std::scoped_lock lock(promptsMutex_);
    promptDefinitions.reserve(prompts_.size());
    for (const auto &registeredPrompt : prompts_)
    {
      promptDefinitions.push_back(registeredPrompt.definition);
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kPrompts, cursor, promptDefinitions.size(), detail::kPromptsPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    promptDefinitions,
    window,
    [](const PromptDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue promptJson = jsonrpc::JsonValue::object();
      promptJson["name"] = def.name;
      if (def.title.has_value())
      {
        promptJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        promptJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        promptJson["icons"] = *def.icons;
      }
      if (!def.arguments.empty())
      {
        jsonrpc::JsonValue argumentsJson = jsonrpc::JsonValue::array();
        for (const auto &argument : def.arguments)
        {
          jsonrpc::JsonValue argumentJson = jsonrpc::JsonValue::object();
          argumentJson["name"] = argument.name;
          if (argument.title.has_value())
          {
            argumentJson["title"] = *argument.title;
          }
          if (argument.description.has_value())
          {
            argumentJson["description"] = *argument.description;
          }
          if (argument.required.has_value())
          {
            argumentJson["required"] = *argument.required;
          }
          if (argument.metadata.has_value())
          {
            argumentJson["_meta"] = *argument.metadata;
          }
          argumentsJson.push_back(std::move(argumentJson));
        }

        promptJson["arguments"] = std::move(argumentsJson);
      }
      if (def.metadata.has_value())
      {
        promptJson["_meta"] = *def.metadata;
      }
      return promptJson;
    },
    "prompts",
    cacheControlFor(context, configuration_.promptsListCacheControl));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::Core::handlePromptsGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "prompts/get requires params object");
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "prompts/get requires string params.name");
  }

  const std::string promptName = params["name"].as<std::string>();

  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments"))
  {
    if (!params["arguments"].is_object())
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get requires params.arguments to be an object when provided");
    }

    arguments = params["arguments"];
    for (const auto &entry : arguments.object_range())
    {
      if (!entry.value().is_string())
      {
        return detail::makeInvalidParamsResponse(request.id, "prompts/get requires every params.arguments value to be a string");
      }
    }
  }

  std::optional<PromptDefinition> definition;
  PromptHandler handler;
  {
    const std::scoped_lock lock(promptsMutex_);
    const auto promptIter =
      std::find_if(prompts_.begin(), prompts_.end(), [&promptName](const RegisteredPrompt &registeredPrompt) -> bool { return registeredPrompt.definition.name == promptName; });
    if (promptIter == prompts_.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "Unknown prompt: " + promptName);
    }

    definition = promptIter->definition;
    handler = promptIter->handler;
  }

  if (!definition.has_value() || handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Prompt registration is incomplete"), request.id);
  }

  for (const auto &argumentEntry : arguments.object_range())
  {
    const auto knownArgument =
      std::find_if(definition->arguments.begin(),
                   definition->arguments.end(),
                   [&argumentEntry](const PromptArgumentDefinition &argumentDefinition) -> bool { return argumentDefinition.name == argumentEntry.key(); });
    if (knownArgument == definition->arguments.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get arguments contains unknown argument: " + argumentEntry.key());
    }
  }

  for (const auto &argumentDefinition : definition->arguments)
  {
    const bool isRequired = argumentDefinition.required.value_or(false);
    if (isRequired && !arguments.contains(argumentDefinition.name))
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get is missing required argument: " + argumentDefinition.name);
    }
  }

  PromptGetResult result;
  try
  {
    PromptGetContext getContext;
    getContext.requestContext = context;
    getContext.promptName = promptName;
    getContext.arguments = std::move(arguments);
    result = handler(getContext);
  }
  catch (const std::exception &exception)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("prompts/get failed: ") + exception.what()), request.id);
  }
  catch (...)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "prompts/get failed: unknown error"), request.id);
  }

  for (const auto &message : result.messages)
  {
    if ((message.role != "user" && message.role != "assistant") || !message.content.is_object())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Prompt handler returned invalid messages"), request.id);
    }
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  if (result.description.has_value())
  {
    response.result["description"] = *result.description;
  }
  else if (definition->description.has_value())
  {
    response.result["description"] = *definition->description;
  }

  jsonrpc::JsonValue messagesJson = jsonrpc::JsonValue::array();
  for (const auto &message : result.messages)
  {
    jsonrpc::JsonValue messageJson = jsonrpc::JsonValue::object();
    messageJson["role"] = message.role;
    messageJson["content"] = message.content;
    messagesJson.push_back(std::move(messageJson));
  }
  response.result["messages"] = std::move(messagesJson);

  if (result.metadata.has_value())
  {
    response.result["_meta"] = *result.metadata;
  }

  return response;
}

auto Server::Core::handleCompletionCompleteRequest(const jsonrpc::Request &request) -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires params object"), request.id);
  }

  const auto &params = *request.params;

  if (!params.contains("ref") || !params["ref"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires object params.ref"), request.id);
  }

  if (!params.contains("argument") || !params["argument"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires object params.argument"), request.id);
  }

  CompletionRequest completionRequest;
  const auto &ref = params["ref"];
  if (!ref.contains("type") || !ref["type"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires string params.ref.type"), request.id);
  }

  const std::string referenceType = ref["type"].as<std::string>();
  if (referenceType == "ref/prompt")
  {
    if (!ref.contains("name") || !ref["name"].is_string())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "ref/prompt requires params.ref.name"), request.id);
    }

    completionRequest.referenceType = CompletionReferenceType::kPrompt;
    completionRequest.referenceValue = ref["name"].as<std::string>();
  }
  else if (referenceType == "ref/resource")
  {
    if (!ref.contains("uri") || !ref["uri"].is_string())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "ref/resource requires params.ref.uri"), request.id);
    }

    completionRequest.referenceType = CompletionReferenceType::kResource;
    completionRequest.referenceValue = ref["uri"].as<std::string>();
  }
  else
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Unsupported completion reference type"), request.id);
  }

  const auto &argument = params["argument"];
  if (!argument.contains("name") || !argument["name"].is_string() || !argument.contains("value") || !argument["value"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires string params.argument.name and params.argument.value"),
                                      request.id);
  }

  completionRequest.argumentName = argument["name"].as<std::string>();
  completionRequest.argumentValue = argument["value"].as<std::string>();

  if (params.contains("context") && params["context"].is_object() && params["context"].contains("arguments") && params["context"]["arguments"].is_object())
  {
    completionRequest.contextArguments = params["context"]["arguments"];
  }

  CompletionHandler completionHandler;
  {
    const std::scoped_lock lock(utilityMutex_);
    completionHandler = completionHandler_;
  }

  CompletionResult completionResult;
  if (completionHandler != nullptr)
  {
    try
    {
      completionResult = completionHandler(completionRequest);
    }
    catch (const std::exception &exception)
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("completion/complete failed: ") + exception.what()), request.id);
    }
  }

  const bool truncated = completionResult.values.size() > detail::kCompletionMaxValues;
  if (truncated)
  {
    completionResult.values.resize(detail::kCompletionMaxValues);
  }

  jsonrpc::JsonValue completionJson = jsonrpc::JsonValue::object();
  completionJson["values"] = jsonrpc::JsonValue::array();
  for (const auto &value : completionResult.values)
  {
    completionJson["values"].push_back(value);
  }

  if (completionResult.total.has_value())
  {
    completionJson["total"] = static_cast<std::uint64_t>(*completionResult.total);
  }

  if (completionResult.hasMore.has_value())
  {
    completionJson["hasMore"] = *completionResult.hasMore || truncated;
  }
  else if (truncated)
  {
    completionJson["hasMore"] = true;
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  response.result["completion"] = std::move(completionJson);
  return response;
}

}  // namespace mcp::server

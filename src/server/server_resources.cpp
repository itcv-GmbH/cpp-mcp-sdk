#include <algorithm>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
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
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/detail/list_handler_helpers.hpp"
#include "mcp/server/detail/uri_template_matcher.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/registered_resource.hpp"
#include "mcp/server/registered_resource_template.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_content_kind.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_read_context.hpp"
#include "mcp/server/resource_read_handler.hpp"
#include "mcp/server/resource_subscription.hpp"
#include "mcp/server/resource_template_definition.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "server/server_core.hpp"

namespace mcp::server
{

auto Server::Core::canReadResource(std::string_view uri) const -> bool
{
  const std::scoped_lock lock(resourcesMutex_);
  const bool exact =
    std::any_of(resources_.begin(), resources_.end(), [uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
  return exact
    || std::any_of(resourceTemplates_.begin(),
                   resourceTemplates_.end(),
                   [uri](const RegisteredResourceTemplate &registeredTemplate) -> bool
                   { return detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri).matched; });
}

auto Server::Core::registerResource(ResourceDefinition definition, ResourceReadHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Resource handler must not be null");
  }

  if (definition.uri.empty())
  {
    throw std::invalid_argument("Resource URI must not be empty");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Resource name must not be empty");
  }

  const bool listed = definition.listed;
  {
    const std::scoped_lock lock(resourcesMutex_);
    detail::throwIfDuplicateExists(
      resources_, definition.uri, [](const RegisteredResource &registeredResource) -> std::string_view { return registeredResource.definition.uri; }, "Resource");
    resources_.push_back(RegisteredResource {std::move(definition), std::move(handler)});
  }

  if (listed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }
}

auto Server::Core::unregisterResource(std::string_view uri) -> bool
{
  bool removed = false;
  bool listed = false;
  // Destroyed after the lock is released, with the removed resource's handler.
  std::optional<RegisteredResource> removedResource;

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });

    if (resourceIter != resources_.end())
    {
      listed = resourceIter->definition.listed;
      removedResource.emplace(std::move(*resourceIter));
      resources_.erase(resourceIter);

      resourceSubscriptions_.erase(
        std::remove_if(resourceSubscriptions_.begin(), resourceSubscriptions_.end(), [uri](const ResourceSubscription &subscription) -> bool { return subscription.uri == uri; }),
        resourceSubscriptions_.end());
      removed = true;
    }
  }

  // An unlisted resource never appeared in resources/list, so removing it
  // does not change the list (registerResource is silent for it too).
  if (listed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }

  return removed;
}

auto Server::Core::registerResourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Resource template handler must not be null");
  }

  if (definition.uriTemplate.empty())
  {
    throw std::invalid_argument("Resource template URI template must not be empty");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Resource template name must not be empty");
  }

  {
    const std::scoped_lock lock(resourcesMutex_);
    detail::throwIfDuplicateExists(
      resourceTemplates_,
      definition.uriTemplate,
      [](const RegisteredResourceTemplate &registeredTemplate) -> std::string_view { return registeredTemplate.definition.uriTemplate; },
      "Resource template");
    resourceTemplates_.push_back(RegisteredResourceTemplate {std::move(definition), std::move(handler)});
  }

  static_cast<void>(notifyResourcesListChanged());
}

auto Server::Core::unregisterResourceTemplate(std::string_view uriTemplate) -> bool
{
  bool removed = false;
  // Destroyed after the lock is released, with the removed template's handler.
  std::optional<RegisteredResourceTemplate> removedTemplate;

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto templateIter =
      std::find_if(resourceTemplates_.begin(),
                   resourceTemplates_.end(),
                   [uriTemplate](const RegisteredResourceTemplate &registeredTemplate) -> bool { return registeredTemplate.definition.uriTemplate == uriTemplate; });
    if (templateIter != resourceTemplates_.end())
    {
      removedTemplate.emplace(std::move(*templateIter));
      resourceTemplates_.erase(templateIter);
      removed = true;
    }
  }

  if (removed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }

  return removed;
}

auto Server::Core::notifyResourceUpdated(std::string uri, const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams watching
  // this URI, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyResourceUpdated(uri));
  }

  if (!configuration_.capabilities.resources().has_value() || !configuration_.capabilities.resources()->subscribe)
  {
    return false;
  }

  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto subscribed =
      std::find_if(resourceSubscriptions_.begin(),
                   resourceSubscriptions_.end(),
                   [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; });
    if (subscribed == resourceSubscriptions_.end())
    {
      return false;
    }
  }

  if (!session_->canSendNotification(detail::kResourcesUpdatedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kResourcesUpdatedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  (*notification.params)["uri"] = uri;
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::Core::notifyResourcesListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyResourcesListChanged());
  }

  if (!configuration_.capabilities.resources().has_value() || !configuration_.capabilities.resources()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kResourcesListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kResourcesListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::Core::handleResourcesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kResources, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ResourceDefinition> definitions;
  {
    const std::scoped_lock lock(resourcesMutex_);
    definitions.reserve(resources_.size());
    for (const auto &registeredResource : resources_)
    {
      if (registeredResource.definition.listed)
      {
        definitions.push_back(registeredResource.definition);
      }
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kResources, cursor, definitions.size(), detail::kResourcesPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    definitions,
    window,
    [](const ResourceDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue resourceJson = jsonrpc::JsonValue::object();
      resourceJson["uri"] = def.uri;
      resourceJson["name"] = def.name;
      if (def.title.has_value())
      {
        resourceJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        resourceJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        resourceJson["icons"] = *def.icons;
      }
      if (def.mimeType.has_value())
      {
        resourceJson["mimeType"] = *def.mimeType;
      }
      if (def.size.has_value())
      {
        resourceJson["size"] = *def.size;
      }
      if (def.annotations.has_value())
      {
        resourceJson["annotations"] = *def.annotations;
      }
      if (def.metadata.has_value())
      {
        resourceJson["_meta"] = *def.metadata;
      }
      return resourceJson;
    },
    "resources",
    cacheControlFor(context, configuration_.resourcesListCacheControl));
}

// Resource resolution intentionally covers exact resources, URI templates,
// handler failures, and content serialization in one protocol boundary.
// NOLINTBEGIN(readability-function-cognitive-complexity)
auto Server::Core::handleResourcesReadRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/read requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/read requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();

  ResourceReadHandler handler;
  std::unordered_map<std::string, std::string> templateVariables;
  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [&uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
    if (resourceIter != resources_.end())
    {
      handler = resourceIter->handler;
    }
    else
    {
      for (const auto &registeredTemplate : resourceTemplates_)
      {
        const auto match = detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri);
        if (match.matched)
        {
          handler = registeredTemplate.handler;
          templateVariables = match.captures;
          break;
        }
      }

      if (handler == nullptr)
      {
        return detail::makeResourceNotFoundResponse(context, request.id, uri);
      }
    }
  }

  if (handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Resource registration is incomplete"), request.id);
  }

  std::vector<ResourceContent> contents;
  try
  {
    ResourceReadContext readContext;
    readContext.requestContext = context;
    readContext.uri = uri;
    readContext.templateVariables = std::move(templateVariables);
    contents = handler(readContext);
  }
  catch (const ResourceReadError &exception)
  {
    if (exception.error().code == static_cast<std::int32_t>(sdk::JsonRpcErrorCode::kResourceNotFound))
    {
      return detail::makeResourceNotFoundResponse(context, request.id, uri);
    }
    return jsonrpc::makeErrorResponse(exception.error(), request.id);
  }
  catch (const std::exception &exception)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("resources/read failed: ") + exception.what()), request.id);
  }
  catch (...)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "resources/read failed: unknown error"), request.id);
  }

  jsonrpc::JsonValue contentsJson = jsonrpc::JsonValue::array();
  for (auto &content : contents)
  {
    jsonrpc::JsonValue contentJson = jsonrpc::JsonValue::object();
    contentJson["uri"] = content.uri.empty() ? uri : content.uri;
    if (content.mimeType.has_value())
    {
      contentJson["mimeType"] = *content.mimeType;
    }
    if (content.annotations.has_value())
    {
      contentJson["annotations"] = *content.annotations;
    }
    if (content.metadata.has_value())
    {
      contentJson["_meta"] = *content.metadata;
    }

    if (content.kind == ResourceContentKind::kText)
    {
      contentJson["text"] = content.value;
    }
    else
    {
      contentJson["blob"] = content.value;
    }

    contentsJson.push_back(std::move(contentJson));
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  response.result["contents"] = std::move(contentsJson);
  applyCacheControl(response.result, context, configuration_.resourcesReadCacheControl);
  return response;
}
// NOLINTEND(readability-function-cognitive-complexity)

auto Server::Core::handleResourceTemplatesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kResourceTemplates, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ResourceTemplateDefinition> templates;
  {
    const std::scoped_lock lock(resourcesMutex_);
    templates.reserve(resourceTemplates_.size());
    for (const auto &registeredTemplate : resourceTemplates_)
    {
      templates.push_back(registeredTemplate.definition);
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kResourceTemplates, cursor, templates.size(), detail::kResourceTemplatesPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    templates,
    window,
    [](const ResourceTemplateDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue templateJson = jsonrpc::JsonValue::object();
      templateJson["uriTemplate"] = def.uriTemplate;
      templateJson["name"] = def.name;
      if (def.title.has_value())
      {
        templateJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        templateJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        templateJson["icons"] = *def.icons;
      }
      if (def.mimeType.has_value())
      {
        templateJson["mimeType"] = *def.mimeType;
      }
      if (def.annotations.has_value())
      {
        templateJson["annotations"] = *def.annotations;
      }
      if (def.metadata.has_value())
      {
        templateJson["_meta"] = *def.metadata;
      }
      return templateJson;
    },
    "resourceTemplates",
    cacheControlFor(context, configuration_.resourceTemplatesListCacheControl));
}

auto Server::Core::handleResourcesSubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/subscribe requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/subscribe requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();
  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [&uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
    bool uriFound = resourceIter != resources_.end();

    if (!uriFound)
    {
      for (const auto &registeredTemplate : resourceTemplates_)
      {
        const auto match = detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri);
        if (match.matched)
        {
          uriFound = true;
          break;
        }
      }
    }

    if (!uriFound)
    {
      return detail::makeResourceNotFoundResponse(context, request.id, uri);
    }

    const auto existingSubscription =
      std::find_if(resourceSubscriptions_.begin(),
                   resourceSubscriptions_.end(),
                   [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; });
    if (existingSubscription == resourceSubscriptions_.end())
    {
      resourceSubscriptions_.push_back(ResourceSubscription {sessionKey, uri});
    }
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

auto Server::Core::handleResourcesUnsubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/unsubscribe requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/unsubscribe requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();
  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    resourceSubscriptions_.erase(
      std::remove_if(resourceSubscriptions_.begin(),
                     resourceSubscriptions_.end(),
                     [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; }),
      resourceSubscriptions_.end());
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

}  // namespace mcp::server

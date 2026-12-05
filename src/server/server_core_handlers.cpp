#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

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
#include "mcp/sdk/version.hpp"
#include "mcp/server/cache_control.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/log_level.hpp"
#include "mcp/server/pagination_window.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::server
{

auto Server::emitLogMessage(const jsonrpc::RequestContext &context, LogLevel level, jsonrpc::JsonValue data, std::optional<std::string> logger) -> bool
{
  if (!configuration_.capabilities.hasCapability("logging"))
  {
    return false;
  }

  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    // 2026-07-28: logging is request-scoped. A request that did not declare
    // `io.modelcontextprotocol/logLevel` in its `_meta` MUST NOT receive
    // `notifications/message`; when declared, only levels at/above it are
    // emitted, on that request's response stream.
    if (!context.logLevel.has_value())
    {
      return false;
    }

    const auto requestLevel = detail::parseLogLevel(*context.logLevel);
    if (!requestLevel.has_value() || detail::logLevelWeight(level) < detail::logLevelWeight(*requestLevel))
    {
      return false;
    }

    jsonrpc::Notification notification;
    notification.method = std::string(detail::kMessageNotificationMethod);
    notification.params = jsonrpc::JsonValue::object();
    (*notification.params)["level"] = std::string(detail::logLevelToString(level));
    if (logger.has_value())
    {
      (*notification.params)["logger"] = *logger;
    }
    (*notification.params)["data"] = std::move(data);

    sendNotification(context, std::move(notification));
    return true;
  }

  LogLevel configuredLevel = LogLevel::kDebug;
  {
    const std::scoped_lock lock(utilityMutex_);
    configuredLevel = logLevel_;
  }

  if (detail::logLevelWeight(level) < detail::logLevelWeight(configuredLevel))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kMessageNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  (*notification.params)["level"] = std::string(detail::logLevelToString(level));
  if (logger.has_value())
  {
    (*notification.params)["logger"] = *logger;
  }
  (*notification.params)["data"] = std::move(data);

  sendNotification(context, std::move(notification));
  return true;
}

auto Server::logLevel() const -> LogLevel
{
  const std::scoped_lock lock(utilityMutex_);
  return logLevel_;
}

auto Server::paginateList(ListEndpoint endpoint, const std::optional<std::string> &cursor, std::size_t totalItems, std::size_t pageSize) -> PaginationWindow
{
  if (pageSize == 0)
  {
    throw std::invalid_argument("Pagination page size must be greater than zero");
  }

  std::size_t startIndex = 0;
  if (cursor.has_value())
  {
    const auto parsedCursor = detail::parsePaginationCursor(endpoint, *cursor);
    if (!parsedCursor.has_value() || *parsedCursor > totalItems)
    {
      throw std::invalid_argument("Invalid pagination cursor");
    }

    startIndex = *parsedCursor;
  }

  const std::size_t endIndex = std::min(startIndex + pageSize, totalItems);

  PaginationWindow window;
  window.startIndex = startIndex;
  window.endIndex = endIndex;
  if (endIndex < totalItems)
  {
    window.nextCursor = detail::makePaginationCursor(endpoint, endIndex);
  }

  return window;
}

auto Server::configureSessionInitialization() -> void
{
  if (!configuration_.serverInfo.has_value())
  {
    configuration_.serverInfo = detail::defaultServerInfo();
  }

  session_->configureServerInitialization(configuration_.capabilities, *configuration_.serverInfo, configuration_.instructions);
}

auto Server::registerCoreHandlers() -> void
{
  router_.registerRequestHandler(std::string(detail::kInitializeMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(session_->handleInitializeRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kDiscoverMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleDiscoverRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kPingMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(detail::makePingResponse(request.id)), request); });

  router_.registerNotificationHandler(std::string(detail::kInitializedNotificationMethod),
                                      [this](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void { session_->handleInitializedNotification(); });

  router_.registerRequestHandler(std::string(detail::kLoggingSetLevelMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleLoggingSetLevelRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kCompletionCompleteMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleCompletionCompleteRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kToolsListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleToolsListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kToolsCallMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleToolsCallRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesReadMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesReadRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesTemplatesListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourceTemplatesListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesSubscribeMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesSubscribeRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesUnsubscribeMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesUnsubscribeRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kPromptsListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handlePromptsListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kPromptsGetMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handlePromptsGetRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksGetMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksGetRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksResultMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksResultRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksCancelMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksCancelRequest(context, request)), request); });

  // TasksExtension: `tasks/update` (2026-07-28 extension). Modern peers
  // answer input_required tasks through this method; legacy peers never
  // call it (the handler guards the protocol version).
  router_.registerRequestHandler(std::string(util::kTasksUpdateMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksUpdateRequest(context, request)), request); });
}

auto Server::isModernRequestContext(const jsonrpc::RequestContext &context) noexcept -> bool
{
  return context.protocolVersion == std::string_view(mcp::sdk::kProtocolVersion20260728);
}

auto Server::cacheControlFor(const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> std::optional<CacheControl>
{
  // Caching hints are modern-only: legacy results must not carry ttlMs /
  // cacheScope. Modern results always carry hints (defaulting to ttl 0 /
  // private) since the fields are required on every modern page.
  if (!isModernRequestContext(context))
  {
    return std::nullopt;
  }
  return configured.value_or(CacheControl {});
}

auto Server::applyCacheControl(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> void
{
  const std::optional<CacheControl> cacheControl = cacheControlFor(context, configured);
  if (!cacheControl.has_value())
  {
    return;
  }

  result["ttlMs"] = static_cast<std::int64_t>(cacheControl->ttl.count());
  result["cacheScope"] = std::string(cacheScopeToString(cacheControl->scope));
}

auto Server::handleLoggingSetLevelRequest(const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "logging/setLevel requires params object"), request.id);
  }

  const auto &params = *request.params;
  if (!params.contains("level") || !params["level"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "logging/setLevel requires string params.level"), request.id);
  }

  const auto parsedLevel = detail::parseLogLevel(params["level"].as<std::string>());
  if (!parsedLevel.has_value())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Invalid log level"), request.id);
  }

  {
    const std::scoped_lock lock(utilityMutex_);
    logLevel_ = *parsedLevel;
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

auto Server::handleDiscoverRequest(const jsonrpc::Request &request) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();

  jsonrpc::JsonValue supportedVersions = jsonrpc::JsonValue::array();
  for (const std::string_view version : mcp::sdk::kSupportedProtocolVersions)
  {
    supportedVersions.push_back(version);
  }
  response.result["supportedVersions"] = std::move(supportedVersions);

  response.result["capabilities"] = detail::serializeServerCapabilitiesForDiscover(configuration_.capabilities);

  if (configuration_.instructions.has_value())
  {
    response.result["instructions"] = *configuration_.instructions;
  }

  // CacheableResult fields; mirror the values from the pinned 2026-07-28
  // discover example (one hour, public).
  response.result["ttlMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::hours {1}).count();
  response.result["cacheScope"] = "public";

  return response;
}

auto Server::isMethodEnabledByCapability(std::string_view method) const -> bool
{
  if (method == detail::kResourcesSubscribeMethod || method == detail::kResourcesUnsubscribeMethod)
  {
    return configuration_.capabilities.resources().has_value() && configuration_.capabilities.resources()->subscribe;
  }

  if (method == detail::kTasksListMethod)
  {
    return configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->list;
  }

  if (method == detail::kTasksCancelMethod)
  {
    return configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->cancel;
  }

  if (method == detail::kTasksGetMethod || method == detail::kTasksResultMethod)
  {
    return configuration_.capabilities.tasks().has_value();
  }

  const auto capability = detail::capabilityForMethod(method);
  if (!capability.has_value())
  {
    return true;
  }

  return configuration_.capabilities.hasCapability(*capability);
}

auto Server::isCoreRequestMethod(std::string_view method) -> bool
{
  return method == detail::kInitializeMethod || method == detail::kPingMethod || method == detail::kDiscoverMethod;
}

}  // namespace mcp::server

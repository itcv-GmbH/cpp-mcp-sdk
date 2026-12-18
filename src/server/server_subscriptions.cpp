#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/server/server.hpp"

#include "mcp/ext/client_extensions.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/server/subscription_scope.hpp"
#include "mcp/server/subscription_sink.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_store_error.hpp"
#include "server/server_core.hpp"

namespace mcp::server
{

auto Server::Core::subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &
{
  return subscriptionRegistry_;
}

auto Server::Core::supportedSubscriptionFilter() const -> SubscriptionFilter
{
  SubscriptionFilter supported;

  const auto &capabilities = configuration_.capabilities;
  if (capabilities.tools().has_value())
  {
    supported.toolsListChanged = capabilities.tools()->listChanged;
  }
  if (capabilities.prompts().has_value())
  {
    supported.promptsListChanged = capabilities.prompts()->listChanged;
  }
  if (capabilities.resources().has_value())
  {
    supported.resourcesListChanged = capabilities.resources()->listChanged;
    // The resources.subscribe capability gates `resourceSubscriptions`
    // handling; a non-empty marker set means it is advertised.
    if (capabilities.resources()->subscribe)
    {
      supported.resourceSubscriptions.emplace_back("io.modelcontextprotocol/resources/subscribe");
    }
  }

  // Task status notifications (io.modelcontextprotocol/tasks extension) are
  // delivered whenever the extension is enabled; which task ids a
  // subscription honors is decided per caller in openSubscriptionStream.
  if (isExtensionEnabled(mcp::sdk::kExtensionTasksId))
  {
    supported.taskIds.emplace_back("io.modelcontextprotocol/tasks");
  }

  return supported;
}

auto Server::Core::openSubscriptionStream(const jsonrpc::RequestContext &context,
                                          const jsonrpc::Request &request,
                                          std::shared_ptr<SubscriptionSink> sink,
                                          std::vector<jsonrpc::Message> &ackOut,
                                          SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>
{
  if (request.method != kSubscriptionsListenMethod)
  {
    return detail::makeMethodNotFoundResponse(request.id, request.method);
  }

  // Modern envelope required: a listen request from a legacy peer is not a
  // subscriptions/listen (the method does not exist before 2026-07-28).
  const detail::ModernRequestMeta meta = detail::parseModernRequestMeta(request.params);
  if (!meta.present || meta.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    return detail::makeMethodNotFoundResponse(request.id, request.method);
  }

  if (!meta.validCapabilities)
  {
    return detail::makeInvalidParamsResponse(request.id, "Modern requests require object _meta.io.modelcontextprotocol/clientCapabilities");
  }

  if (!request.params.has_value() || !request.params->is_object() || !request.params->contains("notifications"))
  {
    return detail::makeInvalidParamsResponse(request.id, "subscriptions/listen requires a params object with a \"notifications\" filter");
  }

  std::string parseError;
  const std::optional<SubscriptionFilter> requested = parseSubscriptionFilter((*request.params)["notifications"], parseError);
  if (!requested.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, std::string("subscriptions/listen: ") + parseError);
  }

  // Task notifications require the client to declare the
  // io.modelcontextprotocol/tasks extension capability on this request,
  // read through the framework (valid object settings, known revision).
  jsonrpc::RequestContext listenContext = context;
  applyExtensionContext(listenContext, request.params, meta.clientCapabilities);
  if (!requested->taskIds.empty() && !ext::clientDeclaresExtension(listenContext, mcp::sdk::kExtensionTasksId))
  {
    return jsonrpc::makeErrorResponse(util::makeMissingTaskExtensionCapabilityError(), request.id);
  }

  const SubscriptionFilter supported = supportedSubscriptionFilter();
  if (!subscriptionRegistry_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Subscription registry unavailable"), request.id);
  }

  // The acknowledgment lists only the task ids the server agreed to: tasks
  // that exist and that this caller may access, checked like tasks/get
  // (auth binding, tasks.md "Security Considerations"). Unknown and foreign
  // ids are omitted alike, so the ack does not reveal other callers' tasks.
  std::vector<std::string> agreedTaskIds;
  if (!supported.taskIds.empty() && configuration_.taskStore)
  {
    for (const std::string &taskId : requested->taskIds)
    {
      const bool duplicate = std::find(agreedTaskIds.begin(), agreedTaskIds.end(), taskId) != agreedTaskIds.end();
      if (!duplicate && configuration_.taskStore->getTask(taskId, util::authContextForRequest(context)).error == util::TaskStoreError::kNone)
      {
        agreedTaskIds.push_back(taskId);
      }
    }
  }

  // Keyed by the request's stream and owned by its caller: on a shared
  // stateless server another caller may use the same request id at once.
  SubscriptionScope scope;
  scope.stream = context.streamId.value_or(std::string());
  scope.owner = util::authContextForRequest(context);
  return subscriptionRegistry_->open(request.id, *requested, supported, std::move(sink), ackOut, std::move(completion), std::move(agreedTaskIds), std::move(scope));
}

auto Server::Core::handleSubscriptionCancelled(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  if (!notification.params.has_value() || !notification.params->is_object() || !notification.params->contains("requestId"))
  {
    return;
  }

  const jsonrpc::JsonValue &requestIdValue = (*notification.params)["requestId"];
  std::optional<jsonrpc::RequestId> requestId;
  if (requestIdValue.is_int64())
  {
    requestId = jsonrpc::RequestId(requestIdValue.as<std::int64_t>());
  }
  else if (requestIdValue.is_string())
  {
    requestId = jsonrpc::RequestId(requestIdValue.as<std::string>());
  }
  else
  {
    return;
  }

  // Only the caller that opened a subscription may cancel it.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->cancelOwned(*requestId, util::authContextForRequest(context)));
  }
}

}  // namespace mcp::server

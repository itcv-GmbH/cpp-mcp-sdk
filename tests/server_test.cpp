#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>

#include "concurrency/cm_support.hpp"

namespace
{

static constexpr std::int64_t kPingRequestId = 3;
static constexpr std::int64_t kToolsListBeforeInitializeId = 4;
static constexpr std::int64_t kLoggingSetLevelId = 5;
static constexpr std::int64_t kToolsListBeforeInitializedId = 6;
static constexpr std::int64_t kCapabilityGatingRequestId = 7;
static constexpr std::int64_t kUnknownMethodRequestId = 8;
static constexpr std::int64_t kCompletionRequestId = 9;
static constexpr std::int64_t kSetLevelRequestId = 10;
static constexpr std::int64_t kToolsListPaginationRequestId = 11;
static constexpr std::int64_t kToolsCallUnknownRequestId = 12;
static constexpr std::int64_t kToolsCallSchemaFailureRequestId = 13;
static constexpr std::int64_t kToolsCallSuccessRequestId = 14;
static constexpr std::int64_t kToolsCallOutputValidationRequestId = 15;
static constexpr std::int64_t kCompletionResourceRequestId = 16;
static constexpr std::int64_t kToolsCallExecutionFailureRequestId = 17;
static constexpr std::int64_t kResourcesListPaginationRequestId = 100;
static constexpr std::int64_t kResourcesReadRequestId = 110;
static constexpr std::int64_t kResourcesMissingReadRequestId = 120;
static constexpr std::int64_t kResourceTemplatesListPaginationRequestId = 130;
static constexpr std::int64_t kResourcesSubscribeRequestId = 140;
static constexpr std::int64_t kResourcesUnsubscribeRequestId = 141;
static constexpr std::int64_t kResourcesSubscribeGatingRequestId = 142;
static constexpr std::int64_t kPromptsListPaginationRequestId = 150;
static constexpr std::int64_t kPromptsGetRequestId = 160;
static constexpr std::int64_t kPromptsGetMissingArgumentRequestId = 161;
static constexpr std::int64_t kPromptsGetUnknownArgumentRequestId = 162;
static constexpr std::int64_t kPromptsGetInvalidArgumentTypeRequestId = 163;

static constexpr std::size_t kToolsListPageSize = 50;
static constexpr std::size_t kResourcesListPageSize = 50;
static constexpr std::size_t kResourceTemplatesListPageSize = 50;
static constexpr std::size_t kPromptsListPageSize = 50;
static constexpr std::size_t kTasksListPageSize = 50;

static auto makeReadyResponseFuture(mcp::jsonrpc::Response response) -> std::future<mcp::jsonrpc::Response>
{
  std::promise<mcp::jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

static auto makeInitializeRequest(std::int64_t requestId = 1) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = "initialize";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["protocolVersion"] = std::string(mcp::kLatestProtocolVersion);
  (*request.params)["capabilities"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"]["name"] = "server-test-client";
  (*request.params)["clientInfo"]["version"] = "1.0.0";
  return request;
}

static auto dispatchRequest(mcp::server::Server &server, const mcp::jsonrpc::Request &request, const mcp::jsonrpc::RequestContext &context = {}) -> mcp::jsonrpc::Response
{
  return server.handleRequest(context, request).get();
}

static auto assertErrorCode(const mcp::jsonrpc::Response &response, mcp::JsonRpcErrorCode expectedCode) -> void
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &errorResponse = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(expectedCode));
}

static auto completeInitialization(mcp::server::Server &server) -> void
{
  const mcp::jsonrpc::Response initializeResponse = dispatchRequest(server, makeInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeResponse));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
}

static auto makeToolDefinition(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = "test tool";
  definition.inputSchema = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"]["type"] = "string";
  definition.inputSchema["required"] = mcp::jsonrpc::JsonValue::array();
  definition.inputSchema["required"].push_back("value");
  return definition;
}

static auto emptyToolHandler(const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
{
  return {};
}

static auto makeResourceDefinition(std::string uri, std::string name) -> mcp::server::ResourceDefinition
{
  mcp::server::ResourceDefinition definition;
  definition.uri = std::move(uri);
  definition.name = std::move(name);
  definition.description = "test resource";
  definition.mimeType = "text/plain";
  return definition;
}

static auto makeResourceTemplate(std::string uriTemplate, std::string name) -> mcp::server::ResourceTemplateDefinition
{
  mcp::server::ResourceTemplateDefinition definition;
  definition.uriTemplate = std::move(uriTemplate);
  definition.name = std::move(name);
  definition.description = "test template";
  return definition;
}

static auto makePromptDefinition(std::string name) -> mcp::server::PromptDefinition
{
  mcp::server::PromptDefinition definition;
  definition.name = std::move(name);
  definition.description = "test prompt";

  mcp::server::PromptArgumentDefinition argument;
  argument.name = "topic";
  argument.description = "Topic to explain";
  argument.required = true;

  definition.arguments.push_back(std::move(argument));
  return definition;
}

static constexpr std::int64_t kResourceTemplateReadRequestId = 200;
static constexpr std::int64_t kResourceTemplateSubscribeRequestId = 201;
static constexpr std::int64_t kResourceTemplateSubscribeAfterUnregisterRequestId = 202;

}  // namespace

// NOLINTBEGIN(readability-function-cognitive-complexity)

TEST_CASE("Server initialize result reflects configured capabilities and metadata", "[server][core][initialize]")
{
  mcp::lifecycle::session::PromptsCapability prompts;
  prompts.listChanged = true;

  mcp::lifecycle::session::ToolsCapability tools;
  tools.listChanged = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(mcp::lifecycle::session::LoggingCapability {}, std::nullopt, prompts, std::nullopt, tools, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("configured-server", "2.3.4");
  configuration.instructions = "Use tools only when needed.";

  auto server = mcp::server::Server::create(std::move(configuration));

  const mcp::jsonrpc::Response response = dispatchRequest(*server, makeInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
  REQUIRE(success.result["capabilities"].contains("logging"));
  REQUIRE(success.result["capabilities"].contains("prompts"));
  REQUIRE(success.result["capabilities"]["prompts"]["listChanged"].as<bool>());
  REQUIRE(success.result["capabilities"].contains("tools"));
  REQUIRE(success.result["capabilities"]["tools"]["listChanged"].as<bool>());
  REQUIRE(success.result["serverInfo"]["name"].as<std::string>() == "configured-server");
  REQUIRE(success.result["serverInfo"]["version"].as<std::string>() == "2.3.4");
  REQUIRE(success.result["instructions"].as<std::string>() == "Use tools only when needed.");

  const auto &negotiated = server->session()->negotiatedParameters();
  REQUIRE(negotiated.has_value());
  if (negotiated.has_value())
  {
    REQUIRE(negotiated->serverCapabilities().hasCapability("logging"));
    REQUIRE(negotiated->serverCapabilities().hasCapability("tools"));
  }
}

TEST_CASE("Server enforces pre-initialization lifecycle rules", "[server][core][lifecycle]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    mcp::lifecycle::session::LoggingCapability {}, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerRequestHandler("tools/list",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse success;
                                   success.id = request.id;
                                   success.result = mcp::jsonrpc::JsonValue::object();
                                   success.result["tools"] = mcp::jsonrpc::JsonValue::array();
                                   return makeReadyResponseFuture(mcp::jsonrpc::Response {success});
                                 });

  mcp::jsonrpc::Request pingRequest;
  pingRequest.id = kPingRequestId;
  pingRequest.method = "ping";
  const mcp::jsonrpc::Response pingResponse = dispatchRequest(*server, pingRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(pingResponse));

  mcp::jsonrpc::Request toolsListBeforeInitialize;
  toolsListBeforeInitialize.id = kToolsListBeforeInitializeId;
  toolsListBeforeInitialize.method = "tools/list";
  toolsListBeforeInitialize.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response beforeInitializeResponse = dispatchRequest(*server, toolsListBeforeInitialize);
  assertErrorCode(beforeInitializeResponse, mcp::JsonRpcErrorCode::kInvalidRequest);

  const mcp::jsonrpc::Response initializeResponse = dispatchRequest(*server, makeInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeResponse));

  mcp::jsonrpc::Request loggingSetLevel;
  loggingSetLevel.id = kLoggingSetLevelId;
  loggingSetLevel.method = "logging/setLevel";
  loggingSetLevel.params = mcp::jsonrpc::JsonValue::object();
  (*loggingSetLevel.params)["level"] = "info";
  const mcp::jsonrpc::Response loggingResponse = dispatchRequest(*server, loggingSetLevel);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(loggingResponse));

  mcp::jsonrpc::Request toolsListBeforeInitialized;
  toolsListBeforeInitialized.id = kToolsListBeforeInitializedId;
  toolsListBeforeInitialized.method = "tools/list";
  toolsListBeforeInitialized.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response beforeInitializedResponse = dispatchRequest(*server, toolsListBeforeInitialized);
  assertErrorCode(beforeInitializedResponse, mcp::JsonRpcErrorCode::kInvalidRequest);

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification(mcp::jsonrpc::RequestContext {}, initialized);

  const mcp::jsonrpc::Response toolsListOperatingResponse = dispatchRequest(*server, toolsListBeforeInitialized);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(toolsListOperatingResponse));
}

TEST_CASE("Server completion enforces max values and preserves reference semantics", "[server][utilities][completion]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, mcp::lifecycle::session::CompletionsCapability {}, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::vector<mcp::server::CompletionRequest> observedRequests;
  server->setCompletionHandler(
    [&observedRequests](const mcp::server::CompletionRequest &request) -> mcp::server::CompletionResult
    {
      observedRequests.push_back(request);

      mcp::server::CompletionResult result;
      if (request.referenceType == mcp::server::CompletionReferenceType::kPrompt)
      {
        result.values = {"prompt-suggestion"};
        result.total = 1;
        result.hasMore = false;
        return result;
      }

      result.values.reserve(120);
      for (std::size_t index = 0; index < 120; ++index)
      {
        result.values.push_back("value-" + std::to_string(index));
      }
      result.total = 120;
      result.hasMore = false;
      return result;
    });

  completeInitialization(*server);

  mcp::jsonrpc::Request promptRequest;
  promptRequest.id = kCompletionRequestId;
  promptRequest.method = "completion/complete";
  promptRequest.params = mcp::jsonrpc::JsonValue::object();
  (*promptRequest.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*promptRequest.params)["ref"]["type"] = "ref/prompt";
  (*promptRequest.params)["ref"]["name"] = "prompt-a";
  (*promptRequest.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  (*promptRequest.params)["argument"]["name"] = "language";
  (*promptRequest.params)["argument"]["value"] = "c";
  (*promptRequest.params)["context"] = mcp::jsonrpc::JsonValue::object();
  (*promptRequest.params)["context"]["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*promptRequest.params)["context"]["arguments"]["framework"] = "catch2";

  const mcp::jsonrpc::Response promptResponse = dispatchRequest(*server, promptRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(promptResponse));
  const auto &promptSuccess = std::get<mcp::jsonrpc::SuccessResponse>(promptResponse);
  REQUIRE(promptSuccess.result.contains("completion"));
  REQUIRE(promptSuccess.result["completion"]["values"].size() == 1);
  REQUIRE(promptSuccess.result["completion"]["values"][0].as<std::string>() == "prompt-suggestion");
  REQUIRE(promptSuccess.result["completion"]["total"].as<std::size_t>() == 1);
  REQUIRE_FALSE(promptSuccess.result["completion"]["hasMore"].as<bool>());

  mcp::jsonrpc::Request resourceRequest;
  resourceRequest.id = kCompletionResourceRequestId;
  resourceRequest.method = "completion/complete";
  resourceRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resourceRequest.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*resourceRequest.params)["ref"]["type"] = "ref/resource";
  (*resourceRequest.params)["ref"]["uri"] = "resource://template/{id}";
  (*resourceRequest.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  (*resourceRequest.params)["argument"]["name"] = "id";
  (*resourceRequest.params)["argument"]["value"] = "ab";

  const mcp::jsonrpc::Response resourceResponse = dispatchRequest(*server, resourceRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resourceResponse));
  const auto &resourceSuccess = std::get<mcp::jsonrpc::SuccessResponse>(resourceResponse);
  REQUIRE(resourceSuccess.result.contains("completion"));
  REQUIRE(resourceSuccess.result["completion"]["values"].size() == 100);
  REQUIRE(resourceSuccess.result["completion"]["values"][0].as<std::string>() == "value-0");
  REQUIRE(resourceSuccess.result["completion"]["values"][99].as<std::string>() == "value-99");
  REQUIRE(resourceSuccess.result["completion"]["total"].as<std::size_t>() == 120);
  REQUIRE(resourceSuccess.result["completion"]["hasMore"].as<bool>());

  REQUIRE(observedRequests.size() == 2);
  REQUIRE(observedRequests[0].referenceType == mcp::server::CompletionReferenceType::kPrompt);
  REQUIRE(observedRequests[0].referenceValue == "prompt-a");
  REQUIRE(observedRequests[0].argumentName == "language");
  REQUIRE(observedRequests[0].argumentValue == "c");
  REQUIRE(observedRequests[0].contextArguments.has_value());
  if (observedRequests[0].contextArguments.has_value())
  {
    REQUIRE((*observedRequests[0].contextArguments)["framework"].as<std::string>() == "catch2");
  }

  REQUIRE(observedRequests[1].referenceType == mcp::server::CompletionReferenceType::kResource);
  REQUIRE(observedRequests[1].referenceValue == "resource://template/{id}");
  REQUIRE(observedRequests[1].argumentName == "id");
  REQUIRE(observedRequests[1].argumentValue == "ab");
  REQUIRE_FALSE(observedRequests[1].contextArguments.has_value());
}

TEST_CASE("Server pagination cursors are opaque and endpoint-scoped", "[server][utilities][pagination]")
{
  const mcp::server::PaginationWindow firstPage = mcp::server::Server::paginateList(mcp::server::ListEndpoint::kTools, std::nullopt, 11, 4);
  REQUIRE(firstPage.startIndex == 0);
  REQUIRE(firstPage.endIndex == 4);
  REQUIRE(firstPage.nextCursor.has_value());
  if (firstPage.nextCursor.has_value())
  {
    REQUIRE(*firstPage.nextCursor != "4");
  }

  const mcp::server::PaginationWindow secondPage = mcp::server::Server::paginateList(mcp::server::ListEndpoint::kTools, firstPage.nextCursor, 11, 4);
  REQUIRE(secondPage.startIndex == 4);
  REQUIRE(secondPage.endIndex == 8);
  REQUIRE(secondPage.nextCursor.has_value());

  REQUIRE_THROWS_AS(mcp::server::Server::paginateList(mcp::server::ListEndpoint::kResources, firstPage.nextCursor, 11, 4), std::invalid_argument);
  REQUIRE_THROWS_AS(mcp::server::Server::paginateList(mcp::server::ListEndpoint::kPrompts, std::optional<std::string> {"invalid-cursor"}, 11, 4), std::invalid_argument);
}

TEST_CASE("Server logging/setLevel is capability-gated", "[server][utilities][logging]")
{
  auto server = mcp::server::Server::create();
  completeInitialization(*server);

  mcp::jsonrpc::Request setLevel;
  setLevel.id = kSetLevelRequestId;
  setLevel.method = "logging/setLevel";
  setLevel.params = mcp::jsonrpc::JsonValue::object();
  (*setLevel.params)["level"] = "error";

  const mcp::jsonrpc::Response setLevelResponse = dispatchRequest(*server, setLevel);
  assertErrorCode(setLevelResponse, mcp::JsonRpcErrorCode::kMethodNotFound);

  REQUIRE_FALSE(server->emitLogMessage(mcp::jsonrpc::RequestContext {}, mcp::server::LogLevel::kEmergency, mcp::jsonrpc::JsonValue("hidden")));
}

TEST_CASE("Server logging level updates and filters outbound notifications", "[server][utilities][logging]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(mcp::lifecycle::session::LoggingCapability {}, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  completeInitialization(*server);

  REQUIRE(server->emitLogMessage(mcp::jsonrpc::RequestContext {}, mcp::server::LogLevel::kInfo, mcp::jsonrpc::JsonValue("first"), std::string("test")));

  mcp::jsonrpc::Request setLevel;
  setLevel.id = kSetLevelRequestId;
  setLevel.method = "logging/setLevel";
  setLevel.params = mcp::jsonrpc::JsonValue::object();
  (*setLevel.params)["level"] = "error";
  const mcp::jsonrpc::Response setLevelResponse = dispatchRequest(*server, setLevel);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(setLevelResponse));
  REQUIRE(server->logLevel() == mcp::server::LogLevel::kError);

  REQUIRE_FALSE(server->emitLogMessage(mcp::jsonrpc::RequestContext {}, mcp::server::LogLevel::kWarning, mcp::jsonrpc::JsonValue("filtered")));
  REQUIRE(server->emitLogMessage(mcp::jsonrpc::RequestContext {}, mcp::server::LogLevel::kCritical, mcp::jsonrpc::JsonValue::object()));

  std::vector<mcp::jsonrpc::Notification> logNotifications;
  {
    const std::scoped_lock lock(messagesMutex);
    for (const auto &message : outboundMessages)
    {
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
        if (notification.method == "notifications/message")
        {
          logNotifications.push_back(notification);
        }
      }
    }
  }

  REQUIRE(logNotifications.size() == 2);
  REQUIRE(logNotifications[0].params.has_value());
  REQUIRE((*logNotifications[0].params)["level"].as<std::string>() == "info");
  REQUIRE((*logNotifications[0].params)["logger"].as<std::string>() == "test");
  REQUIRE(logNotifications[1].params.has_value());
  REQUIRE((*logNotifications[1].params)["level"].as<std::string>() == "critical");
}

TEST_CASE("Server returns method not found when a feature capability is not declared", "[server][core][capabilities]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(mcp::lifecycle::session::LoggingCapability {}, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerRequestHandler("tools/list",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse success;
                                   success.id = request.id;
                                   success.result = mcp::jsonrpc::JsonValue::object();
                                   success.result["tools"] = mcp::jsonrpc::JsonValue::array();
                                   return makeReadyResponseFuture(mcp::jsonrpc::Response {success});
                                 });

  completeInitialization(*server);

  mcp::jsonrpc::Request request;
  request.id = kCapabilityGatingRequestId;
  request.method = "tools/list";
  request.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kMethodNotFound);
}

TEST_CASE("Server tools list supports cursor pagination", "[server][tools][list]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  for (std::size_t index = 0; index < kToolsListPageSize + 5; ++index)
  {
    server->registerTool(makeToolDefinition("tool-" + std::to_string(index)),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = mcp::jsonrpc::JsonValue::array();
                           return result;
                         });
  }

  completeInitialization(*server);

  mcp::jsonrpc::Request firstPageRequest;
  firstPageRequest.id = kToolsListPaginationRequestId;
  firstPageRequest.method = "tools/list";
  firstPageRequest.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response firstPageResponse = dispatchRequest(*server, firstPageRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(firstPageResponse));
  const auto &firstPage = std::get<mcp::jsonrpc::SuccessResponse>(firstPageResponse);
  REQUIRE(firstPage.result["tools"].size() == kToolsListPageSize);
  REQUIRE(firstPage.result.contains("nextCursor"));

  mcp::jsonrpc::Request secondPageRequest;
  secondPageRequest.id = kToolsListPaginationRequestId + 1;
  secondPageRequest.method = "tools/list";
  secondPageRequest.params = mcp::jsonrpc::JsonValue::object();
  (*secondPageRequest.params)["cursor"] = firstPage.result["nextCursor"];

  const mcp::jsonrpc::Response secondPageResponse = dispatchRequest(*server, secondPageRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(secondPageResponse));
  const auto &secondPage = std::get<mcp::jsonrpc::SuccessResponse>(secondPageResponse);
  REQUIRE(secondPage.result["tools"].size() == 5);
  REQUIRE_FALSE(secondPage.result.contains("nextCursor"));

  mcp::jsonrpc::Request invalidCursorRequest;
  invalidCursorRequest.id = kToolsListPaginationRequestId + 2;
  invalidCursorRequest.method = "tools/list";
  invalidCursorRequest.params = mcp::jsonrpc::JsonValue::object();
  (*invalidCursorRequest.params)["cursor"] = "not-a-valid-cursor";

  const mcp::jsonrpc::Response invalidCursorResponse = dispatchRequest(*server, invalidCursorRequest);
  assertErrorCode(invalidCursorResponse, mcp::JsonRpcErrorCode::kInvalidParams);
}

TEST_CASE("Server tools call differentiates unknown tool errors from input schema failures", "[server][tools][call]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::size_t invocationCount = 0;
  server->registerTool(makeToolDefinition("echo"),
                       [&invocationCount](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         ++invocationCount;
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue text = mcp::jsonrpc::JsonValue::object();
                         text["type"] = "text";
                         text["text"] = context.arguments["value"].as<std::string>();
                         result.content.push_back(std::move(text));
                         return result;
                       });

  server->registerTool(makeToolDefinition("throws"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { throw std::runtime_error("tool blew up"); });

  completeInitialization(*server);

  mcp::jsonrpc::Request unknownToolRequest;
  unknownToolRequest.id = kToolsCallUnknownRequestId;
  unknownToolRequest.method = "tools/call";
  unknownToolRequest.params = mcp::jsonrpc::JsonValue::object();
  (*unknownToolRequest.params)["name"] = "missing";

  const mcp::jsonrpc::Response unknownToolResponse = dispatchRequest(*server, unknownToolRequest);
  assertErrorCode(unknownToolResponse, mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request schemaFailureRequest;
  schemaFailureRequest.id = kToolsCallSchemaFailureRequestId;
  schemaFailureRequest.method = "tools/call";
  schemaFailureRequest.params = mcp::jsonrpc::JsonValue::object();
  (*schemaFailureRequest.params)["name"] = "echo";
  (*schemaFailureRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*schemaFailureRequest.params)["arguments"]["value"] = 42;

  const mcp::jsonrpc::Response schemaFailureResponse = dispatchRequest(*server, schemaFailureRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(schemaFailureResponse));
  const auto &schemaFailure = std::get<mcp::jsonrpc::SuccessResponse>(schemaFailureResponse);
  REQUIRE(schemaFailure.result["isError"].as<bool>());
  REQUIRE(invocationCount == 0);

  mcp::jsonrpc::Request executionFailureRequest;
  executionFailureRequest.id = kToolsCallExecutionFailureRequestId;
  executionFailureRequest.method = "tools/call";
  executionFailureRequest.params = mcp::jsonrpc::JsonValue::object();
  (*executionFailureRequest.params)["name"] = "throws";
  (*executionFailureRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*executionFailureRequest.params)["arguments"]["value"] = "input";

  const mcp::jsonrpc::Response executionFailureResponse = dispatchRequest(*server, executionFailureRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(executionFailureResponse));
  const auto &executionFailure = std::get<mcp::jsonrpc::SuccessResponse>(executionFailureResponse);
  REQUIRE(executionFailure.result["isError"].as<bool>());
  REQUIRE(executionFailure.result["content"].is_array());
  REQUIRE(executionFailure.result["content"][0]["type"].as<std::string>() == "text");
  REQUIRE(executionFailure.result["content"][0]["text"].as<std::string>() == "Tool execution failed: tool blew up");
}

TEST_CASE("Server tools call validates structured output when output schema is declared", "[server][tools][output]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition validTool = makeToolDefinition("counter");
  validTool.outputSchema = mcp::jsonrpc::JsonValue::object();
  (*validTool.outputSchema)["type"] = "object";
  (*validTool.outputSchema)["properties"] = mcp::jsonrpc::JsonValue::object();
  (*validTool.outputSchema)["properties"]["count"] = mcp::jsonrpc::JsonValue::object();
  (*validTool.outputSchema)["properties"]["count"]["type"] = "number";
  (*validTool.outputSchema)["required"] = mcp::jsonrpc::JsonValue::array();
  (*validTool.outputSchema)["required"].push_back("count");

  server->registerTool(validTool,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue text = mcp::jsonrpc::JsonValue::object();
                         text["type"] = "text";
                         text["text"] = "ok";
                         result.content.push_back(std::move(text));
                         result.structuredContent = mcp::jsonrpc::JsonValue::object();
                         (*result.structuredContent)["count"] = 7;
                         return result;
                       });

  mcp::server::ToolDefinition invalidOutputTool = makeToolDefinition("broken-counter");
  invalidOutputTool.outputSchema = validTool.outputSchema;
  server->registerTool(invalidOutputTool,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue text = mcp::jsonrpc::JsonValue::object();
                         text["type"] = "text";
                         text["text"] = "broken";
                         result.content.push_back(std::move(text));
                         result.structuredContent = mcp::jsonrpc::JsonValue::object();
                         (*result.structuredContent)["count"] = "not-a-number";
                         return result;
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request successCall;
  successCall.id = kToolsCallSuccessRequestId;
  successCall.method = "tools/call";
  successCall.params = mcp::jsonrpc::JsonValue::object();
  (*successCall.params)["name"] = "counter";
  (*successCall.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*successCall.params)["arguments"]["value"] = "a";

  const mcp::jsonrpc::Response successResponse = dispatchRequest(*server, successCall);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(successResponse));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(successResponse);
  REQUIRE(success.result.contains("structuredContent"));
  REQUIRE(success.result["structuredContent"]["count"].as<std::int64_t>() == 7);
  REQUIRE_FALSE(success.result.contains("isError"));

  mcp::jsonrpc::Request invalidOutputCall;
  invalidOutputCall.id = kToolsCallOutputValidationRequestId;
  invalidOutputCall.method = "tools/call";
  invalidOutputCall.params = mcp::jsonrpc::JsonValue::object();
  (*invalidOutputCall.params)["name"] = "broken-counter";
  (*invalidOutputCall.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*invalidOutputCall.params)["arguments"]["value"] = "a";

  const mcp::jsonrpc::Response invalidOutputResponse = dispatchRequest(*server, invalidOutputCall);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(invalidOutputResponse));
  const auto &invalidOutput = std::get<mcp::jsonrpc::SuccessResponse>(invalidOutputResponse);
  REQUIRE(invalidOutput.result["isError"].as<bool>());
  REQUIRE_FALSE(invalidOutput.result.contains("structuredContent"));
}

TEST_CASE("Server tools/call task augmentation returns deferred result and enforces auth binding", "[server][tasks][tools]")
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;

  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = true;
  tasksCapability.cancel = true;
  tasksCapability.toolsCall = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.emitTaskStatusNotifications = true;

  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition toolDefinition = makeToolDefinition("task-echo");
  toolDefinition.execution = mcp::jsonrpc::JsonValue::object();
  (*toolDefinition.execution)["taskSupport"] = "optional";
  server->registerTool(toolDefinition,
                       [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();

                         mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
                         content["type"] = "text";
                         content["text"] = "echo:" + context.arguments["value"].as<std::string>();
                         result.content.push_back(std::move(content));
                         return result;
                       });

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  completeInitialization(*server);

  mcp::jsonrpc::RequestContext authA;
  authA.authContext = "auth-a";

  mcp::jsonrpc::Request taskToolCall;
  taskToolCall.id = std::int64_t {17};
  taskToolCall.method = "tools/call";
  taskToolCall.params = mcp::jsonrpc::JsonValue::object();
  (*taskToolCall.params)["name"] = "task-echo";
  (*taskToolCall.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*taskToolCall.params)["arguments"]["value"] = "payload";
  (*taskToolCall.params)["task"] = mcp::jsonrpc::JsonValue::object();
  (*taskToolCall.params)["task"]["ttl"] = std::int64_t {5000};

  const mcp::jsonrpc::Response taskCreateResponse = dispatchRequest(*server, taskToolCall, authA);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(taskCreateResponse));
  const auto &createdTask = std::get<mcp::jsonrpc::SuccessResponse>(taskCreateResponse);
  REQUIRE(createdTask.result.contains("task"));
  REQUIRE(createdTask.result["task"]["status"].as<std::string>() == "working");
  REQUIRE(createdTask.result["task"]["ttl"].as<std::int64_t>() == 5000);
  const std::string taskId = createdTask.result["task"]["taskId"].as<std::string>();
  REQUIRE_FALSE(taskId.empty());

  mcp::jsonrpc::Request resultRequest;
  resultRequest.id = std::int64_t {18};
  resultRequest.method = "tasks/result";
  resultRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resultRequest.params)["taskId"] = taskId;

  const mcp::jsonrpc::Response taskResultResponse = dispatchRequest(*server, resultRequest, authA);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(taskResultResponse));
  const auto &taskResult = std::get<mcp::jsonrpc::SuccessResponse>(taskResultResponse);
  REQUIRE(taskResult.result["content"][0]["text"].as<std::string>() == "echo:payload");
  REQUIRE(taskResult.result.contains("_meta"));
  REQUIRE(taskResult.result["_meta"]["io.modelcontextprotocol/related-task"]["taskId"].as<std::string>() == taskId);

  mcp::jsonrpc::RequestContext authB;
  authB.authContext = "auth-b";

  mcp::jsonrpc::Request deniedGet;
  deniedGet.id = std::int64_t {19};
  deniedGet.method = "tasks/get";
  deniedGet.params = mcp::jsonrpc::JsonValue::object();
  (*deniedGet.params)["taskId"] = taskId;

  const mcp::jsonrpc::Response deniedGetResponse = dispatchRequest(*server, deniedGet, authB);
  assertErrorCode(deniedGetResponse, mcp::JsonRpcErrorCode::kInvalidParams);

  // The worker stores the result first and reports the status second, so tasks/result can return
  // before the notification is sent.
  bool sawStatusNotification = false;
  const auto statusDeadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
  while (!sawStatusNotification && std::chrono::steady_clock::now() < statusDeadline)
  {
    {
      const std::scoped_lock lock(messagesMutex);
      for (const auto &message : outboundMessages)
      {
        if (!std::holds_alternative<mcp::jsonrpc::Notification>(message))
        {
          continue;
        }

        const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
        if (notification.method == "notifications/tasks/status" && notification.params.has_value() && (*notification.params)["taskId"].as<std::string>() == taskId)
        {
          sawStatusNotification = true;
        }
      }
    }
    if (!sawStatusNotification)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {1});
    }
  }

  REQUIRE(sawStatusNotification);
}

TEST_CASE("Server teardown is safe with in-flight task-augmented tools worker", "[server][tasks][tools][teardown]")
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;

  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.toolsCall = true;

  auto taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.emitTaskStatusNotifications = true;
  configuration.taskStore = taskStore;

  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition toolDefinition = makeToolDefinition("teardown-task-tool");
  toolDefinition.execution = mcp::jsonrpc::JsonValue::object();
  (*toolDefinition.execution)["taskSupport"] = "optional";

  struct TeardownState
  {
    std::promise<void> handlerEnteredPromise;
    std::promise<void> releaseHandlerPromise;
    std::shared_future<void> releaseHandlerFuture = releaseHandlerPromise.get_future().share();
    std::once_flag releaseOnce;
    std::promise<void> handlerFinishedPromise;

    auto release() -> void
    {
      std::call_once(releaseOnce, [this]() -> void { releaseHandlerPromise.set_value(); });
    }
  };
  const auto state = std::make_shared<TeardownState>();
  struct ReleaseGuard
  {
    std::shared_ptr<TeardownState> state;
    ~ReleaseGuard() { state->release(); }
  } releaseGuard {state};

  auto handlerEnteredFuture = state->handlerEnteredPromise.get_future();
  auto handlerFinishedFuture = state->handlerFinishedPromise.get_future();

  server->registerTool(toolDefinition,
                       [state](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         state->handlerEnteredPromise.set_value();
                         static_cast<void>(state->releaseHandlerFuture.wait_for(std::chrono::seconds {10}));

                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
                         content["type"] = "text";
                         content["text"] = "done";
                         result.content.push_back(std::move(content));

                         state->handlerFinishedPromise.set_value();
                         return result;
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request createRequest;
  createRequest.id = std::int64_t {9201};
  createRequest.method = "tools/call";
  createRequest.params = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["name"] = "teardown-task-tool";
  (*createRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["arguments"]["value"] = "payload";
  (*createRequest.params)["task"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["task"]["ttl"] = std::int64_t {10000};

  const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, createRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
  const auto &createSuccess = std::get<mcp::jsonrpc::SuccessResponse>(createResponse);
  REQUIRE(createSuccess.result.contains("task"));
  const std::string taskId = createSuccess.result["task"]["taskId"].as<std::string>();
  REQUIRE_FALSE(taskId.empty());

  REQUIRE(handlerEnteredFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  std::future<void> destroyFuture = std::async(std::launch::async, [server = std::move(server)]() mutable -> void { server.reset(); });
  struct DestroyJoinGuard
  {
    std::shared_ptr<TeardownState> state;
    std::future<void> &destroyFuture;
    ~DestroyJoinGuard()
    {
      state->release();
      if (destroyFuture.valid())
      {
        static_cast<void>(destroyFuture.wait_for(std::chrono::seconds {10}));
      }
    }
  } destroyJoinGuard {state, destroyFuture};

  // ~Server() cancels in-flight legacy tasks before joining the worker.
  const mcp::util::TaskTerminalResult terminalResult = taskStore->waitForTaskTerminal(taskId, std::nullopt);
  REQUIRE(terminalResult.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(terminalResult.task.taskId == taskId);
  REQUIRE(terminalResult.task.status == mcp::util::TaskStatus::kCancelled);
  REQUIRE(terminalResult.errorPayload.has_value());

  state->release();
  REQUIRE(handlerFinishedFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  REQUIRE(destroyFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  destroyFuture.get();
}

TEST_CASE("Server tools/call enforces tool-level task support negotiation", "[server][tasks][negotiation]")
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;

  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.toolsCall = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition requiredTaskTool = makeToolDefinition("requires-task");
  requiredTaskTool.execution = mcp::jsonrpc::JsonValue::object();
  (*requiredTaskTool.execution)["taskSupport"] = "required";
  server->registerTool(requiredTaskTool,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });

  mcp::server::ToolDefinition forbiddenTaskTool = makeToolDefinition("forbids-task");
  forbiddenTaskTool.execution = mcp::jsonrpc::JsonValue::object();
  (*forbiddenTaskTool.execution)["taskSupport"] = "forbidden";
  server->registerTool(forbiddenTaskTool,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request missingTaskAugmentation;
  missingTaskAugmentation.id = std::int64_t {20};
  missingTaskAugmentation.method = "tools/call";
  missingTaskAugmentation.params = mcp::jsonrpc::JsonValue::object();
  (*missingTaskAugmentation.params)["name"] = "requires-task";
  (*missingTaskAugmentation.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*missingTaskAugmentation.params)["arguments"]["value"] = "x";

  const mcp::jsonrpc::Response missingTaskResponse = dispatchRequest(*server, missingTaskAugmentation);
  assertErrorCode(missingTaskResponse, mcp::JsonRpcErrorCode::kMethodNotFound);

  mcp::jsonrpc::Request forbiddenTaskAugmentation;
  forbiddenTaskAugmentation.id = std::int64_t {21};
  forbiddenTaskAugmentation.method = "tools/call";
  forbiddenTaskAugmentation.params = mcp::jsonrpc::JsonValue::object();
  (*forbiddenTaskAugmentation.params)["name"] = "forbids-task";
  (*forbiddenTaskAugmentation.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*forbiddenTaskAugmentation.params)["arguments"]["value"] = "x";
  (*forbiddenTaskAugmentation.params)["task"] = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response forbiddenTaskResponse = dispatchRequest(*server, forbiddenTaskAugmentation);
  assertErrorCode(forbiddenTaskResponse, mcp::JsonRpcErrorCode::kMethodNotFound);
}

TEST_CASE("Server tasks/list and tasks/cancel are gated by sub-capabilities", "[server][tasks][capabilities]")
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;

  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = false;
  tasksCapability.cancel = false;
  tasksCapability.toolsCall = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition toolDefinition = makeToolDefinition("task-tool");
  toolDefinition.execution = mcp::jsonrpc::JsonValue::object();
  (*toolDefinition.execution)["taskSupport"] = "optional";
  server->registerTool(toolDefinition,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request createRequest;
  createRequest.id = std::int64_t {22};
  createRequest.method = "tools/call";
  createRequest.params = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["name"] = "task-tool";
  (*createRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["arguments"]["value"] = "x";
  (*createRequest.params)["task"] = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, createRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(createResponse).result["task"]["taskId"].as<std::string>();

  mcp::jsonrpc::Request listRequest;
  listRequest.id = std::int64_t {23};
  listRequest.method = "tasks/list";
  listRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response listResponse = dispatchRequest(*server, listRequest);
  assertErrorCode(listResponse, mcp::JsonRpcErrorCode::kMethodNotFound);

  mcp::jsonrpc::Request cancelRequest;
  cancelRequest.id = std::int64_t {24};
  cancelRequest.method = "tasks/cancel";
  cancelRequest.params = mcp::jsonrpc::JsonValue::object();
  (*cancelRequest.params)["taskId"] = taskId;
  const mcp::jsonrpc::Response cancelResponse = dispatchRequest(*server, cancelRequest);
  assertErrorCode(cancelResponse, mcp::JsonRpcErrorCode::kMethodNotFound);

  mcp::jsonrpc::Request getRequest;
  getRequest.id = std::int64_t {25};
  getRequest.method = "tasks/get";
  getRequest.params = mcp::jsonrpc::JsonValue::object();
  (*getRequest.params)["taskId"] = taskId;
  const mcp::jsonrpc::Response getResponse = dispatchRequest(*server, getRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(getResponse));

  mcp::jsonrpc::Request resultRequest;
  resultRequest.id = std::int64_t {26};
  resultRequest.method = "tasks/result";
  resultRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resultRequest.params)["taskId"] = taskId;
  const mcp::jsonrpc::Response resultResponse = dispatchRequest(*server, resultRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resultResponse));
}

TEST_CASE("Server emits tools list_changed notifications when enabled", "[server][tools][notifications]")
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  completeInitialization(*server);

  server->registerTool(makeToolDefinition("notify-tool"),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         return result;
                       });
  REQUIRE(server->unregisterTool("notify-tool"));

  std::size_t listChangedNotifications = 0;
  {
    const std::scoped_lock lock(messagesMutex);
    for (const auto &message : outboundMessages)
    {
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
        if (notification.method == "notifications/tools/list_changed")
        {
          ++listChangedNotifications;
        }
      }
    }
  }

  REQUIRE(listChangedNotifications == 2);
}

TEST_CASE("Server resources list/read/templates support pagination and blob encoding", "[server][resources][core]")
{
  mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  resourcesCapability.subscribe = true;
  resourcesCapability.listChanged = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  for (std::size_t index = 0; index < kResourcesListPageSize + 5; ++index)
  {
    const std::string uri = "resource://item-" + std::to_string(index);
    server->registerResource(makeResourceDefinition(uri, "item-" + std::to_string(index)),
                             [uri](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                             {
                               return {
                                 mcp::server::ResourceContent::text(uri, "text-content", std::string("text/plain")),
                               };
                             });
  }

  server->registerResource(
    makeResourceDefinition("resource://blob", "blob-resource"),
    [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
    {
      return {
        mcp::server::ResourceContent::blobBytes("resource://blob", std::vector<std::uint8_t> {0x01, 0x02, 0x03, 0x04}, std::string("application/octet-stream")),
      };
    });

  for (std::size_t index = 0; index < kResourceTemplatesListPageSize + 5; ++index)
  {
    server->registerResourceTemplate(makeResourceTemplate("resource://template/{id-" + std::to_string(index) + "}", "template-" + std::to_string(index)),
                                     [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                     {
                                       return {
                                         mcp::server::ResourceContent::text("resource://template/default", "template-content", std::string("text/plain")),
                                       };
                                     });
  }

  completeInitialization(*server);

  mcp::jsonrpc::Request listFirstPage;
  listFirstPage.id = kResourcesListPaginationRequestId;
  listFirstPage.method = "resources/list";
  listFirstPage.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response firstListResponse = dispatchRequest(*server, listFirstPage);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(firstListResponse));
  const auto &firstList = std::get<mcp::jsonrpc::SuccessResponse>(firstListResponse);
  REQUIRE(firstList.result["resources"].size() == kResourcesListPageSize);
  REQUIRE(firstList.result.contains("nextCursor"));

  mcp::jsonrpc::Request listSecondPage;
  listSecondPage.id = kResourcesListPaginationRequestId + 1;
  listSecondPage.method = "resources/list";
  listSecondPage.params = mcp::jsonrpc::JsonValue::object();
  (*listSecondPage.params)["cursor"] = firstList.result["nextCursor"];

  const mcp::jsonrpc::Response secondListResponse = dispatchRequest(*server, listSecondPage);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(secondListResponse));
  const auto &secondList = std::get<mcp::jsonrpc::SuccessResponse>(secondListResponse);
  REQUIRE(secondList.result["resources"].size() == 6);
  REQUIRE_FALSE(secondList.result.contains("nextCursor"));

  mcp::jsonrpc::Request readTextRequest;
  readTextRequest.id = kResourcesReadRequestId;
  readTextRequest.method = "resources/read";
  readTextRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readTextRequest.params)["uri"] = "resource://item-0";

  const mcp::jsonrpc::Response readTextResponse = dispatchRequest(*server, readTextRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(readTextResponse));
  const auto &readText = std::get<mcp::jsonrpc::SuccessResponse>(readTextResponse);
  REQUIRE(readText.result["contents"].size() == 1);
  REQUIRE(readText.result["contents"][0]["uri"].as<std::string>() == "resource://item-0");
  REQUIRE(readText.result["contents"][0]["text"].as<std::string>() == "text-content");

  mcp::jsonrpc::Request readBlobRequest;
  readBlobRequest.id = kResourcesReadRequestId + 1;
  readBlobRequest.method = "resources/read";
  readBlobRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readBlobRequest.params)["uri"] = "resource://blob";

  const mcp::jsonrpc::Response readBlobResponse = dispatchRequest(*server, readBlobRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(readBlobResponse));
  const auto &readBlob = std::get<mcp::jsonrpc::SuccessResponse>(readBlobResponse);
  REQUIRE(readBlob.result["contents"].size() == 1);
  REQUIRE(readBlob.result["contents"][0]["uri"].as<std::string>() == "resource://blob");
  REQUIRE(readBlob.result["contents"][0]["blob"].as<std::string>() == "AQIDBA==");
  REQUIRE(readBlob.result["contents"][0]["mimeType"].as<std::string>() == "application/octet-stream");

  mcp::jsonrpc::Request templatesFirstPage;
  templatesFirstPage.id = kResourceTemplatesListPaginationRequestId;
  templatesFirstPage.method = "resources/templates/list";
  templatesFirstPage.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response firstTemplateResponse = dispatchRequest(*server, templatesFirstPage);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(firstTemplateResponse));
  const auto &firstTemplatePage = std::get<mcp::jsonrpc::SuccessResponse>(firstTemplateResponse);
  REQUIRE(firstTemplatePage.result["resourceTemplates"].size() == kResourceTemplatesListPageSize);
  REQUIRE(firstTemplatePage.result.contains("nextCursor"));

  mcp::jsonrpc::Request templatesSecondPage;
  templatesSecondPage.id = kResourceTemplatesListPaginationRequestId + 1;
  templatesSecondPage.method = "resources/templates/list";
  templatesSecondPage.params = mcp::jsonrpc::JsonValue::object();
  (*templatesSecondPage.params)["cursor"] = firstTemplatePage.result["nextCursor"];

  const mcp::jsonrpc::Response secondTemplateResponse = dispatchRequest(*server, templatesSecondPage);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(secondTemplateResponse));
  const auto &secondTemplatePage = std::get<mcp::jsonrpc::SuccessResponse>(secondTemplateResponse);
  REQUIRE(secondTemplatePage.result["resourceTemplates"].size() == 5);
  REQUIRE_FALSE(secondTemplatePage.result.contains("nextCursor"));
}

TEST_CASE("Server resources/read missing URI returns resource not found", "[server][resources][errors]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  completeInitialization(*server);

  mcp::jsonrpc::Request request;
  request.id = kResourcesMissingReadRequestId;
  request.method = "resources/read";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["uri"] = "resource://missing";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kResourceNotFound);

  const auto &errorResponse = std::get<mcp::jsonrpc::ErrorResponse>(response);
  REQUIRE(errorResponse.error.code == -32002);
  REQUIRE(errorResponse.error.data.has_value());
  if (errorResponse.error.data.has_value())
  {
    REQUIRE((*errorResponse.error.data)["uri"].as<std::string>() == "resource://missing");
  }
}

TEST_CASE("Server resource subscriptions are capability-gated and emit update notifications", "[server][resources][subscriptions]")
{
  SECTION("Subscription methods are unavailable when resources.subscribe is not declared")
  {
    mcp::lifecycle::session::ResourcesCapability resourcesCapability;
    resourcesCapability.subscribe = false;

    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);

    auto server = mcp::server::Server::create(std::move(configuration));
    completeInitialization(*server);

    mcp::jsonrpc::Request subscribeRequest;
    subscribeRequest.id = kResourcesSubscribeGatingRequestId;
    subscribeRequest.method = "resources/subscribe";
    subscribeRequest.params = mcp::jsonrpc::JsonValue::object();
    (*subscribeRequest.params)["uri"] = "resource://anything";

    const mcp::jsonrpc::Response subscribeResponse = dispatchRequest(*server, subscribeRequest);
    assertErrorCode(subscribeResponse, mcp::JsonRpcErrorCode::kMethodNotFound);
  }

  SECTION("When enabled, subscribe and unsubscribe control resources/updated delivery")
  {
    mcp::lifecycle::session::ResourcesCapability resourcesCapability;
    resourcesCapability.subscribe = true;
    resourcesCapability.listChanged = true;

    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);

    auto server = mcp::server::Server::create(std::move(configuration));

    std::mutex messagesMutex;
    std::vector<mcp::jsonrpc::Message> outboundMessages;
    server->setOutboundMessageSender(
      [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
      {
        const std::scoped_lock lock(messagesMutex);
        outboundMessages.push_back(std::move(message));
      });

    completeInitialization(*server);

    server->registerResource(makeResourceDefinition("resource://subscribed", "subscribed"),
                             [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                             {
                               return {
                                 mcp::server::ResourceContent::text("resource://subscribed", "value"),
                               };
                             });

    mcp::jsonrpc::RequestContext subscriberContext;
    subscriberContext.sessionId = "session-a";

    mcp::jsonrpc::Request subscribeRequest;
    subscribeRequest.id = kResourcesSubscribeRequestId;
    subscribeRequest.method = "resources/subscribe";
    subscribeRequest.params = mcp::jsonrpc::JsonValue::object();
    (*subscribeRequest.params)["uri"] = "resource://subscribed";

    const mcp::jsonrpc::Response subscribeResponse = dispatchRequest(*server, subscribeRequest, subscriberContext);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(subscribeResponse));

    REQUIRE(server->notifyResourceUpdated("resource://subscribed", subscriberContext));

    mcp::jsonrpc::RequestContext otherContext;
    otherContext.sessionId = "session-b";
    REQUIRE_FALSE(server->notifyResourceUpdated("resource://subscribed", otherContext));

    mcp::jsonrpc::Request unsubscribeRequest;
    unsubscribeRequest.id = kResourcesUnsubscribeRequestId;
    unsubscribeRequest.method = "resources/unsubscribe";
    unsubscribeRequest.params = mcp::jsonrpc::JsonValue::object();
    (*unsubscribeRequest.params)["uri"] = "resource://subscribed";

    const mcp::jsonrpc::Response unsubscribeResponse = dispatchRequest(*server, unsubscribeRequest, subscriberContext);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(unsubscribeResponse));

    REQUIRE_FALSE(server->notifyResourceUpdated("resource://subscribed", subscriberContext));

    std::size_t updatedNotifications = 0;
    std::size_t listChangedNotifications = 0;
    {
      const std::scoped_lock lock(messagesMutex);
      for (const auto &message : outboundMessages)
      {
        if (!std::holds_alternative<mcp::jsonrpc::Notification>(message))
        {
          continue;
        }

        const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
        if (notification.method == "notifications/resources/updated")
        {
          ++updatedNotifications;
        }
        if (notification.method == "notifications/resources/list_changed")
        {
          ++listChangedNotifications;
        }
      }
    }

    REQUIRE(updatedNotifications == 1);
    REQUIRE(listChangedNotifications == 1);
  }
}

TEST_CASE("Server prompts list supports cursor pagination", "[server][prompts][list]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, mcp::lifecycle::session::PromptsCapability {}, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  for (std::size_t index = 0; index < kPromptsListPageSize + 5; ++index)
  {
    server->registerPrompt(makePromptDefinition("prompt-" + std::to_string(index)),
                           [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                           {
                             mcp::server::PromptGetResult result;
                             mcp::server::PromptMessage message;
                             message.role = "user";
                             message.content = mcp::jsonrpc::JsonValue::object();
                             message.content["type"] = "text";
                             message.content["text"] = "hello";
                             result.messages.push_back(std::move(message));
                             return result;
                           });
  }

  completeInitialization(*server);

  mcp::jsonrpc::Request firstPageRequest;
  firstPageRequest.id = kPromptsListPaginationRequestId;
  firstPageRequest.method = "prompts/list";
  firstPageRequest.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response firstPageResponse = dispatchRequest(*server, firstPageRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(firstPageResponse));
  const auto &firstPage = std::get<mcp::jsonrpc::SuccessResponse>(firstPageResponse);
  REQUIRE(firstPage.result["prompts"].size() == kPromptsListPageSize);
  REQUIRE(firstPage.result.contains("nextCursor"));

  mcp::jsonrpc::Request secondPageRequest;
  secondPageRequest.id = kPromptsListPaginationRequestId + 1;
  secondPageRequest.method = "prompts/list";
  secondPageRequest.params = mcp::jsonrpc::JsonValue::object();
  (*secondPageRequest.params)["cursor"] = firstPage.result["nextCursor"];

  const mcp::jsonrpc::Response secondPageResponse = dispatchRequest(*server, secondPageRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(secondPageResponse));
  const auto &secondPage = std::get<mcp::jsonrpc::SuccessResponse>(secondPageResponse);
  REQUIRE(secondPage.result["prompts"].size() == 5);
  REQUIRE_FALSE(secondPage.result.contains("nextCursor"));

  mcp::jsonrpc::Request invalidCursorRequest;
  invalidCursorRequest.id = kPromptsListPaginationRequestId + 2;
  invalidCursorRequest.method = "prompts/list";
  invalidCursorRequest.params = mcp::jsonrpc::JsonValue::object();
  (*invalidCursorRequest.params)["cursor"] = "not-a-valid-cursor";

  const mcp::jsonrpc::Response invalidCursorResponse = dispatchRequest(*server, invalidCursorRequest);
  assertErrorCode(invalidCursorResponse, mcp::JsonRpcErrorCode::kInvalidParams);
}

TEST_CASE("Server list endpoint cursors are opaque, stable, and endpoint-scoped", "[server][utilities][pagination][list]")
{
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = true;
  tasksCapability.toolsCall = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt,
                                                                           std::nullopt,
                                                                           mcp::lifecycle::session::PromptsCapability {},
                                                                           mcp::lifecycle::session::ResourcesCapability {},
                                                                           mcp::lifecycle::session::ToolsCapability {},
                                                                           tasksCapability,
                                                                           std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  for (std::size_t index = 0; index < kToolsListPageSize + 3; ++index)
  {
    server->registerTool(makeToolDefinition("tool-page-" + std::to_string(index)),
                         [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           mcp::server::CallToolResult result;
                           result.content = mcp::jsonrpc::JsonValue::array();
                           return result;
                         });
  }

  for (std::size_t index = 0; index < kResourcesListPageSize + 3; ++index)
  {
    const std::string uri = "resource://page-" + std::to_string(index);
    server->registerResource(makeResourceDefinition(uri, "resource-page-" + std::to_string(index)),
                             [uri](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                             {
                               return {
                                 mcp::server::ResourceContent::text(uri, "payload", std::string("text/plain")),
                               };
                             });
  }

  for (std::size_t index = 0; index < kPromptsListPageSize + 3; ++index)
  {
    server->registerPrompt(makePromptDefinition("prompt-page-" + std::to_string(index)),
                           [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                           {
                             mcp::server::PromptGetResult result;
                             mcp::server::PromptMessage message;
                             message.role = "assistant";
                             message.content = mcp::jsonrpc::JsonValue::object();
                             message.content["type"] = "text";
                             message.content["text"] = "ok";
                             result.messages.push_back(std::move(message));
                             return result;
                           });
  }

  mcp::server::ToolDefinition taskTool = makeToolDefinition("task-page-tool");
  taskTool.execution = mcp::jsonrpc::JsonValue::object();
  (*taskTool.execution)["taskSupport"] = "optional";
  server->registerTool(taskTool,
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
                         content["type"] = "text";
                         content["text"] = "task";
                         result.content.push_back(std::move(content));
                         return result;
                       });

  completeInitialization(*server);

  mcp::jsonrpc::RequestContext taskContext;
  taskContext.authContext = "auth-pagination";
  for (std::size_t index = 0; index < kTasksListPageSize + 3; ++index)
  {
    mcp::jsonrpc::Request taskCall;
    taskCall.id = static_cast<std::int64_t>(4000 + index);
    taskCall.method = "tools/call";
    taskCall.params = mcp::jsonrpc::JsonValue::object();
    (*taskCall.params)["name"] = "task-page-tool";
    (*taskCall.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*taskCall.params)["arguments"]["value"] = "v";
    (*taskCall.params)["task"] = mcp::jsonrpc::JsonValue::object();

    const mcp::jsonrpc::Response taskCallResponse = dispatchRequest(*server, taskCall, taskContext);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(taskCallResponse));
  }

  mcp::jsonrpc::Request toolsList;
  toolsList.id = std::int64_t {5001};
  toolsList.method = "tools/list";
  toolsList.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response toolsListResponse = dispatchRequest(*server, toolsList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(toolsListResponse));
  const auto &toolsFirstPage = std::get<mcp::jsonrpc::SuccessResponse>(toolsListResponse);
  REQUIRE(toolsFirstPage.result["tools"].size() == kToolsListPageSize);
  REQUIRE(toolsFirstPage.result.contains("nextCursor"));
  const std::string toolsCursor = toolsFirstPage.result["nextCursor"].as<std::string>();
  REQUIRE(toolsCursor != std::to_string(kToolsListPageSize));

  toolsList.id = std::int64_t {5006};
  const mcp::jsonrpc::Response toolsListStableResponse = dispatchRequest(*server, toolsList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(toolsListStableResponse));
  const auto &toolsStablePage = std::get<mcp::jsonrpc::SuccessResponse>(toolsListStableResponse);
  REQUIRE(toolsStablePage.result["nextCursor"].as<std::string>() == toolsCursor);

  mcp::jsonrpc::Request resourcesList;
  resourcesList.id = std::int64_t {5002};
  resourcesList.method = "resources/list";
  resourcesList.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response resourcesListResponse = dispatchRequest(*server, resourcesList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resourcesListResponse));
  const auto &resourcesFirstPage = std::get<mcp::jsonrpc::SuccessResponse>(resourcesListResponse);
  REQUIRE(resourcesFirstPage.result["resources"].size() == kResourcesListPageSize);
  REQUIRE(resourcesFirstPage.result.contains("nextCursor"));
  const std::string resourcesCursor = resourcesFirstPage.result["nextCursor"].as<std::string>();
  REQUIRE(resourcesCursor != std::to_string(kResourcesListPageSize));

  resourcesList.id = std::int64_t {5007};
  const mcp::jsonrpc::Response resourcesListStableResponse = dispatchRequest(*server, resourcesList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resourcesListStableResponse));
  const auto &resourcesStablePage = std::get<mcp::jsonrpc::SuccessResponse>(resourcesListStableResponse);
  REQUIRE(resourcesStablePage.result["nextCursor"].as<std::string>() == resourcesCursor);

  mcp::jsonrpc::Request promptsList;
  promptsList.id = std::int64_t {5003};
  promptsList.method = "prompts/list";
  promptsList.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response promptsListResponse = dispatchRequest(*server, promptsList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(promptsListResponse));
  const auto &promptsFirstPage = std::get<mcp::jsonrpc::SuccessResponse>(promptsListResponse);
  REQUIRE(promptsFirstPage.result["prompts"].size() == kPromptsListPageSize);
  REQUIRE(promptsFirstPage.result.contains("nextCursor"));
  const std::string promptsCursor = promptsFirstPage.result["nextCursor"].as<std::string>();
  REQUIRE(promptsCursor != std::to_string(kPromptsListPageSize));

  promptsList.id = std::int64_t {5008};
  const mcp::jsonrpc::Response promptsListStableResponse = dispatchRequest(*server, promptsList);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(promptsListStableResponse));
  const auto &promptsStablePage = std::get<mcp::jsonrpc::SuccessResponse>(promptsListStableResponse);
  REQUIRE(promptsStablePage.result["nextCursor"].as<std::string>() == promptsCursor);

  mcp::jsonrpc::Request tasksList;
  tasksList.id = std::int64_t {5004};
  tasksList.method = "tasks/list";
  tasksList.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response tasksListResponse = dispatchRequest(*server, tasksList, taskContext);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tasksListResponse));
  const auto &tasksFirstPage = std::get<mcp::jsonrpc::SuccessResponse>(tasksListResponse);
  REQUIRE(tasksFirstPage.result["tasks"].size() == kTasksListPageSize);
  REQUIRE(tasksFirstPage.result.contains("nextCursor"));
  const std::string tasksCursor = tasksFirstPage.result["nextCursor"].as<std::string>();
  REQUIRE(tasksCursor != std::to_string(kTasksListPageSize));

  tasksList.id = std::int64_t {5009};
  const mcp::jsonrpc::Response tasksListStableResponse = dispatchRequest(*server, tasksList, taskContext);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tasksListStableResponse));
  const auto &tasksStablePage = std::get<mcp::jsonrpc::SuccessResponse>(tasksListStableResponse);
  REQUIRE(tasksStablePage.result["nextCursor"].as<std::string>() == tasksCursor);

  mcp::jsonrpc::Request tasksSecondPage;
  tasksSecondPage.id = std::int64_t {5005};
  tasksSecondPage.method = "tasks/list";
  tasksSecondPage.params = mcp::jsonrpc::JsonValue::object();
  (*tasksSecondPage.params)["cursor"] = tasksCursor;
  const mcp::jsonrpc::Response tasksSecondPageResponse = dispatchRequest(*server, tasksSecondPage, taskContext);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tasksSecondPageResponse));
  const auto &tasksPageTwo = std::get<mcp::jsonrpc::SuccessResponse>(tasksSecondPageResponse);
  REQUIRE(tasksPageTwo.result["tasks"].size() == 3);
  REQUIRE_FALSE(tasksPageTwo.result.contains("nextCursor"));

  mcp::jsonrpc::Request toolsWithTaskCursor;
  toolsWithTaskCursor.id = std::int64_t {5101};
  toolsWithTaskCursor.method = "tools/list";
  toolsWithTaskCursor.params = mcp::jsonrpc::JsonValue::object();
  (*toolsWithTaskCursor.params)["cursor"] = tasksCursor;
  assertErrorCode(dispatchRequest(*server, toolsWithTaskCursor), mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request resourcesWithToolsCursor;
  resourcesWithToolsCursor.id = std::int64_t {5102};
  resourcesWithToolsCursor.method = "resources/list";
  resourcesWithToolsCursor.params = mcp::jsonrpc::JsonValue::object();
  (*resourcesWithToolsCursor.params)["cursor"] = toolsCursor;
  assertErrorCode(dispatchRequest(*server, resourcesWithToolsCursor), mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request promptsWithResourcesCursor;
  promptsWithResourcesCursor.id = std::int64_t {5103};
  promptsWithResourcesCursor.method = "prompts/list";
  promptsWithResourcesCursor.params = mcp::jsonrpc::JsonValue::object();
  (*promptsWithResourcesCursor.params)["cursor"] = resourcesCursor;
  assertErrorCode(dispatchRequest(*server, promptsWithResourcesCursor), mcp::JsonRpcErrorCode::kInvalidParams);

  mcp::jsonrpc::Request tasksWithPromptsCursor;
  tasksWithPromptsCursor.id = std::int64_t {5104};
  tasksWithPromptsCursor.method = "tasks/list";
  tasksWithPromptsCursor.params = mcp::jsonrpc::JsonValue::object();
  (*tasksWithPromptsCursor.params)["cursor"] = promptsCursor;
  assertErrorCode(dispatchRequest(*server, tasksWithPromptsCursor, taskContext), mcp::JsonRpcErrorCode::kInvalidParams);
}

TEST_CASE("Server prompts/get validates required and unknown arguments", "[server][prompts][get]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, mcp::lifecycle::session::PromptsCapability {}, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::size_t invocationCount = 0;
  server->registerPrompt(makePromptDefinition("explain-topic"),
                         [&invocationCount](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
                         {
                           ++invocationCount;

                           mcp::server::PromptGetResult result;
                           result.description = "Explain a topic";

                           mcp::server::PromptMessage message;
                           message.role = "user";
                           message.content = mcp::jsonrpc::JsonValue::object();
                           message.content["type"] = "text";
                           message.content["text"] = "Explain: " + context.arguments["topic"].as<std::string>();
                           result.messages.push_back(std::move(message));
                           return result;
                         });

  completeInitialization(*server);

  mcp::jsonrpc::Request missingArgumentRequest;
  missingArgumentRequest.id = kPromptsGetMissingArgumentRequestId;
  missingArgumentRequest.method = "prompts/get";
  missingArgumentRequest.params = mcp::jsonrpc::JsonValue::object();
  (*missingArgumentRequest.params)["name"] = "explain-topic";

  const mcp::jsonrpc::Response missingArgumentResponse = dispatchRequest(*server, missingArgumentRequest);
  assertErrorCode(missingArgumentResponse, mcp::JsonRpcErrorCode::kInvalidParams);
  REQUIRE(invocationCount == 0);

  mcp::jsonrpc::Request unknownArgumentRequest;
  unknownArgumentRequest.id = kPromptsGetUnknownArgumentRequestId;
  unknownArgumentRequest.method = "prompts/get";
  unknownArgumentRequest.params = mcp::jsonrpc::JsonValue::object();
  (*unknownArgumentRequest.params)["name"] = "explain-topic";
  (*unknownArgumentRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*unknownArgumentRequest.params)["arguments"]["topic"] = "mcp";
  (*unknownArgumentRequest.params)["arguments"]["extra"] = "unexpected";

  const mcp::jsonrpc::Response unknownArgumentResponse = dispatchRequest(*server, unknownArgumentRequest);
  assertErrorCode(unknownArgumentResponse, mcp::JsonRpcErrorCode::kInvalidParams);
  REQUIRE(invocationCount == 0);

  mcp::jsonrpc::Request invalidArgumentTypeRequest;
  invalidArgumentTypeRequest.id = kPromptsGetInvalidArgumentTypeRequestId;
  invalidArgumentTypeRequest.method = "prompts/get";
  invalidArgumentTypeRequest.params = mcp::jsonrpc::JsonValue::object();
  (*invalidArgumentTypeRequest.params)["name"] = "explain-topic";
  (*invalidArgumentTypeRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*invalidArgumentTypeRequest.params)["arguments"]["topic"] = 42;

  const mcp::jsonrpc::Response invalidArgumentTypeResponse = dispatchRequest(*server, invalidArgumentTypeRequest);
  assertErrorCode(invalidArgumentTypeResponse, mcp::JsonRpcErrorCode::kInvalidParams);
  REQUIRE(invocationCount == 0);

  mcp::jsonrpc::Request validRequest;
  validRequest.id = kPromptsGetRequestId;
  validRequest.method = "prompts/get";
  validRequest.params = mcp::jsonrpc::JsonValue::object();
  (*validRequest.params)["name"] = "explain-topic";
  (*validRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*validRequest.params)["arguments"]["topic"] = "pagination";

  const mcp::jsonrpc::Response validResponse = dispatchRequest(*server, validRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(validResponse));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(validResponse);
  REQUIRE(success.result["description"].as<std::string>() == "Explain a topic");
  REQUIRE(success.result["messages"].size() == 1);
  REQUIRE(success.result["messages"][0]["role"].as<std::string>() == "user");
  REQUIRE(success.result["messages"][0]["content"]["type"].as<std::string>() == "text");
  REQUIRE(success.result["messages"][0]["content"]["text"].as<std::string>() == "Explain: pagination");
  REQUIRE(invocationCount == 1);
}

TEST_CASE("Server emits prompts list_changed notifications when enabled", "[server][prompts][notifications]")
{
  mcp::lifecycle::session::PromptsCapability promptsCapability;
  promptsCapability.listChanged = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, promptsCapability, std::nullopt, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  std::mutex messagesMutex;
  std::vector<mcp::jsonrpc::Message> outboundMessages;
  server->setOutboundMessageSender(
    [&messagesMutex, &outboundMessages](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(messagesMutex);
      outboundMessages.push_back(std::move(message));
    });

  completeInitialization(*server);

  server->registerPrompt(makePromptDefinition("notify-prompt"),
                         [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                         {
                           mcp::server::PromptGetResult result;
                           mcp::server::PromptMessage message;
                           message.role = "assistant";
                           message.content = mcp::jsonrpc::JsonValue::object();
                           message.content["type"] = "text";
                           message.content["text"] = "ok";
                           result.messages.push_back(std::move(message));
                           return result;
                         });
  REQUIRE(server->unregisterPrompt("notify-prompt"));

  std::size_t listChangedNotifications = 0;
  {
    const std::scoped_lock lock(messagesMutex);
    for (const auto &message : outboundMessages)
    {
      if (!std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        continue;
      }

      const auto &notification = std::get<mcp::jsonrpc::Notification>(message);
      if (notification.method == "notifications/prompts/list_changed")
      {
        ++listChangedNotifications;
      }
    }
  }

  REQUIRE(listChangedNotifications == 2);
}

TEST_CASE("Server returns method not found for unregistered methods", "[server][core][dispatch]")
{
  auto server = mcp::server::Server::create();
  completeInitialization(*server);

  mcp::jsonrpc::Request request;
  request.id = kUnknownMethodRequestId;
  request.method = "unknown/method";
  request.params = mcp::jsonrpc::JsonValue::object();

  const mcp::jsonrpc::Response response = dispatchRequest(*server, request);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kMethodNotFound);
}

TEST_CASE("Server resources read matches reserved {+path} template", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("file:///{+path}", "files"),
                                   [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text(context.uri, context.templateVariables.at("path"), std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourceTemplateReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "file:///src/main.cpp";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
  REQUIRE(success.result["contents"][0]["text"].as<std::string>() == "src/main.cpp");
}

TEST_CASE("Server resources read matches template URI and returns handler content", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://tpl/{tenantId}/{entityId}", "tpl-resource"),
                                   [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     const std::string content = "tenant=" + context.templateVariables.at("tenantId") + ",entity=" + context.templateVariables.at("entityId");
                                     return {
                                       mcp::server::ResourceContent::text(context.uri, content, std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourceTemplateReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "resource://tpl/acme/42";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
  REQUIRE(success.result["contents"][0]["text"].as<std::string>() == "tenant=acme,entity=42");
}

TEST_CASE("Server resources read matches second template when first does not match", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://alpha/{x}", "alpha"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://alpha/default", "from-alpha", std::string("text/plain")),
                                     };
                                   });

  server->registerResourceTemplate(makeResourceTemplate("resource://beta/{y}", "beta"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://beta/default", "from-beta", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourceTemplateReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "resource://beta/99";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
  REQUIRE(success.result["contents"][0]["text"].as<std::string>() == "from-beta");
}

TEST_CASE("Server resources read returns not found when URI matches no template", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://tpl/{id}", "tpl"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://tpl/default", "content", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourcesMissingReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "resource://other/missing";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kResourceNotFound);
}

TEST_CASE("Server resources read favours exact resource over matching template", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResource(makeResourceDefinition("resource://items/42", "exact-item"),
                           [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                           {
                             return {
                               mcp::server::ResourceContent::text("resource://items/42", "exact-match", std::string("text/plain")),
                             };
                           });

  server->registerResourceTemplate(makeResourceTemplate("resource://items/{id}", "tpl-items"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://items/default", "template-match", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourcesReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "resource://items/42";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(response);
  REQUIRE(success.result["contents"][0]["text"].as<std::string>() == "exact-match");
}

TEST_CASE("Server unregister resource template removes it from read routing", "[server][resources][template]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://tpl/{id}", "tpl"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://tpl/default", "tpl-content", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  REQUIRE(server->unregisterResourceTemplate("resource://tpl/{id}"));

  mcp::jsonrpc::Request readRequest;
  readRequest.id = kResourcesMissingReadRequestId;
  readRequest.method = "resources/read";
  readRequest.params = mcp::jsonrpc::JsonValue::object();
  (*readRequest.params)["uri"] = "resource://tpl/abc";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, readRequest);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kResourceNotFound);
}

TEST_CASE("Server subscribe succeeds for URI matching a resource template", "[server][resources][template]")
{
  mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  resourcesCapability.subscribe = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://tpl/{itemId}", "tpl"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://tpl/default", "content", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  mcp::jsonrpc::Request subscribeRequest;
  subscribeRequest.id = kResourceTemplateSubscribeRequestId;
  subscribeRequest.method = "resources/subscribe";
  subscribeRequest.params = mcp::jsonrpc::JsonValue::object();
  (*subscribeRequest.params)["uri"] = "resource://tpl/myItem";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, subscribeRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
}

TEST_CASE("Server subscribe fails for template URI after template is unregistered", "[server][resources][template]")
{
  mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  resourcesCapability.subscribe = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, std::nullopt, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResourceTemplate(makeResourceTemplate("resource://tpl/{itemId}", "tpl"),
                                   [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                                   {
                                     return {
                                       mcp::server::ResourceContent::text("resource://tpl/default", "content", std::string("text/plain")),
                                     };
                                   });

  completeInitialization(*server);

  REQUIRE(server->unregisterResourceTemplate("resource://tpl/{itemId}"));

  mcp::jsonrpc::Request subscribeRequest;
  subscribeRequest.id = kResourceTemplateSubscribeAfterUnregisterRequestId;
  subscribeRequest.method = "resources/subscribe";
  subscribeRequest.params = mcp::jsonrpc::JsonValue::object();
  (*subscribeRequest.params)["uri"] = "resource://tpl/myItem";

  const mcp::jsonrpc::Response response = dispatchRequest(*server, subscribeRequest);
  assertErrorCode(response, mcp::JsonRpcErrorCode::kResourceNotFound);
}

// NOLINTEND(readability-function-cognitive-complexity)

static auto makeModernEnvelope(std::string_view method, std::int64_t requestId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = std::string(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"]["io.modelcontextprotocol/protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*request.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  return request;
}

static auto makeModernReadResourceRequest(std::int64_t requestId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request = makeModernEnvelope("resources/read", requestId);
  (*request.params)["uri"] = "resource://items/1";
  return request;
}

static auto makeLegacyToolsListRequest(std::int64_t requestId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = "tools/list";
  request.params = mcp::jsonrpc::JsonValue::object();
  return request;
}

static auto makeLegacyReadResourceRequest(std::int64_t requestId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = "resources/read";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["uri"] = "resource://items/1";
  return request;
}

static auto toolNamesFromResult(const mcp::jsonrpc::JsonValue &result) -> std::vector<std::string>
{
  std::vector<std::string> names;
  for (const auto &tool : result["tools"].array_range())
  {
    names.push_back(tool["name"].as<std::string>());
  }
  return names;
}

TEST_CASE("Server cacheable list results carry ttlMs/cacheScope for modern requests only", "[server][caching][list]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt,
                                                                           std::nullopt,
                                                                           mcp::lifecycle::session::PromptsCapability {},
                                                                           mcp::lifecycle::session::ResourcesCapability {},
                                                                           mcp::lifecycle::session::ToolsCapability {},
                                                                           std::nullopt,
                                                                           std::nullopt);
  configuration.toolsListCacheControl = mcp::server::CacheControl {std::chrono::milliseconds(300000), mcp::server::CacheScope::kPublic};

  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerTool(makeToolDefinition("echo"), emptyToolHandler);
  completeInitialization(*server);

  SECTION("Modern tools/list carries the configured hints")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernEnvelope("tools/list", 9001));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(result.contains("ttlMs"));
    REQUIRE(result["ttlMs"].as<std::int64_t>() == 300000);
    REQUIRE(result.contains("cacheScope"));
    REQUIRE(result["cacheScope"].as<std::string>() == "public");
  }

  SECTION("Legacy tools/list carries no caching hints")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeLegacyToolsListRequest(9002));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE_FALSE(result.contains("ttlMs"));
    REQUIRE_FALSE(result.contains("cacheScope"));
  }
}

TEST_CASE("Server modern list results default to ttlMs 0 and private scope", "[server][caching][list]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt,
                                                                           std::nullopt,
                                                                           mcp::lifecycle::session::PromptsCapability {},
                                                                           mcp::lifecycle::session::ResourcesCapability {},
                                                                           mcp::lifecycle::session::ToolsCapability {},
                                                                           std::nullopt,
                                                                           std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));

  SECTION("Modern prompts/list defaults to ttlMs 0 and private scope")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernEnvelope("prompts/list", 9010));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(result.contains("ttlMs"));
    REQUIRE(result["ttlMs"].as<std::int64_t>() == 0);
    REQUIRE(result.contains("cacheScope"));
    REQUIRE(result["cacheScope"].as<std::string>() == "private");
  }

  SECTION("Modern resources/templates/list defaults to ttlMs 0 and private scope")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernEnvelope("resources/templates/list", 9011));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(result.contains("ttlMs"));
    REQUIRE(result["ttlMs"].as<std::int64_t>() == 0);
    REQUIRE(result.contains("cacheScope"));
    REQUIRE(result["cacheScope"].as<std::string>() == "private");
  }
}

TEST_CASE("Server resources/read carries caching hints for modern requests only", "[server][caching][read]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);
  configuration.resourcesReadCacheControl = mcp::server::CacheControl {std::chrono::milliseconds(60000), mcp::server::CacheScope::kPrivate};

  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerResource(makeResourceDefinition("resource://items/1", "item"),
                           [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                           {
                             mcp::server::ResourceContent content;
                             content.kind = mcp::server::ResourceContentKind::kText;
                             content.value = "hello";
                             return {content};
                           });
  completeInitialization(*server);

  SECTION("Modern resources/read carries the configured hints")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernReadResourceRequest(9020));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(result.contains("contents"));
    REQUIRE(result.contains("ttlMs"));
    REQUIRE(result["ttlMs"].as<std::int64_t>() == 60000);
    REQUIRE(result.contains("cacheScope"));
    REQUIRE(result["cacheScope"].as<std::string>() == "private");
  }

  SECTION("Legacy resources/read carries no caching hints")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeLegacyReadResourceRequest(9021));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(result.contains("contents"));
    REQUIRE_FALSE(result.contains("ttlMs"));
    REQUIRE_FALSE(result.contains("cacheScope"));
  }
}

TEST_CASE("Server tools/list ordering is deterministic by name in modern mode with configurable override", "[server][caching][tools][ordering]")
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);

  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerTool(makeToolDefinition("zeta"), emptyToolHandler);
  server->registerTool(makeToolDefinition("alpha"), emptyToolHandler);
  server->registerTool(makeToolDefinition("mike"), emptyToolHandler);
  completeInitialization(*server);

  SECTION("Modern default sorts tools by name")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernEnvelope("tools/list", 9030));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    const std::vector<std::string> names = toolNamesFromResult(result);
    REQUIRE(names == std::vector<std::string> {"alpha", "mike", "zeta"});
  }

  SECTION("Legacy preserves registration order")
  {
    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeLegacyToolsListRequest(9031));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    const std::vector<std::string> names = toolNamesFromResult(result);
    REQUIRE(names == std::vector<std::string> {"zeta", "alpha", "mike"});
  }
}

TEST_CASE("Server tools/list ordering override applies in both modes", "[server][caching][tools][ordering]")
{
  SECTION("Registration-order override applies in modern mode")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    configuration.toolListOrdering = mcp::server::ToolListOrdering::kRegistrationOrder;

    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition("zeta"), emptyToolHandler);
    server->registerTool(makeToolDefinition("alpha"), emptyToolHandler);

    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeModernEnvelope("tools/list", 9040));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(toolNamesFromResult(result) == std::vector<std::string> {"zeta", "alpha"});
  }

  SECTION("By-name override applies in legacy mode")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    configuration.toolListOrdering = mcp::server::ToolListOrdering::kByName;

    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition("zeta"), emptyToolHandler);
    server->registerTool(makeToolDefinition("alpha"), emptyToolHandler);
    completeInitialization(*server);

    const mcp::jsonrpc::Response response = dispatchRequest(*server, makeLegacyToolsListRequest(9041));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
    const auto &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    REQUIRE(toolNamesFromResult(result) == std::vector<std::string> {"alpha", "zeta"});
  }
}

TEST_CASE("Server::stop guarantees no task worker touches callbacks after stop returns and handles self-stop without deadlock", "[server][tasks][teardown][TSK-N-461]")
{
  SECTION("No worker runs or reports errors after stop returns, and a stopped server spawns no new worker")
  {
    struct SharedState
    {
      std::promise<void> workerEntered;
      std::promise<void> fallbackRelease;
      std::shared_future<void> fallbackReleaseFuture = fallbackRelease.get_future().share();
      std::once_flag releaseOnce;
      std::atomic<bool> stopReturned {false};
      std::atomic<bool> workerExited {false};
      std::atomic<int> postStopTouches {0};
      std::atomic<int> postStopWorkStarts {0};

      auto release() -> void
      {
        std::call_once(releaseOnce, [this]() -> void { fallbackRelease.set_value(); });
      }
    };
    const auto state = std::make_shared<SharedState>();
    struct ReleaseGuard
    {
      std::shared_ptr<SharedState> state;
      ~ReleaseGuard() { state->release(); }
    } guard {state};

    mcp::lifecycle::session::ToolsCapability toolsCapability;
    mcp::lifecycle::session::TasksCapability tasksCapability;
    tasksCapability.cancel = true;

    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
    configuration.sessionOptions.errorReporter = [state](const mcp::sdk::ErrorEvent &) -> void
    {
      if (state->stopReturned.load())
      {
        state->postStopTouches.fetch_add(1);
      }
    };

    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition("blocking-worker"),
                         [state](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           return mcp::server::CallToolResult::runAsTask(
                             [state](mcp::server::ToolTaskContext &task) -> mcp::server::CallToolResult
                             {
                               state->workerEntered.set_value();
                               task.onCancel([state]() -> void { state->release(); });
                               static_cast<void>(state->fallbackReleaseFuture.wait_for(std::chrono::seconds {10}));
                               if (state->stopReturned.load())
                               {
                                 state->postStopTouches.fetch_add(1);
                               }
                               state->workerExited.store(true);
                               return mcp::server::CallToolResult::text("done");
                             });
                         });
    server->registerTool(makeToolDefinition("post-stop-worker"),
                         [state](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           return mcp::server::CallToolResult::runAsTask(
                             [state](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                             {
                               state->postStopWorkStarts.fetch_add(1);
                               return mcp::server::CallToolResult::text("never");
                             });
                         });

    mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 9101);
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "blocking-worker";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["arguments"]["value"] = "x";

    const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
    REQUIRE(state->workerEntered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    server->stop();
    state->stopReturned.store(true);

    REQUIRE(state->workerExited.load());
    REQUIRE(state->postStopTouches.load() == 0);

    // Calling a task tool on a stopped server must not start a worker.
    mcp::jsonrpc::Request postStopCall = makeModernEnvelope("tools/call", 9102);
    (*postStopCall.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
    (*postStopCall.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
    (*postStopCall.params)["name"] = "post-stop-worker";
    (*postStopCall.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*postStopCall.params)["arguments"]["value"] = "x";
    static_cast<void>(dispatchRequest(*server, postStopCall));
    REQUIRE(state->postStopWorkStarts.load() == 0);
  }

  SECTION("Calling Server::stop from inside a task worker does not deadlock and a subsequent external stop joins")
  {
    struct SelfStopState
    {
      std::promise<void> selfStopReturned;
      std::promise<void> releaseWorker;
      std::shared_future<void> releaseWorkerFuture = releaseWorker.get_future().share();
      std::once_flag releaseOnce;
      std::atomic<bool> workerDone {false};

      auto release() -> void
      {
        std::call_once(releaseOnce, [this]() -> void { releaseWorker.set_value(); });
      }
    };
    const auto state = std::make_shared<SelfStopState>();
    struct ReleaseGuard
    {
      std::shared_ptr<SelfStopState> state;
      ~ReleaseGuard() { state->release(); }
    } guard {state};

    mcp::lifecycle::session::ToolsCapability toolsCapability;
    mcp::lifecycle::session::TasksCapability tasksCapability;
    tasksCapability.cancel = true;

    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
    auto server = mcp::server::Server::create(std::move(configuration));
    std::weak_ptr<mcp::server::Server> weakServer = server;

    server->registerTool(makeToolDefinition("self-stop-tool"),
                         [state, weakServer](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                         {
                           return mcp::server::CallToolResult::runAsTask(
                             [state, weakServer](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                             {
                               if (const auto owner = weakServer.lock())
                               {
                                 owner->stop();
                               }
                               state->selfStopReturned.set_value();
                               static_cast<void>(state->releaseWorkerFuture.wait_for(std::chrono::seconds {10}));
                               state->workerDone.store(true);
                               return mcp::server::CallToolResult::text("stopped");
                             });
                         });

    mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 9103);
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "self-stop-tool";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["arguments"]["value"] = "x";

    const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
    REQUIRE(state->selfStopReturned.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    std::future<void> externalStop = std::async(std::launch::async, [&server]() -> void { server->stop(); });
    state->release();
    REQUIRE(externalStop.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    externalStop.get();
    REQUIRE(state->workerDone.load());
  }
}

TEST_CASE("Server::stop aborts in-flight legacy sendRequest futures and cancels legacy tasks before joining", "[server][tasks][teardown][TSK-P-780]")
{
  struct SharedState
  {
    std::promise<mcp::jsonrpc::RequestId> outboundSent;
    std::once_flag outboundOnce;
    std::atomic<bool> workerSawError {false};
    std::atomic<bool> workerExited {false};
  };
  const auto state = std::make_shared<SharedState>();

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.toolsCall = true;
  auto taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.taskStore = taskStore;

  auto server = mcp::server::Server::create(std::move(configuration));
  std::weak_ptr<mcp::server::Server> weakServer = server;

  server->setOutboundMessageSender(
    [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &message) -> void
    {
      if (std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        const mcp::jsonrpc::RequestId reqId = std::get<mcp::jsonrpc::Request>(message).id;
        std::call_once(state->outboundOnce, [state, reqId]() -> void { state->outboundSent.set_value(reqId); });
      }
    });

  mcp::server::ToolDefinition toolDefinition = makeToolDefinition("legacy-sendrequest-task");
  toolDefinition.execution = mcp::jsonrpc::JsonValue::object();
  (*toolDefinition.execution)["taskSupport"] = "optional";

  server->registerTool(toolDefinition,
                       [state, weakServer](const mcp::server::ToolCallContext &callContext) -> mcp::server::CallToolResult
                       {
                         if (const auto owner = weakServer.lock())
                         {
                           mcp::jsonrpc::Request outbound;
                           outbound.id = std::int64_t {78001};
                           outbound.method = "elicitation/create";
                           outbound.params = mcp::jsonrpc::JsonValue::object();
                           // Default options: timeout == 0ms (no timeout).
                           const mcp::jsonrpc::Response reply = owner->sendRequest(callContext.requestContext, std::move(outbound)).get();
                           state->workerSawError.store(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(reply));
                         }
                         state->workerExited.store(true);
                         return mcp::server::CallToolResult::text("done");
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request createRequest;
  createRequest.id = std::int64_t {7800};
  createRequest.method = "tools/call";
  createRequest.params = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["name"] = "legacy-sendrequest-task";
  (*createRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["arguments"]["value"] = "payload";
  (*createRequest.params)["task"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["task"]["ttl"] = std::int64_t {10000};

  const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, createRequest);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(createResponse).result["task"]["taskId"].as<std::string>();

  auto outboundFuture = state->outboundSent.get_future();
  REQUIRE(outboundFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  const mcp::jsonrpc::RequestId outboundId = outboundFuture.get();

  std::future<void> stopFuture = std::async(std::launch::async, [&server]() -> void { server->stop(); });

  // Safety guard so an unfixed deadlock fails cleanly instead of hanging forever.
  struct UnblockGuard
  {
    std::shared_ptr<mcp::server::Server> &server;
    std::future<void> &stopFuture;
    mcp::jsonrpc::RequestId outboundId;
    ~UnblockGuard()
    {
      if (stopFuture.valid() && stopFuture.wait_for(std::chrono::seconds {0}) != std::future_status::ready)
      {
        mcp::jsonrpc::SuccessResponse fallback;
        fallback.id = outboundId;
        fallback.result = mcp::jsonrpc::JsonValue::object();
        static_cast<void>(server->handleResponse({}, mcp::jsonrpc::Response {fallback}));
        static_cast<void>(stopFuture.wait_for(std::chrono::seconds {5}));
      }
    }
  } unblockGuard {server, stopFuture, outboundId};

  REQUIRE(stopFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  stopFuture.get();

  REQUIRE(state->workerExited.load());
  REQUIRE(state->workerSawError.load());

  const mcp::util::TaskRecordResult taskRecord = taskStore->getTask(taskId, std::nullopt);
  REQUIRE(taskRecord.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(taskRecord.task.status == mcp::util::TaskStatus::kCancelled);

  // Post-stop outbound ping must fail immediately without hanging.
  mcp::jsonrpc::Request postStopPing;
  postStopPing.id = std::int64_t {78002};
  postStopPing.method = "ping";
  std::future<mcp::jsonrpc::Response> postStopFuture = server->sendRequest({}, std::move(postStopPing));
  REQUIRE(postStopFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(postStopFuture.get()));
}

namespace
{

/// How long the shutdown of a server's runtime may take when it ends what waits for it.
constexpr std::chrono::seconds kServerShutdownReturns {5};
/// How long the task work below waits for the client's reply: longer than kServerShutdownReturns,
/// so a shutdown that waits for the work instead of ending its request misses that bound.
constexpr std::chrono::seconds kTaskWorkWaitsForReply {10};
constexpr const char *kRuntimeShutdownMessage = "Runtime shut down before response was received.";

auto errorMessageOf(const mcp::jsonrpc::Response &response) -> std::string
{
  const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
  return error != nullptr ? error->error.message : std::string();
}

}  // namespace

// A server whose client never answers has two requests to it in flight when the server's runtime
// shuts down: one sent with Server::sendRequest() from a thread of the application, and one that
// the task work of a task-augmented tools/call waits for on a handler thread. The shutdown ends
// both with its error: when it returns, the future is ready, and the task work, which the shutdown
// joins, has returned with that error. stop() afterwards returns.
TEST_CASE("Server: the shutdown of its runtime ends its requests in flight, also the one its task work waits for", "[server][tasks][runtime]")
{
  struct SharedState
  {
    std::promise<void> workWaiting;
    std::once_flag workWaitingOnce;
    std::mutex mutex;
    bool workReturned = false;
    std::string workReply;
    std::size_t requestsSent = 0;
  };
  const auto state = std::make_shared<SharedState>();
  std::future<void> workWaiting = state->workWaiting.get_future();

  mcp::runtime::RuntimeOptions runtimeOptions;
  runtimeOptions.ioThreads = 1;
  runtimeOptions.handlerThreads = 2;
  runtimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.toolsCall = true;
  mcp::server::ServerConfiguration configuration;
  configuration.runtime = runtime;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();
  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
  const std::weak_ptr<mcp::server::Server> weakServer = server;
  // The client never answers.
  server->setOutboundMessageSender(
    [state](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &message) -> void
    {
      if (std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        const std::scoped_lock lock(state->mutex);
        ++state->requestsSent;
      }
    });

  mcp::server::ToolDefinition toolDefinition = makeToolDefinition("asks-the-client");
  toolDefinition.execution = mcp::jsonrpc::JsonValue::object();
  (*toolDefinition.execution)["taskSupport"] = "optional";
  server->registerTool(toolDefinition,
                       [state, weakServer](const mcp::server::ToolCallContext &callContext) -> mcp::server::CallToolResult
                       {
                         if (const auto owner = weakServer.lock())
                         {
                           mcp::jsonrpc::Request question;
                           question.id = std::int64_t {79001};
                           question.method = "ping";
                           std::future<mcp::jsonrpc::Response> reply = owner->sendRequest(callContext.requestContext, std::move(question));
                           std::call_once(state->workWaitingOnce, [&state]() -> void { state->workWaiting.set_value(); });
                           if (reply.wait_for(kTaskWorkWaitsForReply) == std::future_status::ready)
                           {
                             const mcp::jsonrpc::Response replied = reply.get();
                             const std::scoped_lock lock(state->mutex);
                             state->workReply = errorMessageOf(replied);
                           }
                         }
                         const std::scoped_lock lock(state->mutex);
                         state->workReturned = true;
                         return mcp::server::CallToolResult::text("done");
                       });

  completeInitialization(*server);

  mcp::jsonrpc::Request createRequest;
  createRequest.id = std::int64_t {7900};
  createRequest.method = "tools/call";
  createRequest.params = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["name"] = "asks-the-client";
  (*createRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["arguments"]["value"] = "payload";
  (*createRequest.params)["task"] = mcp::jsonrpc::JsonValue::object();
  (*createRequest.params)["task"]["ttl"] = std::int64_t {10000};
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(dispatchRequest(*server, createRequest)));
  REQUIRE(workWaiting.wait_for(kServerShutdownReturns) == std::future_status::ready);

  mcp::jsonrpc::Request ping;
  ping.id = std::int64_t {79002};
  ping.method = "ping";
  std::future<mcp::jsonrpc::Response> answered = server->sendRequest({}, std::move(ping));
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->requestsSent == 2U);
  }
  REQUIRE(answered.wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);

  struct AtReturn
  {
    bool answered = false;
    bool workReturned = false;
  };
  const auto shutdownReturned = std::make_shared<std::promise<AtReturn>>();
  std::future<AtReturn> returned = shutdownReturned->get_future();
  std::thread shutdown(
    [runtime, state, &answered, shutdownReturned]() -> void
    {
      runtime->shutdown();
      AtReturn seen;
      seen.answered = answered.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready;
      const std::scoped_lock lock(state->mutex);
      seen.workReturned = state->workReturned;
      shutdownReturned->set_value(seen);
    });
  const bool returnedInTime = returned.wait_for(kServerShutdownReturns) == std::future_status::ready;
  shutdown.join();

  CHECK(returnedInTime);
  const AtReturn seen = returned.get();
  CHECK(seen.answered);
  CHECK(seen.workReturned);
  REQUIRE(answered.wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
  CHECK(errorMessageOf(answered.get()) == kRuntimeShutdownMessage);
  {
    const std::scoped_lock lock(state->mutex);
    CHECK(state->workReply == kRuntimeShutdownMessage);
  }

  std::future<void> stopped = std::async(std::launch::async, [&server]() -> void { server->stop(); });
  REQUIRE(stopped.wait_for(kServerShutdownReturns) == std::future_status::ready);
  stopped.get();
}

namespace
{

/// How long the session's stop gets to begin once the DELETE of its session has been answered:
/// it begins when the last request of the session lets go of it, which is around that answer.
constexpr std::chrono::milliseconds kClosedSessionSettles {200};

/// What the servers of the runner below report to the test.
struct ClosedSessionState
{
  std::mutex mutex;
  int serversBuilt = 0;
  /// The server whose tool sent the request to the client, and that request's future.
  int askingServer = 0;
  std::optional<std::future<mcp::jsonrpc::Response>> reply;
  /// The thread that destroyed the handlers of each server, by server number.
  std::map<int, std::thread::id> handlersDestroyedOn;
  /// Set when the thread that destroys the request's progress callback is held there.
  std::promise<void> destroying;
  std::promise<void> releasePromise;
  std::shared_future<void> release = releasePromise.get_future().share();
  std::once_flag releaseOnce;

  auto releaseDestroyer() -> void
  {
    std::call_once(releaseOnce, [this]() -> void { releasePromise.set_value(); });
  }
};

/// Captured by the handlers of server number `server`: records the thread that destroys them.
struct HandlerWitness
{
  HandlerWitness(std::shared_ptr<ClosedSessionState> stateIn, int serverIn)
    : state(std::move(stateIn))
    , server(serverIn)
  {
  }
  ~HandlerWitness()
  {
    const std::scoped_lock lock(state->mutex);
    state->handlersDestroyedOn.emplace(server, std::this_thread::get_id());
  }
  HandlerWitness(const HandlerWitness &) = delete;
  HandlerWitness(HandlerWitness &&) = delete;
  auto operator=(const HandlerWitness &) -> HandlerWitness & = delete;
  auto operator=(HandlerWitness &&) -> HandlerWitness & = delete;

  std::shared_ptr<ClosedSessionState> state;
  int server;
};

/// Captured by the progress callback of the request to the client: the thread that ends that
/// request destroys it, and is held there until the test releases it.
struct HoldsItsDestroyer
{
  explicit HoldsItsDestroyer(std::shared_ptr<ClosedSessionState> stateIn)
    : state(std::move(stateIn))
  {
  }
  ~HoldsItsDestroyer()
  {
    state->destroying.set_value();
    static_cast<void>(state->release.wait_for(kServerShutdownReturns));
  }
  HoldsItsDestroyer(const HoldsItsDestroyer &) = delete;
  HoldsItsDestroyer(HoldsItsDestroyer &&) = delete;
  auto operator=(const HoldsItsDestroyer &) -> HoldsItsDestroyer & = delete;
  auto operator=(HoldsItsDestroyer &&) -> HoldsItsDestroyer & = delete;

  std::shared_ptr<ClosedSessionState> state;
};

/// Lets a held destroyer go when the case ends, also when it fails half way.
struct ReleaseDestroyerOnExit
{
  explicit ReleaseDestroyerOnExit(std::shared_ptr<ClosedSessionState> stateIn)
    : state(std::move(stateIn))
  {
  }
  ~ReleaseDestroyerOnExit() { state->releaseDestroyer(); }
  ReleaseDestroyerOnExit(const ReleaseDestroyerOnExit &) = delete;
  ReleaseDestroyerOnExit(ReleaseDestroyerOnExit &&) = delete;
  auto operator=(const ReleaseDestroyerOnExit &) -> ReleaseDestroyerOnExit & = delete;
  auto operator=(ReleaseDestroyerOnExit &&) -> ReleaseDestroyerOnExit & = delete;

  std::shared_ptr<ClosedSessionState> state;
};

auto makeSessionRequest(mcp::transport::http::ServerRequestMethod method, std::string body, const std::optional<std::string> &sessionId) -> mcp::transport::http::ServerRequest
{
  mcp::transport::http::ServerRequest request;
  request.method = method;
  request.path = "/mcp";
  request.body = std::move(body);
  if (method == mcp::transport::http::ServerRequestMethod::kPost)
  {
    mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderContentType, "application/json");
  }
  if (sessionId.has_value())
  {
    mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderMcpSessionId, *sessionId);
    mcp::transport::http::setHeader(request.headers, mcp::transport::http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20251125));
  }
  return request;
}

}  // namespace

// A session of a StreamableHttpServerRunner closes (DELETE) while the shutdown of its server's
// runtime ends the last work of that server, a request to the client: the thread inside
// shutdown() is held in that delivery, destroying the request's progress callback, when the runner
// starts the server's asynchronous stop, which waits until the server's router has no work left.
// That stop finishes, and the server and its handlers are destroyed, not on the thread inside
// shutdown() but on the next thread that drains the router - at the latest the runner's stop(),
// which returns. The runner's transport runs on a runtime of its own, which stays up.
TEST_CASE("Server: a server whose runner stops it for a closed session while the shutdown of its runtime ends its last request is not destroyed on the thread inside shutdown()",
          "[server][runtime]")
{
  namespace http = mcp::transport::http;
  mcp::runtime::RuntimeOptions transportRuntimeOptions;
  transportRuntimeOptions.ioThreads = 2;
  transportRuntimeOptions.handlerThreads = 2;
  transportRuntimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> transportRuntime = mcp::runtime::Runtime::create(transportRuntimeOptions);
  mcp::runtime::RuntimeOptions serverRuntimeOptions;
  serverRuntimeOptions.ioThreads = 1;
  serverRuntimeOptions.handlerThreads = 1;
  serverRuntimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> serverRuntime = mcp::runtime::Runtime::create(serverRuntimeOptions);
  const auto state = std::make_shared<ClosedSessionState>();
  std::future<void> destroying = state->destroying.get_future();

  mcp::server::ServerFactory factory = [state, serverRuntime]() -> std::shared_ptr<mcp::server::Server>
  {
    int number = 0;
    {
      const std::scoped_lock lock(state->mutex);
      number = ++state->serversBuilt;
    }
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = serverRuntime;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));
    const std::weak_ptr<mcp::server::Server> weakServer = server;
    const auto witness = std::make_shared<HandlerWitness>(state, number);
    server->registerTool(makeToolDefinition("asks-the-client"),
                         [state, weakServer, witness](const mcp::server::ToolCallContext &callContext) -> mcp::server::CallToolResult
                         {
                           if (const std::shared_ptr<mcp::server::Server> owner = weakServer.lock())
                           {
                             mcp::jsonrpc::Request question;
                             question.id = std::int64_t {79101};
                             question.method = "ping";
                             mcp::jsonrpc::OutboundRequestOptions options;
                             options.onProgress = [held = std::make_shared<HoldsItsDestroyer>(state)](const mcp::jsonrpc::RequestContext &,
                                                                                                      const mcp::jsonrpc::ProgressUpdate &) -> void { static_cast<void>(held); };
                             std::future<mcp::jsonrpc::Response> reply = owner->sendRequest(callContext.requestContext, std::move(question), std::move(options));
                             const std::scoped_lock lock(state->mutex);
                             state->askingServer = witness->server;
                             state->reply = std::move(reply);
                           }
                           return mcp::server::CallToolResult::text("asked");
                         });
    return server;
  };

  mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
  runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  runnerOptions.transportOptions.http.endpoint.path = "/mcp";
  runnerOptions.transportOptions.http.requireSessionId = true;
  runnerOptions.runtime = transportRuntime;
  mcp::server::StreamableHttpServerRunner runner(std::move(factory), std::move(runnerOptions));
  runner.start();
  const ReleaseDestroyerOnExit releaseOnExit(state);

  http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
  clientOptions.requestTimeout = std::chrono::milliseconds {30000};
  const http::HttpClientRuntime client(clientOptions);

  const http::ServerResponse initialized =
    client.execute(makeSessionRequest(http::ServerRequestMethod::kPost,
                                      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":")" + std::string(mcp::sdk::kProtocolVersion20251125)
                                        + R"(","capabilities":{},"clientInfo":{"name":"server-test","version":"1.0.0"}}})",
                                      std::nullopt));
  REQUIRE(initialized.statusCode == 200U);
  const std::optional<std::string> sessionId = http::getHeader(initialized.headers, http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());
  REQUIRE(client.execute(makeSessionRequest(http::ServerRequestMethod::kPost, R"({"jsonrpc":"2.0","method":"notifications/initialized"})", sessionId)).statusCode == 202U);
  const http::ServerResponse asked = client.execute(makeSessionRequest(
    http::ServerRequestMethod::kPost, R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"asks-the-client","arguments":{"value":"payload"}}})", sessionId));
  INFO("tools/call: HTTP " << asked.statusCode << " " << asked.body);
  REQUIRE(asked.statusCode == 200U);
  int askingServer = 0;
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->reply.has_value());
    REQUIRE(state->reply->wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);
    askingServer = state->askingServer;
  }

  // The thread stays alive until the case ends: a thread that destroyed the handlers carries its id
  // only if it is that thread (see cm_support::ParkedThread).
  const cm_support::ParkedThread shutdown([serverRuntime]() -> void { serverRuntime->shutdown(); });
  const bool held = destroying.wait_for(kServerShutdownReturns) == std::future_status::ready;
  std::uint16_t closeStatus = 0;
  try
  {
    closeStatus = client.execute(makeSessionRequest(http::ServerRequestMethod::kDelete, std::string(), sessionId)).statusCode;
  }
  catch (const std::exception &)
  {
    // Checked below: the session did not close.
  }
  std::this_thread::sleep_for(kClosedSessionSettles);
  state->releaseDestroyer();
  shutdown.awaitReturned();

  REQUIRE(held);
  CHECK(closeStatus >= 200U);
  CHECK(closeStatus < 300U);
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->reply->wait_for(std::chrono::milliseconds {0}) == std::future_status::ready);
    CHECK(errorMessageOf(state->reply->get()) == kRuntimeShutdownMessage);
    const auto destroyed = state->handlersDestroyedOn.find(askingServer);
    if (destroyed != state->handlersDestroyedOn.end())
    {
      CHECK(destroyed->second != shutdown.id());
    }
  }

  std::future<void> stopped = std::async(std::launch::async, [&runner]() -> void { runner.stop(); });
  REQUIRE(stopped.wait_for(kServerShutdownReturns) == std::future_status::ready);
  stopped.get();
  const std::scoped_lock lock(state->mutex);
  const auto destroyed = state->handlersDestroyedOn.find(askingServer);
  REQUIRE(destroyed != state->handlersDestroyedOn.end());
  CHECK(destroyed->second != shutdown.id());
}

TEST_CASE("Task worker dropping the last Server reference invokes no errorReporter or task store write after Server destruction", "[server][tasks][teardown][TSK-N-783]")
{
  struct SpyTaskStore final : public mcp::util::TaskStore
  {
    SpyTaskStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn, std::shared_ptr<std::atomic<bool>> serverDestroyedIn, std::shared_ptr<std::atomic<int>> postDestroyWritesIn)
      : inner(std::move(innerIn))
      , serverDestroyed(std::move(serverDestroyedIn))
      , postDestroyWrites(std::move(postDestroyWritesIn))
    {
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return inner->createTask(std::move(options)); }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner->getTask(taskId, authContext); }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      if (serverDestroyed->load())
      {
        postDestroyWrites->fetch_add(1);
      }
      return inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      if (serverDestroyed->load())
      {
        postDestroyWrites->fetch_add(1);
      }
      return inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    std::shared_ptr<std::atomic<bool>> serverDestroyed;
    std::shared_ptr<std::atomic<int>> postDestroyWrites;
  };

  struct ExitSignal
  {
    std::promise<void> destroyed;
    ~ExitSignal() { destroyed.set_value(); }
  };

  auto runDropInsideHandlerCase = [](bool throwAfterDrop) -> void
  {
    const auto serverDestroyed = std::make_shared<std::atomic<bool>>(false);
    const auto postDestroyWrites = std::make_shared<std::atomic<int>>(0);
    const auto postDestroyErrors = std::make_shared<std::atomic<int>>(0);
    auto innerStore = std::make_shared<mcp::util::InMemoryTaskStore>();
    auto spyStore = std::make_shared<SpyTaskStore>(innerStore, serverDestroyed, postDestroyWrites);

    struct SyncState
    {
      std::promise<void> workerLocked;
      std::promise<void> mainDropped;
      std::shared_future<void> mainDroppedFuture = mainDropped.get_future().share();
      std::once_flag dropOnce;
      auto releaseMainDrop() -> void
      {
        std::call_once(dropOnce, [this]() -> void { mainDropped.set_value(); });
      }
    };
    const auto sync = std::make_shared<SyncState>();
    struct ReleaseGuard
    {
      std::shared_ptr<SyncState> sync;
      ~ReleaseGuard() { sync->releaseMainDrop(); }
    } releaseGuard {sync};

    auto exitSignal = std::make_shared<ExitSignal>();
    auto exitFuture = exitSignal->destroyed.get_future();

    mcp::lifecycle::session::ToolsCapability toolsCapability;
    mcp::lifecycle::session::TasksCapability tasksCapability;
    tasksCapability.cancel = true;

    auto reporterToken = std::make_shared<int>(1);
    std::weak_ptr<int> weakReporterToken = reporterToken;
    const auto reporterExpiredAtDrop = std::make_shared<std::atomic<bool>>(false);

    auto runtime = mcp::runtime::Runtime::create();
    mcp::server::ServerConfiguration config;
    config.runtime = runtime;
    config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
    config.taskStore = spyStore;
    config.sessionOptions.errorReporter = [serverDestroyed, postDestroyErrors, reporterToken = std::move(reporterToken)](const mcp::sdk::ErrorEvent &) -> void
    {
      if (serverDestroyed->load())
      {
        postDestroyErrors->fetch_add(1);
      }
    };

    auto server = mcp::server::Server::create(std::move(config));
    std::weak_ptr<mcp::server::Server> weakServer = server;

    server->registerTool(
      makeToolDefinition("self-destroy-tool"),
      [sync, weakServer, serverDestroyed, weakReporterToken, reporterExpiredAtDrop, throwAfterDrop, exitSignal = std::move(exitSignal)](
        const mcp::server::ToolCallContext &) mutable -> mcp::server::CallToolResult
      {
        return mcp::server::CallToolResult::runAsTask(
          [sync, weakServer, serverDestroyed, weakReporterToken, reporterExpiredAtDrop, throwAfterDrop, exitSignal](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
          {
            auto owner = weakServer.lock();
            sync->workerLocked.set_value();
            static_cast<void>(sync->mainDroppedFuture.wait_for(std::chrono::seconds {10}));
            owner.reset();
            serverDestroyed->store(true);
            reporterExpiredAtDrop->store(weakReporterToken.expired());
            if (throwAfterDrop)
            {
              throw std::runtime_error("post-destroy failure");
            }
            return mcp::server::CallToolResult::text("late-result");
          });
      });

    mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 7831);
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "self-destroy-tool";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["arguments"]["value"] = "x";

    const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
    REQUIRE(sync->workerLocked.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

    // Drop the last external reference so the worker owns the final Server reference.
    server.reset();
    sync->releaseMainDrop();

    // Wait for the worker closure (and its full epilogue) to finish, then drain the runtime.
    REQUIRE(exitFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    runtime->shutdown();
    REQUIRE(reporterExpiredAtDrop->load());
    REQUIRE(postDestroyErrors->load() == 0);
    REQUIRE(postDestroyWrites->load() == 0);
  };

  SECTION("Worker drops last Server reference then throws")
  {
    runDropInsideHandlerCase(true);
  }

  SECTION("Worker drops last Server reference then returns")
  {
    runDropInsideHandlerCase(false);
  }

  SECTION("Worker handler capture owning the last Server reference finishes its epilogue before Server destruction")
  {
    const auto serverDestroyed = std::make_shared<std::atomic<bool>>(false);
    const auto postDestroyWrites = std::make_shared<std::atomic<int>>(0);
    auto innerStore = std::make_shared<mcp::util::InMemoryTaskStore>();
    auto spyStore = std::make_shared<SpyTaskStore>(innerStore, serverDestroyed, postDestroyWrites);

    struct SyncState
    {
      std::promise<void> workerEntered;
      std::promise<void> mainDropped;
      std::shared_future<void> mainDroppedFuture = mainDropped.get_future().share();
      std::once_flag dropOnce;
      auto releaseMainDrop() -> void
      {
        std::call_once(dropOnce, [this]() -> void { mainDropped.set_value(); });
      }
    };
    const auto sync = std::make_shared<SyncState>();
    struct ReleaseGuard
    {
      std::shared_ptr<SyncState> sync;
      ~ReleaseGuard() { sync->releaseMainDrop(); }
    } releaseGuard {sync};

    auto exitSignal = std::make_shared<ExitSignal>();
    auto exitFuture = exitSignal->destroyed.get_future();

    mcp::lifecycle::session::ToolsCapability toolsCapability;
    mcp::lifecycle::session::TasksCapability tasksCapability;
    tasksCapability.cancel = true;

    mcp::server::ServerConfiguration config;
    config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
    config.taskStore = spyStore;

    auto server = mcp::server::Server::create(std::move(config));
    std::weak_ptr<mcp::server::Server> weakServer = server;

    server->registerTool(makeToolDefinition("capture-owner-tool"),
                         [sync, weakServer, exitSignal = std::move(exitSignal)](const mcp::server::ToolCallContext &) mutable -> mcp::server::CallToolResult
                         {
                           auto owner = weakServer.lock();
                           return mcp::server::CallToolResult::runAsTask(
                             [exitSignal, owner = std::move(owner), sync](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                             {
                               sync->workerEntered.set_value();
                               static_cast<void>(sync->mainDroppedFuture.wait_for(std::chrono::seconds {10}));
                               return mcp::server::CallToolResult::text("epilogue-completed");
                             });
                         });

    mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 7832);
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "capture-owner-tool";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["arguments"]["value"] = "x";

    const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
    const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(createResponse).result["taskId"].as<std::string>();
    REQUIRE_FALSE(taskId.empty());
    REQUIRE(sync->workerEntered.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    // Drop external reference while worker capture holds the last Server reference.
    server.reset();
    sync->releaseMainDrop();

    REQUIRE(exitFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    const mcp::util::TaskRecordResult record = innerStore->getTask(taskId, std::nullopt);
    REQUIRE(record.error == mcp::util::TaskStoreError::kNone);
    REQUIRE(record.task.status == mcp::util::TaskStatus::kCompleted);
    REQUIRE(postDestroyWrites->load() == 0);
  }
}

TEST_CASE("Server::start failure after stop does not re-enable task worker spawning", "[server][tasks][teardown][TSK-N-787]")
{
  const auto workStarts = std::make_shared<std::atomic<int>>(0);
  auto taskStore = std::make_shared<mcp::util::InMemoryTaskStore>();

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.cancel = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  configuration.taskStore = taskStore;

  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerTool(makeToolDefinition("after-failed-restart"),
                       [workStarts](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         return mcp::server::CallToolResult::runAsTask(
                           [workStarts](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                           {
                             workStarts->fetch_add(1);
                             return mcp::server::CallToolResult::text("should-not-run");
                           });
                       });

  server->stop();
  REQUIRE_THROWS_AS(server->start(), mcp::lifecycle::session::LifecycleError);

  mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 7871);
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["name"] = "after-failed-restart";
  (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["arguments"]["value"] = "x";

  const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(createResponse).result["taskId"].as<std::string>();
  REQUIRE_FALSE(taskId.empty());
  server->stop();
  REQUIRE(workStarts->load() == 0);
  const mcp::util::TaskRecordResult record = taskStore->getTask(taskId, std::nullopt);
  REQUIRE(record.error == mcp::util::TaskStoreError::kNone);
  REQUIRE(record.task.status == mcp::util::TaskStatus::kCancelled);
}

TEST_CASE("ToolTaskContext mutators after worker drops the last Server reference do not invoke task store", "[server][tasks][teardown][TSK-N-924]")
{
  struct SpyTaskStore final : public mcp::util::TaskStore
  {
    SpyTaskStore(std::shared_ptr<mcp::util::InMemoryTaskStore> innerIn, std::shared_ptr<std::atomic<bool>> serverDestroyedIn, std::shared_ptr<std::atomic<int>> postDestroyCallsIn)
      : inner(std::move(innerIn))
      , serverDestroyed(std::move(serverDestroyedIn))
      , postDestroyCalls(std::move(postDestroyCallsIn))
    {
    }

    auto recordIfDestroyed() const -> void
    {
      if (serverDestroyed->load(std::memory_order_acquire))
      {
        postDestroyCalls->fetch_add(1, std::memory_order_relaxed);
      }
    }

    auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return inner->createTask(std::move(options)); }
    auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner->getTask(taskId, authContext); }
    auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner->listTasks(authContext); }
    auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      recordIfDestroyed();
      return inner->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
    }
    auto setTaskResult(std::string_view taskId,
                       mcp::util::TaskStatus terminalStatus,
                       std::optional<std::string> statusMessage,
                       mcp::jsonrpc::JsonValue result,
                       const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      recordIfDestroyed();
      return inner->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
    }
    auto setTaskError(std::string_view taskId,
                      mcp::util::TaskStatus terminalStatus,
                      std::optional<std::string> statusMessage,
                      mcp::JsonRpcError error,
                      const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      recordIfDestroyed();
      return inner->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
    }
    auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      return inner->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
    }
    auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
    {
      return inner->waitForTaskTerminal(taskId, authContext);
    }
    auto setTaskInputRequired(std::string_view taskId,
                              mcp::jsonrpc::JsonValue inputRequests,
                              std::optional<std::string> requestState,
                              std::optional<std::string> statusMessage,
                              const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
    {
      recordIfDestroyed();
      return inner->setTaskInputRequired(taskId, std::move(inputRequests), std::move(requestState), std::move(statusMessage), authContext);
    }
    auto waitForTaskInput(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskInputResult override
    {
      recordIfDestroyed();
      return inner->waitForTaskInput(taskId, authContext);
    }
    auto updateTaskMetadata(std::string_view taskId, const mcp::util::TaskMetadataUpdate &update, const std::optional<std::string> &authContext)
      -> mcp::util::TaskRecordResult override
    {
      recordIfDestroyed();
      return inner->updateTaskMetadata(taskId, update, authContext);
    }

    std::shared_ptr<mcp::util::InMemoryTaskStore> inner;
    std::shared_ptr<std::atomic<bool>> serverDestroyed;
    std::shared_ptr<std::atomic<int>> postDestroyCalls;
  };

  struct ExitSignal
  {
    std::promise<void> destroyed;
    ~ExitSignal() { destroyed.set_value(); }
  };

  struct SyncState
  {
    std::promise<void> workerLocked;
    std::promise<void> mainDropped;
    std::shared_future<void> mainDroppedFuture = mainDropped.get_future().share();
    std::once_flag dropOnce;
    auto releaseMainDrop() -> void
    {
      std::call_once(dropOnce, [this]() -> void { mainDropped.set_value(); });
    }
  };

  const auto serverDestroyed = std::make_shared<std::atomic<bool>>(false);
  const auto postDestroyCalls = std::make_shared<std::atomic<int>>(0);
  const auto statusMsgResult = std::make_shared<std::atomic<bool>>(true);
  const auto ttlResult = std::make_shared<std::atomic<bool>>(true);
  const auto pollResult = std::make_shared<std::atomic<bool>>(true);
  const auto inputResult = std::make_shared<std::atomic<bool>>(true);
  auto innerStore = std::make_shared<mcp::util::InMemoryTaskStore>();
  auto spyStore = std::make_shared<SpyTaskStore>(innerStore, serverDestroyed, postDestroyCalls);

  const auto sync = std::make_shared<SyncState>();
  struct ReleaseGuard
  {
    std::shared_ptr<SyncState> sync;
    ~ReleaseGuard() { sync->releaseMainDrop(); }
  } releaseGuard {sync};

  auto exitSignal = std::make_shared<ExitSignal>();
  auto exitFuture = exitSignal->destroyed.get_future();

  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.cancel = true;

  auto runtime = mcp::runtime::Runtime::create();
  mcp::server::ServerConfiguration config;
  config.runtime = runtime;
  config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  config.taskStore = spyStore;

  auto server = mcp::server::Server::create(std::move(config));
  std::weak_ptr<mcp::server::Server> weakServer = server;

  server->registerTool(
    makeToolDefinition("self-destroy-mutators"),
    [sync, weakServer, serverDestroyed, statusMsgResult, ttlResult, pollResult, inputResult, exitSignal = std::move(exitSignal)](
      const mcp::server::ToolCallContext &) mutable -> mcp::server::CallToolResult
    {
      return mcp::server::CallToolResult::runAsTask(
        [sync, weakServer, serverDestroyed, statusMsgResult, ttlResult, pollResult, inputResult, exitSignal](mcp::server::ToolTaskContext &task) -> mcp::server::CallToolResult
        {
          auto owner = weakServer.lock();
          sync->workerLocked.set_value();
          static_cast<void>(sync->mainDroppedFuture.wait_for(std::chrono::seconds {10}));
          owner.reset();
          serverDestroyed->store(true, std::memory_order_release);

          statusMsgResult->store(task.setStatusMessage(std::string("post-destroy")));
          ttlResult->store(task.setTtl(std::int64_t {5000}));
          pollResult->store(task.setPollInterval(std::int64_t {250}));

          mcp::mrtr::InputRequests inputRequests;
          inputRequests.emplace(
            "name",
            mcp::jsonrpc::JsonValue::parse(
              R"({"method":"elicitation/create","params":{"mode":"form","message":"Your name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}})"));
          inputResult->store(task.requestInput(std::move(inputRequests), std::string("post-destroy")).has_value());
          return mcp::server::CallToolResult::text("late-done");
        });
    });

  mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 9241);
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["elicitation"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["name"] = "self-destroy-mutators";
  (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["arguments"]["value"] = "x";

  const mcp::jsonrpc::Response createResponse = dispatchRequest(*server, call);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(createResponse));
  REQUIRE(sync->workerLocked.get_future().wait_for(std::chrono::seconds {10}) == std::future_status::ready);

  server.reset();
  sync->releaseMainDrop();

  REQUIRE(exitFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  runtime->shutdown();
  REQUIRE_FALSE(statusMsgResult->load());
  REQUIRE_FALSE(ttlResult->load());
  REQUIRE_FALSE(pollResult->load());
  REQUIRE_FALSE(inputResult->load());
  REQUIRE(postDestroyCalls->load() == 0);
}

namespace
{

/// The input of a StdioServerRunner::run(): serves its text, then holds the end of the input back
/// until release(), so the run cannot end before the test has seen what it waits for.
class HeldOpenInput final : public std::streambuf
{
public:
  explicit HeldOpenInput(std::string text)
    : text_(std::move(text))
  {
    char *const data = text_.data();
    setg(data, data, data + text_.size());  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic) - the get area ends one past the text
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    condition_.notify_all();
  }

protected:
  auto underflow() -> int_type override
  {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this]() -> bool { return released_; });
    return traits_type::eof();
  }

private:
  std::string text_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool released_ = false;
};

/// A private runtime with one handler thread: work on its handler executor runs on that thread.
auto makeOneHandlerThreadRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.handlerThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

/// The handler thread of a runtime made by makeOneHandlerThreadRuntime().
auto handlerThreadOf(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> std::thread::id
{
  std::promise<std::thread::id> threadId;
  std::future<std::thread::id> observed = threadId.get_future();
  boost::asio::post(runtime->handlerExecutor(), [&threadId]() -> void { threadId.set_value(std::this_thread::get_id()); });
  return observed.get();
}

/// The threads on which a stdio runner ran the handler and the task work of one task-augmented
/// tools/call of a server built from a configuration.
struct ServingThreads
{
  std::thread::id handler;
  std::thread::id taskWork;
};

auto observeServingThreads(mcp::server::ServerConfiguration configuration) -> ServingThreads
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, tasksCapability, std::nullopt);
  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));

  const auto handlerThread = std::make_shared<std::promise<std::thread::id>>();
  const auto taskWorkThread = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> handlerObserved = handlerThread->get_future();
  std::future<std::thread::id> taskWorkObserved = taskWorkThread->get_future();
  server->registerTool(makeToolDefinition("where"),
                       [handlerThread, taskWorkThread](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         handlerThread->set_value(std::this_thread::get_id());
                         return mcp::server::CallToolResult::runAsTask(
                           [taskWorkThread](mcp::server::ToolTaskContext &) -> mcp::server::CallToolResult
                           {
                             taskWorkThread->set_value(std::this_thread::get_id());
                             return mcp::server::CallToolResult::text("done");
                           });
                       });

  mcp::jsonrpc::Request call = makeModernEnvelope("tools/call", 1);
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["_meta"]["io.modelcontextprotocol/clientCapabilities"]["extensions"]["io.modelcontextprotocol/tasks"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["name"] = "where";
  (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["arguments"]["value"] = "x";

  HeldOpenInput inputBuffer(mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {call}) + '\n');
  std::istream input(&inputBuffer);
  std::ostringstream output;
  std::ostringstream errors;
  mcp::server::StdioServerRunner runner([server]() -> std::shared_ptr<mcp::server::Server> { return server; });
  std::exception_ptr runError;
  std::thread reader(
    [&runner, &input, &output, &errors, &runError]() -> void
    {
      try
      {
        runner.run(input, output, errors);
      }
      catch (...)
      {
        runError = std::current_exception();
      }
    });

  const bool handlerRan = handlerObserved.wait_for(std::chrono::seconds {10}) == std::future_status::ready;
  const bool taskWorkRan = taskWorkObserved.wait_for(std::chrono::seconds {10}) == std::future_status::ready;
  inputBuffer.release();
  reader.join();

  REQUIRE_FALSE(runError);
  REQUIRE(handlerRan);
  REQUIRE(taskWorkRan);
  return ServingThreads {handlerObserved.get(), taskWorkObserved.get()};
}

}  // namespace

TEST_CASE("server: a routerOptionsOverride runtime other than the server's runtime is refused at construction", "[server][runtime]")
{
  const auto serverRuntime = mcp::runtime::Runtime::manual();
  mcp::jsonrpc::RouterOptions routerOptions;
  routerOptions.runtime = mcp::runtime::Runtime::manual();

  SECTION("the server's runtime is ServerConfiguration::runtime")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = serverRuntime;
    configuration.routerOptionsOverride = routerOptions;
    REQUIRE_THROWS_MATCHES(mcp::server::Server::create(std::move(configuration)),
                           std::invalid_argument,
                           Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("ServerConfiguration::runtime")
                                                           && Catch::Matchers::ContainsSubstring("ServerConfiguration::routerOptionsOverride->runtime")));
  }

  SECTION("the server's runtime is sessionOptions.runtime")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.sessionOptions.runtime = serverRuntime;
    configuration.routerOptionsOverride = routerOptions;
    REQUIRE_THROWS_MATCHES(mcp::server::Server::create(std::move(configuration)),
                           std::invalid_argument,
                           Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("ServerConfiguration::sessionOptions.runtime")
                                                           && Catch::Matchers::ContainsSubstring("ServerConfiguration::routerOptionsOverride->runtime")));
  }

  SECTION("the server is constructed over a session of its own")
  {
    mcp::lifecycle::session::SessionOptions sessionOptions;
    sessionOptions.runtime = serverRuntime;
    auto session = std::make_shared<mcp::lifecycle::Session>(sessionOptions);
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = serverRuntime;
    configuration.routerOptionsOverride = routerOptions;
    REQUIRE_THROWS_MATCHES(mcp::server::Server(std::move(session), std::move(configuration)),
                           std::invalid_argument,
                           Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("ServerConfiguration::runtime")
                                                           && Catch::Matchers::ContainsSubstring("ServerConfiguration::routerOptionsOverride->runtime")));
  }
}

TEST_CASE("server: a runner runs the request handlers and the task work of a server on its one runtime", "[server][runtime]")
{
  const auto serverRuntime = makeOneHandlerThreadRuntime();
  const auto sessionRuntime = makeOneHandlerThreadRuntime();
  const std::thread::id serverThread = handlerThreadOf(serverRuntime);
  const std::thread::id sessionThread = handlerThreadOf(sessionRuntime);
  REQUIRE(serverThread != sessionThread);

  SECTION("the override names the server's runtime; the session runs on another")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = serverRuntime;
    configuration.sessionOptions.runtime = sessionRuntime;
    configuration.routerOptionsOverride = mcp::jsonrpc::RouterOptions {};
    configuration.routerOptionsOverride->runtime = serverRuntime;
    const ServingThreads observed = observeServingThreads(std::move(configuration));
    CHECK(observed.handler == serverThread);
    CHECK(observed.taskWork == serverThread);
  }

  SECTION("the override names no runtime; the session runs on another")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.runtime = serverRuntime;
    configuration.sessionOptions.runtime = sessionRuntime;
    configuration.routerOptionsOverride = mcp::jsonrpc::RouterOptions {};
    const ServingThreads observed = observeServingThreads(std::move(configuration));
    CHECK(observed.handler == serverThread);
    CHECK(observed.taskWork == serverThread);
  }

  SECTION("only the override names a runtime")
  {
    mcp::server::ServerConfiguration configuration;
    configuration.routerOptionsOverride = mcp::jsonrpc::RouterOptions {};
    configuration.routerOptionsOverride->runtime = serverRuntime;
    const ServingThreads observed = observeServingThreads(std::move(configuration));
    CHECK(observed.handler == serverThread);
    CHECK(observed.taskWork == serverThread);
  }
}

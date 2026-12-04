// F1 extension framework, server side: typed client-extension accessor
// (F1-01), capability opt-in (F1-02), extension method registry and -32021
// helper (F1-03), raw request _meta in handler contexts (F1-05) and settings
// validation on receipt (F1-08).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/ext/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/client_capabilities.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;

constexpr std::string_view kExtensionId = "com.example/widgets";
constexpr std::string_view kOtherExtensionId = "com.example/other";
constexpr std::string_view kExtensionMethod = "widgets/get";
constexpr std::string_view kExtensionNotification = "notifications/widgets/changed";
constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kLegacyVersion = mcp::sdk::kProtocolVersion20251125;

/// What handlers observed; shared with handlers through a shared_ptr.
struct Observations
{
  std::mutex mutex;
  std::vector<std::optional<JsonValue>> extensionSettings;
  std::vector<std::optional<JsonValue>> requestMeta;
  int extensionMethodCalls = 0;
  int notificationCalls = 0;

  auto record(const mcp::jsonrpc::RequestContext &context) -> void
  {
    const std::scoped_lock lock(mutex);
    extensionSettings.push_back(mcp::ext::clientExtensionSettings(context, kExtensionId));
    requestMeta.push_back(context.requestMeta);
  }

  auto lastSettings() -> std::optional<JsonValue>
  {
    const std::scoped_lock lock(mutex);
    return extensionSettings.empty() ? std::nullopt : extensionSettings.back();
  }

  auto lastMeta() -> std::optional<JsonValue>
  {
    const std::scoped_lock lock(mutex);
    return requestMeta.empty() ? std::nullopt : requestMeta.back();
  }

  auto settingsCount() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return extensionSettings.size();
  }
};

auto settingsObject(std::optional<std::string> revision = std::nullopt) -> JsonValue
{
  JsonValue settings = JsonValue::object();
  settings["mode"] = "full";
  if (revision.has_value())
  {
    settings["revision"] = *revision;
  }
  return settings;
}

auto clientCapabilitiesWith(std::optional<JsonValue> extensions) -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  if (extensions.has_value())
  {
    capabilities["extensions"] = std::move(*extensions);
  }
  return capabilities;
}

auto extensionsWith(std::string_view id, JsonValue settings) -> JsonValue
{
  JsonValue extensions = JsonValue::object();
  extensions[id] = std::move(settings);
  return extensions;
}

auto makeModernRequest(std::int64_t id, std::string_view method, JsonValue params, JsonValue clientCapabilities) -> mcp::jsonrpc::Request
{
  JsonValue meta = params.contains("_meta") ? params["_meta"] : JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(clientCapabilities);
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = std::move(params);
  return request;
}

auto makeLegacyRequest(std::int64_t id, std::string_view method, JsonValue params) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = std::move(params);
  return request;
}

auto toolCallParams(std::string_view tool) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["name"] = std::string(tool);
  params["arguments"] = JsonValue::object();
  return params;
}

auto initializeLegacy(mcp::server::Server &server, std::optional<JsonValue> extensions) -> void
{
  JsonValue params = JsonValue::object();
  params["protocolVersion"] = std::string(kLegacyVersion);
  params["capabilities"] = clientCapabilitiesWith(std::move(extensions));
  params["clientInfo"] = JsonValue::object();
  params["clientInfo"]["name"] = "legacy-client";
  params["clientInfo"]["version"] = "1.0.0";
  const mcp::jsonrpc::Response response = server.handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(1, "initialize", std::move(params))).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
}

auto toolsCapabilities() -> mcp::lifecycle::session::ServerCapabilities
{
  return mcp::lifecycle::session::ServerCapabilities(mcp::lifecycle::session::LoggingCapability {},
                                                     std::nullopt,
                                                     mcp::lifecycle::session::PromptsCapability {},
                                                     mcp::lifecycle::session::ResourcesCapability {},
                                                     mcp::lifecycle::session::ToolsCapability {},
                                                     std::nullopt,
                                                     std::nullopt);
}

/// A server whose tool, resource, prompt and custom handlers all record the
/// accessor result and the raw request _meta.
auto makeObservedServer(const std::shared_ptr<Observations> &observations, mcp::lifecycle::session::ServerCapabilities capabilities = toolsCapabilities())
  -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = std::move(capabilities);
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "observe";
  tool.inputSchema = JsonValue::object();
  tool.inputSchema["type"] = "object";
  server->registerTool(tool,
                       [observations](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         observations->record(context.requestContext);
                         return mcp::server::CallToolResult::text("observed");
                       });

  mcp::server::ResourceDefinition resource;
  resource.uri = "test://observe";
  resource.name = "observe";
  server->registerResource(resource,
                           [observations](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                           {
                             observations->record(context.requestContext);
                             return {mcp::server::ResourceContent::text(context.uri, "observed")};
                           });

  mcp::server::PromptDefinition prompt;
  prompt.name = "observe";
  server->registerPrompt(prompt,
                         [observations](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
                         {
                           observations->record(context.requestContext);
                           mcp::server::PromptGetResult result;
                           result.messages.push_back(mcp::server::PromptMessage::userText("observed"));
                           return result;
                         });

  server->registerRequestHandler("test/observe",
                                 [observations](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   observations->record(context);
                                   std::promise<mcp::jsonrpc::Response> promise;
                                   promise.set_value(mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, JsonValue::object())});
                                   return promise.get_future();
                                 });
  return server;
}

auto isSuccess(const mcp::jsonrpc::Response &response) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response);
}

auto errorCode(const mcp::jsonrpc::Response &response) -> std::optional<std::int32_t>
{
  if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response))
  {
    return std::nullopt;
  }
  return std::get<mcp::jsonrpc::ErrorResponse>(response).error.code;
}

/// One request per handler kind: tool, resource, prompt, custom.
auto handlerRequests() -> std::vector<std::pair<std::string, JsonValue>>
{
  JsonValue resourceParams = JsonValue::object();
  resourceParams["uri"] = "test://observe";
  JsonValue promptParams = JsonValue::object();
  promptParams["name"] = "observe";
  return {
    {"tools/call", toolCallParams("observe")},
    {"resources/read", resourceParams},
    {"prompts/get", promptParams},
    {"test/observe", JsonValue::object()},
  };
}

auto discoverCapabilities(mcp::server::Server &server) -> JsonValue
{
  const mcp::jsonrpc::Response response =
    server.handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(900, "server/discover", JsonValue::object(), JsonValue::object())).get();
  REQUIRE(isSuccess(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result["capabilities"];
}

}  // namespace

// ---------------------------------------------------------------------------
// F1-01 typed accessor, F1-05 raw _meta
// ---------------------------------------------------------------------------

TEST_CASE("F1-01: every handler kind reads the modern request's extension declaration", "[ext][ext_framework][F1-P-010]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);

  std::int64_t id = 10;
  for (auto &[method, params] : handlerRequests())
  {
    const mcp::jsonrpc::Response response =
      server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(id++, method, params, clientCapabilitiesWith(extensionsWith(kExtensionId, settingsObject())))).get();
    REQUIRE(isSuccess(response));
    const std::optional<JsonValue> settings = observations->lastSettings();
    REQUIRE(settings.has_value());
    REQUIRE((*settings)["mode"].as<std::string>() == "full");
  }

  REQUIRE(observations->settingsCount() == 4);
}

TEST_CASE("F1-01: the accessor answers the same for a legacy session that declared the extension at initialize", "[ext][ext_framework][F1-P-011]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);
  initializeLegacy(*server, extensionsWith(kExtensionId, settingsObject()));

  std::int64_t id = 20;
  for (auto &[method, params] : handlerRequests())
  {
    REQUIRE(isSuccess(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(id++, method, params)).get()));
    const std::optional<JsonValue> settings = observations->lastSettings();
    REQUIRE(settings.has_value());
    REQUIRE((*settings)["mode"].as<std::string>() == "full");
  }
}

TEST_CASE("F1-01: no declaration in the current request means no extension, whatever earlier requests declared", "[ext][ext_framework][F1-N-010]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);

  REQUIRE(isSuccess(server
                      ->handleRequest(mcp::jsonrpc::RequestContext {},
                                      makeModernRequest(30, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kExtensionId, settingsObject()))))
                      .get()));
  REQUIRE(observations->lastSettings().has_value());

  // Invariant 3: no inference across requests on 2026-07-28.
  REQUIRE(
    isSuccess(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(31, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(std::nullopt))).get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());

  // A declaration of a different extension does not answer for this one.
  REQUIRE(isSuccess(server
                      ->handleRequest(mcp::jsonrpc::RequestContext {},
                                      makeModernRequest(32, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kOtherExtensionId, settingsObject()))))
                      .get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());
}

TEST_CASE("F1-01: a legacy session that did not declare the extension reads as undeclared", "[ext][ext_framework][F1-N-011]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);
  initializeLegacy(*server, std::nullopt);

  REQUIRE(isSuccess(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(40, "tools/call", toolCallParams("observe"))).get()));
  REQUIRE(observations->settingsCount() == 1);
  REQUIRE_FALSE(observations->lastSettings().has_value());
}

TEST_CASE("F1-05: tool, resource, prompt and custom handlers see the caller's raw _meta", "[ext][ext_framework][F1-P-012]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);

  std::int64_t id = 50;
  for (auto &[method, params] : handlerRequests())
  {
    JsonValue modernParams = params;
    modernParams["_meta"] = JsonValue::object();
    modernParams["_meta"]["com.example/trace"] = "abc";
    REQUIRE(isSuccess(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(id++, method, modernParams, JsonValue::object())).get()));
    const std::optional<JsonValue> meta = observations->lastMeta();
    REQUIRE(meta.has_value());
    REQUIRE((*meta)["com.example/trace"].as<std::string>() == "abc");
    REQUIRE((*meta)[std::string(mcp::sdk::kMetaProtocolVersionKey)].as<std::string>() == kModernVersion);
  }

  // Legacy requests carry their _meta (e.g. progressToken) through as well.
  auto legacyServer = makeObservedServer(observations);
  initializeLegacy(*legacyServer, std::nullopt);
  JsonValue legacyParams = toolCallParams("observe");
  legacyParams["_meta"] = JsonValue::object();
  legacyParams["_meta"]["com.example/trace"] = "legacy";
  REQUIRE(isSuccess(legacyServer->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(60, "tools/call", legacyParams)).get()));
  REQUIRE(observations->lastMeta().has_value());
  REQUIRE((*observations->lastMeta())["com.example/trace"].as<std::string>() == "legacy");
}

TEST_CASE("F1-05: a request without _meta exposes no request meta", "[ext][ext_framework][F1-N-012]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);
  initializeLegacy(*server, std::nullopt);

  REQUIRE(isSuccess(server->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(70, "tools/call", toolCallParams("observe"))).get()));
  REQUIRE(observations->settingsCount() == 1);
  REQUIRE_FALSE(observations->lastMeta().has_value());
}

// ---------------------------------------------------------------------------
// F1-02 capability opt-in
// ---------------------------------------------------------------------------

TEST_CASE("F1-02: an extension added to ServerCapabilities is advertised in discover and initialize", "[ext][ext_framework][F1-P-020]")
{
  mcp::lifecycle::session::ServerCapabilities capabilities = toolsCapabilities();
  capabilities.setExtension(std::string(kExtensionId), settingsObject());
  capabilities.setExtension(std::string(kOtherExtensionId));
  REQUIRE(capabilities.removeExtension(kOtherExtensionId));
  REQUIRE(capabilities.extensionSettings(kExtensionId).has_value());
  REQUIRE(capabilities.tools().has_value());

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = capabilities;
  auto server = mcp::server::Server::create(configuration);

  const JsonValue discovered = discoverCapabilities(*server);
  REQUIRE(discovered["extensions"][std::string(kExtensionId)]["mode"].as<std::string>() == "full");
  REQUIRE_FALSE(discovered["extensions"].contains(kOtherExtensionId));
  REQUIRE(server->isExtensionEnabled(kExtensionId));

  auto legacyServer = mcp::server::Server::create(configuration);
  JsonValue params = JsonValue::object();
  params["protocolVersion"] = std::string(kLegacyVersion);
  params["capabilities"] = JsonValue::object();
  params["clientInfo"] = JsonValue::object();
  params["clientInfo"]["name"] = "c";
  params["clientInfo"]["version"] = "1";
  const mcp::jsonrpc::Response initialized = legacyServer->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(1, "initialize", params)).get();
  REQUIRE(isSuccess(initialized));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(initialized).result["capabilities"]["extensions"].contains(kExtensionId));
}

TEST_CASE("F1-02: invalid extension entries are refused and nothing is advertised by default", "[ext][ext_framework][F1-N-020]")
{
  mcp::lifecycle::session::ServerCapabilities serverCapabilities;
  REQUIRE_THROWS_AS(serverCapabilities.setExtension("no-prefix"), std::invalid_argument);
  REQUIRE_THROWS_AS(serverCapabilities.setExtension(std::string(kExtensionId), JsonValue("not-an-object")), std::invalid_argument);
  REQUIRE_FALSE(serverCapabilities.extensions().has_value());
  REQUIRE_FALSE(serverCapabilities.removeExtension(kExtensionId));

  mcp::lifecycle::session::ClientCapabilities clientCapabilities;
  REQUIRE_THROWS_AS(clientCapabilities.setExtension("/bad"), std::invalid_argument);
  REQUIRE_FALSE(clientCapabilities.extensions().has_value());

  // Invariant 1: off by default.
  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  const JsonValue discovered = discoverCapabilities(*server);
  REQUIRE_FALSE(discovered.contains("extensions"));
  REQUIRE_FALSE(server->isExtensionEnabled(kExtensionId));
}

TEST_CASE("F1-02: SimpleServer opts in to an extension and runs configure hooks", "[ext][ext_framework][F1-P-021]")
{
  const auto hookRuns = std::make_shared<int>(0);
  auto simple = mcp::server::SimpleServer::create("simple", "1.0.0");
  simple.extension(std::string(kExtensionId), settingsObject())
    .configure(
      [hookRuns](mcp::server::Server &server) -> void
      {
        ++*hookRuns;
        mcp::ext::ExtensionDescriptor descriptor;
        descriptor.id = std::string(kExtensionId);
        descriptor.methods = {std::string(kExtensionMethod)};
        server.extensionRegistry().registerExtension(descriptor);
      });

  auto server = simple.build();
  REQUIRE(*hookRuns == 1);
  REQUIRE(server->isExtensionEnabled(kExtensionId));
  REQUIRE(server->extensionRegistry().extensionForMethod(kExtensionMethod) == std::optional<std::string>(std::string(kExtensionId)));
  const JsonValue discovered = discoverCapabilities(*server);
  REQUIRE(discovered["extensions"][std::string(kExtensionId)]["mode"].as<std::string>() == "full");
}

TEST_CASE("F1-02: SimpleServer advertises no extension unless opted in, and refuses invalid or late opt-ins", "[ext][ext_framework][F1-N-021]")
{
  auto simple = mcp::server::SimpleServer::create("simple", "1.0.0");
  REQUIRE_THROWS_AS(simple.extension("invalid"), std::invalid_argument);

  auto server = simple.build();
  REQUIRE_FALSE(server->isExtensionEnabled(kExtensionId));
  REQUIRE_FALSE(discoverCapabilities(*server).contains("extensions"));
  REQUIRE_THROWS_AS(simple.extension(std::string(kExtensionId)), std::logic_error);
}

// ---------------------------------------------------------------------------
// F1-03 extension method registry
// ---------------------------------------------------------------------------

namespace
{

auto makeExtensionServer(bool enableExtension, const std::shared_ptr<Observations> &observations) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = toolsCapabilities();
  if (enableExtension)
  {
    configuration.capabilities.setExtension(std::string(kExtensionId));
  }

  auto server = mcp::server::Server::create(std::move(configuration));
  mcp::ext::ExtensionDescriptor descriptor;
  descriptor.id = std::string(kExtensionId);
  descriptor.methods = {std::string(kExtensionMethod), std::string(kExtensionNotification)};
  server->extensionRegistry().registerExtension(descriptor);

  server->registerRequestHandler(std::string(kExtensionMethod),
                                 [observations](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   {
                                     const std::scoped_lock lock(observations->mutex);
                                     ++observations->extensionMethodCalls;
                                   }

                                   std::promise<mcp::jsonrpc::Response> promise;
                                   // The extension requires the client's declaration on this request.
                                   if (!mcp::ext::clientDeclaresExtension(context, kExtensionId))
                                   {
                                     promise.set_value(mcp::ext::makeMissingExtensionResponse(request.id, kExtensionId));
                                     return promise.get_future();
                                   }

                                   JsonValue result = JsonValue::object();
                                   result["widget"] = "w1";
                                   promise.set_value(mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, std::move(result))});
                                   return promise.get_future();
                                 });
  server->registerNotificationHandler(std::string(kExtensionNotification),
                                      [observations](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                      {
                                        const std::scoped_lock lock(observations->mutex);
                                        ++observations->notificationCalls;
                                      });
  return server;
}

auto makeModernNotification(std::string_view method) -> mcp::jsonrpc::Notification
{
  mcp::jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = JsonValue::object();
  (*notification.params)["_meta"] = JsonValue::object();
  (*notification.params)["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  (*notification.params)["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  return notification;
}

}  // namespace

TEST_CASE("F1-03: an enabled extension's method and notification dispatch in both modes", "[ext][ext_framework][F1-P-030]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeExtensionServer(/*enableExtension=*/true, observations);

  const mcp::jsonrpc::Response modern =
    server
      ->handleRequest(mcp::jsonrpc::RequestContext {},
                      makeModernRequest(1, kExtensionMethod, JsonValue::object(), clientCapabilitiesWith(extensionsWith(kExtensionId, JsonValue::object()))))
      .get();
  REQUIRE(isSuccess(modern));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(modern).result["widget"].as<std::string>() == "w1");

  server->handleNotification(mcp::jsonrpc::RequestContext {}, makeModernNotification(kExtensionNotification));

  auto legacyServer = makeExtensionServer(/*enableExtension=*/true, observations);
  initializeLegacy(*legacyServer, extensionsWith(kExtensionId, JsonValue::object()));
  REQUIRE(isSuccess(legacyServer->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(2, kExtensionMethod, JsonValue::object())).get()));
  mcp::jsonrpc::Notification legacyNotification;
  legacyNotification.method = std::string(kExtensionNotification);
  legacyServer->handleNotification(mcp::jsonrpc::RequestContext {}, legacyNotification);

  const std::scoped_lock lock(observations->mutex);
  REQUIRE(observations->extensionMethodCalls == 2);
  REQUIRE(observations->notificationCalls == 2);
}

TEST_CASE("F1-03: a disabled extension's method answers -32601 and its handlers never run", "[ext][ext_framework][F1-N-030]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeExtensionServer(/*enableExtension=*/false, observations);

  const mcp::jsonrpc::Response modern =
    server
      ->handleRequest(mcp::jsonrpc::RequestContext {},
                      makeModernRequest(1, kExtensionMethod, JsonValue::object(), clientCapabilitiesWith(extensionsWith(kExtensionId, JsonValue::object()))))
      .get();
  REQUIRE(errorCode(modern) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
  server->handleNotification(mcp::jsonrpc::RequestContext {}, makeModernNotification(kExtensionNotification));

  auto legacyServer = makeExtensionServer(/*enableExtension=*/false, observations);
  initializeLegacy(*legacyServer, extensionsWith(kExtensionId, JsonValue::object()));
  const mcp::jsonrpc::Response legacy = legacyServer->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(2, kExtensionMethod, JsonValue::object())).get();
  REQUIRE(errorCode(legacy) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
  mcp::jsonrpc::Notification legacyNotification;
  legacyNotification.method = std::string(kExtensionNotification);
  legacyServer->handleNotification(mcp::jsonrpc::RequestContext {}, legacyNotification);

  const std::scoped_lock lock(observations->mutex);
  REQUIRE(observations->extensionMethodCalls == 0);
  REQUIRE(observations->notificationCalls == 0);
}

TEST_CASE("F1-03: the -32021 helper names the missing extension in requiredCapabilities", "[ext][ext_framework][F1-P-031]")
{
  JsonValue required = JsonValue::object();
  required["mode"] = "full";
  const mcp::sdk::JsonRpcError error = mcp::ext::makeMissingExtensionError(kExtensionId, required);
  REQUIRE(error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMissingRequiredClientCapability));
  REQUIRE(error.code == -32021);
  REQUIRE(error.data.has_value());
  REQUIRE((*error.data)["requiredCapabilities"]["extensions"][std::string(kExtensionId)]["mode"].as<std::string>() == "full");

  // The tasks extension's existing error is built by the same helper.
  const mcp::jsonrpc::Response response = mcp::ext::makeMissingExtensionResponse(mcp::jsonrpc::RequestId {std::int64_t {4}}, mcp::sdk::kExtensionTasksId);
  REQUIRE(errorCode(response) == -32021);
  REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(response).error.data.value()["requiredCapabilities"]["extensions"].contains(mcp::sdk::kExtensionTasksId));
}

TEST_CASE("F1-03: a request without the client's declaration is refused with -32021 and no result", "[ext][ext_framework][F1-N-031]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeExtensionServer(/*enableExtension=*/true, observations);

  const mcp::jsonrpc::Response response =
    server->handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(1, kExtensionMethod, JsonValue::object(), clientCapabilitiesWith(std::nullopt))).get();
  REQUIRE(errorCode(response) == -32021);
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(response).error;
  REQUIRE(error.data.value()["requiredCapabilities"]["extensions"].contains(kExtensionId));
}

TEST_CASE("F1-03: tasks gating runs on the registry with unchanged behaviour", "[ext][ext_framework][F1-P-032]")
{
  // Built-in binding.
  auto plain = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  REQUIRE(plain->extensionRegistry().extensionForMethod("tasks/get") == std::optional<std::string>(std::string(mcp::sdk::kExtensionTasksId)));
  REQUIRE(plain->extensionRegistry().extensionForMethod("tasks/update") == std::optional<std::string>(std::string(mcp::sdk::kExtensionTasksId)));
  REQUIRE(plain->extensionRegistry().extensionForMethod("tasks/cancel") == std::optional<std::string>(std::string(mcp::sdk::kExtensionTasksId)));

  // Enabled through the extensions map or the legacy tasks capability bridge:
  // tasks/get reaches the tasks handler, which refuses the unknown task with
  // its own -32602 (neither -32601 nor an internal error).
  JsonValue params = JsonValue::object();
  params["taskId"] = "missing";
  for (const bool viaBridge : {false, true})
  {
    mcp::server::ServerConfiguration configuration;
    if (viaBridge)
    {
      configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
        std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::TasksCapability {}, std::nullopt);
    }
    else
    {
      configuration.capabilities.setExtension(std::string(mcp::sdk::kExtensionTasksId));
    }

    auto server = mcp::server::Server::create(std::move(configuration));
    REQUIRE(server->isExtensionEnabled(mcp::sdk::kExtensionTasksId));
    const mcp::jsonrpc::Response response =
      server
        ->handleRequest(mcp::jsonrpc::RequestContext {},
                        makeModernRequest(1, "tasks/get", params, clientCapabilitiesWith(extensionsWith(mcp::sdk::kExtensionTasksId, JsonValue::object()))))
        .get();
    REQUIRE(errorCode(response) == std::optional<std::int32_t>(static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidParams)));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(response).error.message == "Failed to retrieve task: Task not found");
  }
}

TEST_CASE("F1-03: tasks methods stay -32601 without tasks, and the registry refuses core or conflicting bindings", "[ext][ext_framework][F1-N-032]")
{
  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  JsonValue params = JsonValue::object();
  params["taskId"] = "t";
  const mcp::jsonrpc::Response response =
    server
      ->handleRequest(mcp::jsonrpc::RequestContext {},
                      makeModernRequest(1, "tasks/get", params, clientCapabilitiesWith(extensionsWith(mcp::sdk::kExtensionTasksId, JsonValue::object()))))
      .get();
  REQUIRE(errorCode(response) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));

  mcp::ext::ExtensionRegistry &registry = server->extensionRegistry();
  mcp::ext::ExtensionDescriptor core;
  core.id = std::string(kExtensionId);
  core.methods = {"tools/call"};
  REQUIRE_THROWS_AS(registry.registerExtension(core), std::invalid_argument);

  mcp::ext::ExtensionDescriptor conflicting;
  conflicting.id = std::string(kExtensionId);
  conflicting.methods = {"tasks/get"};
  REQUIRE_THROWS_AS(registry.registerExtension(conflicting), std::invalid_argument);

  mcp::ext::ExtensionDescriptor invalidId;
  invalidId.id = "no-prefix";
  REQUIRE_THROWS_AS(registry.registerExtension(invalidId), std::invalid_argument);

  REQUIRE_FALSE(registry.find(kExtensionId).has_value());
  REQUIRE(registry.extensionForMethod("tools/call") == std::nullopt);
}

// ---------------------------------------------------------------------------
// F1-08 settings validation on receipt (server side)
// ---------------------------------------------------------------------------

TEST_CASE("F1-08: a declaration with a known revision is accepted", "[ext][ext_framework][F1-P-080]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);
  mcp::ext::ExtensionDescriptor descriptor;
  descriptor.id = std::string(kExtensionId);
  descriptor.knownRevisions = {"2"};
  server->extensionRegistry().registerExtension(descriptor);

  for (const std::optional<std::string> &revision : {std::optional<std::string> {}, std::optional<std::string> {"2"}})
  {
    REQUIRE(
      isSuccess(server
                  ->handleRequest(mcp::jsonrpc::RequestContext {},
                                  makeModernRequest(1, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kExtensionId, settingsObject(revision)))))
                  .get()));
    const std::optional<JsonValue> settings = observations->lastSettings();
    REQUIRE(settings.has_value());
    REQUIRE((*settings)["mode"].as<std::string>() == "full");
  }
}

TEST_CASE("F1-08: unknown revisions, invalid ids and non-object settings disable the declaration", "[ext][ext_framework][F1-N-080]")
{
  const auto observations = std::make_shared<Observations>();
  auto server = makeObservedServer(observations);
  mcp::ext::ExtensionDescriptor descriptor;
  descriptor.id = std::string(kExtensionId);
  descriptor.knownRevisions = {"2"};
  server->extensionRegistry().registerExtension(descriptor);

  // Unknown revision string.
  REQUIRE(isSuccess(server
                      ->handleRequest(mcp::jsonrpc::RequestContext {},
                                      makeModernRequest(1, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kExtensionId, settingsObject("3")))))
                      .get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());

  // Non-string revision.
  JsonValue numericRevision = settingsObject();
  numericRevision["revision"] = 2;
  REQUIRE(isSuccess(server
                      ->handleRequest(mcp::jsonrpc::RequestContext {},
                                      makeModernRequest(2, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kExtensionId, numericRevision))))
                      .get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());

  // Non-object settings.
  REQUIRE(isSuccess(server
                      ->handleRequest(mcp::jsonrpc::RequestContext {},
                                      makeModernRequest(3, "tools/call", toolCallParams("observe"), clientCapabilitiesWith(extensionsWith(kExtensionId, JsonValue(true)))))
                      .get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());

  // An unregistered extension knows only the initial revision.
  const mcp::sdk::ExtensionsMap accepted = server->extensionRegistry().acceptPeerExtensions(extensionsWith(kOtherExtensionId, settingsObject("2")));
  REQUIRE(accepted.empty());

  // Invalid identifiers are dropped, valid neighbours survive.
  JsonValue mixed = JsonValue::object();
  mixed["no-prefix"] = JsonValue::object();
  mixed[std::string(kOtherExtensionId)] = JsonValue::object();
  const mcp::sdk::ExtensionsMap sanitized = mcp::ext::sanitizeExtensions(mixed);
  REQUIRE(sanitized.size() == 1);
  REQUIRE(sanitized.count(std::string(kOtherExtensionId)) == 1);

  // The legacy path applies the same rule to initialize declarations.
  auto legacyServer = makeObservedServer(observations);
  legacyServer->extensionRegistry().registerExtension(descriptor);
  initializeLegacy(*legacyServer, extensionsWith(kExtensionId, settingsObject("3")));
  REQUIRE(isSuccess(legacyServer->handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(5, "tools/call", toolCallParams("observe"))).get()));
  REQUIRE_FALSE(observations->lastSettings().has_value());
}

TEST_CASE("F1-03: an extension cannot claim core notifications or the legacy core task methods", "[ext][ext_framework][F1-N-033]")
{
  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  mcp::ext::ExtensionRegistry &registry = server->extensionRegistry();
  for (const std::string_view method : {"notifications/tools/list_changed",
                                        "notifications/prompts/list_changed",
                                        "notifications/resources/list_changed",
                                        "notifications/resources/updated",
                                        "notifications/subscriptions/acknowledged",
                                        "notifications/elicitation/complete",
                                        "notifications/tasks/status",
                                        "tasks/list",
                                        "tasks/result"})
  {
    mcp::ext::ExtensionDescriptor descriptor;
    descriptor.id = std::string(kExtensionId);
    descriptor.methods = {std::string(method)};
    REQUIRE_THROWS_AS(registry.registerExtension(descriptor), std::invalid_argument);
    REQUIRE_FALSE(registry.extensionForMethod(method).has_value());
  }
  REQUIRE_FALSE(registry.find(kExtensionId).has_value());
}

TEST_CASE("F1-01: a 2026-07-28 notification without clientCapabilities sees no extension negotiated at initialize", "[ext][ext_framework][F1-N-013]")
{
  struct Seen
  {
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::optional<JsonValue>> settings;
  };
  const auto seen = std::make_shared<Seen>();

  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  server->registerNotificationHandler("notifications/test/observe",
                                      [seen](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Notification &) -> void
                                      {
                                        {
                                          const std::scoped_lock lock(seen->mutex);
                                          seen->settings.push_back(mcp::ext::clientExtensionSettings(context, kExtensionId));
                                        }
                                        seen->condition.notify_all();
                                      });
  initializeLegacy(*server, extensionsWith(kExtensionId, JsonValue::object()));

  const auto notify = [&server](std::optional<JsonValue> capabilities) -> void
  {
    mcp::jsonrpc::Notification notification;
    notification.method = "notifications/test/observe";
    notification.params = JsonValue::object();
    (*notification.params)["_meta"] = JsonValue::object();
    (*notification.params)["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
    if (capabilities.has_value())
    {
      (*notification.params)["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(*capabilities);
    }
    server->handleNotification(mcp::jsonrpc::RequestContext {}, notification);
  };
  const auto waitForCount = [&seen](std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(seen->mutex);
    return seen->condition.wait_for(lock, std::chrono::seconds(10), [&seen, count]() -> bool { return seen->settings.size() >= count; });
  };

  notify(std::nullopt);
  REQUIRE(waitForCount(1));
  // Control: the same notification declaring the extension sees it.
  notify(clientCapabilitiesWith(extensionsWith(kExtensionId, JsonValue::object())));
  REQUIRE(waitForCount(2));

  const std::scoped_lock lock(seen->mutex);
  REQUIRE_FALSE(seen->settings[0].has_value());
  REQUIRE(seen->settings[1].has_value());
}

namespace
{

/// Records what a subscription stream carried.
class CountingSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const mcp::jsonrpc::Message &message) -> bool override
  {
    const std::scoped_lock lock(mutex_);
    if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
    {
      methods_.push_back(std::get<mcp::jsonrpc::Notification>(message).method);
    }
    return true;
  }

  [[nodiscard]] auto count(std::string_view method) const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(std::count(methods_.begin(), methods_.end(), method));
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::string> methods_;
};

auto listenRequest(std::int64_t id, std::string_view filterKey) -> mcp::jsonrpc::Request
{
  JsonValue params = JsonValue::object();
  params["notifications"] = JsonValue::object();
  params["notifications"][filterKey] = true;
  return makeModernRequest(id, "subscriptions/listen", std::move(params), JsonValue::object());
}

auto listChangedServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability tools;
  tools.listChanged = true;
  mcp::lifecycle::session::ResourcesCapability resources;
  resources.listChanged = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resources, tools, std::nullopt, std::nullopt);
  return mcp::server::Server::create(std::move(configuration));
}

}  // namespace

TEST_CASE("Subscriptions: a caller cannot cancel another caller's subscription that uses the same request id", "[ext][ext_framework][F1-N-006]")
{
  auto server = listChangedServer();
  const auto aliceSink = std::make_shared<CountingSink>();
  const auto bobSink = std::make_shared<CountingSink>();
  const auto aliceEnded = std::make_shared<std::atomic<bool>>(false);
  const auto bobEnded = std::make_shared<std::atomic<bool>>(false);

  // Two stateless HTTP callers, each on its own request stream, both id 1.
  mcp::jsonrpc::RequestContext alice;
  alice.streamId = "s-alice";
  alice.authContext = "alice";
  mcp::jsonrpc::RequestContext bob;
  bob.streamId = "s-bob";
  bob.authContext = "bob";
  std::vector<mcp::jsonrpc::Message> ack;
  REQUIRE_FALSE(server
                  ->openSubscriptionStream(
                    alice, listenRequest(1, "toolsListChanged"), aliceSink, ack, [aliceEnded](const std::optional<mcp::jsonrpc::Response> &) -> void { aliceEnded->store(true); })
                  .has_value());
  REQUIRE_FALSE(server
                  ->openSubscriptionStream(
                    bob, listenRequest(1, "toolsListChanged"), bobSink, ack, [bobEnded](const std::optional<mcp::jsonrpc::Response> &) -> void { bobEnded->store(true); })
                  .has_value());
  REQUIRE(server->subscriptionRegistry()->activate(mcp::jsonrpc::RequestId {std::int64_t {1}}, std::string_view("s-alice")));
  REQUIRE(server->subscriptionRegistry()->activate(mcp::jsonrpc::RequestId {std::int64_t {1}}, std::string_view("s-bob")));

  mcp::jsonrpc::Notification cancel;
  cancel.method = "notifications/cancelled";
  cancel.params = JsonValue::object();
  (*cancel.params)["requestId"] = 1;

  // An anonymous caller cannot be told apart from others: it cancels nothing.
  server->handleNotification(mcp::jsonrpc::RequestContext {}, cancel);
  // Bob cancels his own subscription only.
  mcp::jsonrpc::RequestContext bobCancels;
  bobCancels.authContext = "bob";
  server->handleNotification(bobCancels, cancel);

  REQUIRE(bobEnded->load());
  REQUIRE_FALSE(aliceEnded->load());
  REQUIRE(server->subscriptionRegistry()->isActive(mcp::jsonrpc::RequestId {std::int64_t {1}}, std::string_view("s-alice")));
  REQUIRE_FALSE(server->subscriptionRegistry()->isActive(mcp::jsonrpc::RequestId {std::int64_t {1}}, std::string_view("s-bob")));

  static_cast<void>(server->notifyToolsListChanged());
  REQUIRE(aliceSink->count("notifications/tools/list_changed") == 1);
  REQUIRE(bobSink->count("notifications/tools/list_changed") == 0);
}

TEST_CASE("Resources: unregistering an unlisted resource sends no list_changed", "[ext][ext_framework][F1-N-101]")
{
  auto server = listChangedServer();
  const auto sink = std::make_shared<CountingSink>();
  std::vector<mcp::jsonrpc::Message> ack;
  REQUIRE_FALSE(
    server
      ->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, listenRequest(1, "resourcesListChanged"), sink, ack, [](const std::optional<mcp::jsonrpc::Response> &) -> void {})
      .has_value());
  REQUIRE(server->subscriptionRegistry()->activate(mcp::jsonrpc::RequestId {std::int64_t {1}}));

  const auto readHandler = [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
  { return {mcp::server::ResourceContent::text(context.uri, "x")}; };
  mcp::server::ResourceDefinition hidden;
  hidden.uri = "ui://widget/hidden";
  hidden.name = "hidden";
  hidden.listed = false;
  server->registerResource(hidden, readHandler);
  REQUIRE(server->unregisterResource("ui://widget/hidden"));
  REQUIRE(sink->count("notifications/resources/list_changed") == 0);

  // Control: a listed resource changes the list both ways.
  mcp::server::ResourceDefinition shown;
  shown.uri = "test://shown";
  shown.name = "shown";
  server->registerResource(shown, readHandler);
  REQUIRE(server->unregisterResource("test://shown"));
  REQUIRE(sink->count("notifications/resources/list_changed") == 2);
}

// ---------------------------------------------------------------------------
// Extension start validators (Server::setExtensionStartValidator)
// ---------------------------------------------------------------------------

namespace
{

constexpr std::string_view kCheckedExtensionId = "com.example/start-checked";

/// A server whose capabilities advertise @p extensionId, or no extension.
auto serverAdvertising(std::optional<std::string_view> extensionId) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  if (extensionId.has_value())
  {
    configuration.capabilities.setExtension(std::string(*extensionId));
  }
  return mcp::server::Server::create(std::move(configuration));
}

/// Installs the process-wide validator of kCheckedExtensionId for one scope.
class ExtensionValidatorScope
{
public:
  explicit ExtensionValidatorScope(mcp::server::Server::StartValidator validator)
  {
    mcp::server::Server::setExtensionStartValidator(std::string(kCheckedExtensionId), std::move(validator));
  }

  ~ExtensionValidatorScope() { mcp::server::Server::setExtensionStartValidator(std::string(kCheckedExtensionId), nullptr); }

  ExtensionValidatorScope(const ExtensionValidatorScope &) = delete;
  ExtensionValidatorScope(ExtensionValidatorScope &&) = delete;
  auto operator=(const ExtensionValidatorScope &) -> ExtensionValidatorScope & = delete;
  auto operator=(ExtensionValidatorScope &&) -> ExtensionValidatorScope & = delete;
};

}  // namespace

TEST_CASE("Start validators: an extension's start validator runs for every server that advertises the extension", "[ext][ext_framework][F1-P-102]")
{
  const auto checked = std::make_shared<std::vector<const mcp::server::Server *>>();
  const ExtensionValidatorScope scope([checked](const mcp::server::Server &server) -> void { checked->push_back(&server); });

  // Installed once, before or after the servers exist.
  auto first = serverAdvertising(kCheckedExtensionId);
  auto second = serverAdvertising(kCheckedExtensionId);
  first->validateStart();
  second->start();
  REQUIRE(*checked == std::vector<const mcp::server::Server *> {first.get(), second.get()});
  second->stop();

  // A validator the server installed under the extension id runs instead.
  auto own = serverAdvertising(kCheckedExtensionId);
  const auto ownRuns = std::make_shared<int>(0);
  own->setStartValidator(std::string(kCheckedExtensionId), [ownRuns](const mcp::server::Server &) -> void { ++*ownRuns; });
  own->validateStart();
  REQUIRE(*ownRuns == 1);
  REQUIRE(checked->size() == 2);
}

TEST_CASE("Start validators: an extension's refusing validator stops only servers that advertise the extension", "[ext][ext_framework][F1-N-102]")
{
  const auto runs = std::make_shared<std::atomic<int>>(0);
  const ExtensionValidatorScope scope(
    [runs](const mcp::server::Server &) -> void
    {
      ++*runs;
      throw std::runtime_error("start-checked refused");
    });

  // Not advertised: never run, and the servers start.
  auto plain = serverAdvertising(std::nullopt);
  auto other = serverAdvertising(kOtherExtensionId);
  plain->validateStart();
  other->start();
  other->stop();
  REQUIRE(runs->load() == 0);

  // Advertised: the start is refused.
  auto advertising = serverAdvertising(kCheckedExtensionId);
  REQUIRE_THROWS_WITH(advertising->start(), "start-checked refused");
  REQUIRE(runs->load() == 1);

  // Removed: it no longer runs.
  mcp::server::Server::setExtensionStartValidator(std::string(kCheckedExtensionId), nullptr);
  advertising->validateStart();
  REQUIRE(runs->load() == 1);
}

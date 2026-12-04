// APP: MCP Apps server helpers (plan section 6.4, rows APP-01 to APP-07),
// against the vendored stable revision (ext-apps 298e884e, 2026-01-26).

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <jsoncons/json.hpp>
#include <mcp/ext/all.hpp>
#include <mcp/ext/apps/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/simple_server.hpp>
#include <mcp/server/stdio_runner.hpp>
#include <mcp/util/all.hpp>

#include "ext_tasks_test_support.hpp"

namespace
{

using mcp::jsonrpc::JsonValue;
namespace apps = mcp::ext::apps;

constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kLegacyVersion = mcp::sdk::kProtocolVersion20251125;
constexpr std::string_view kWidgetUri = "ui://weather/dashboard";
constexpr std::string_view kWidgetHtml = "<!DOCTYPE html><html><body>weather</body></html>";
// base64("<html></html>")
constexpr std::string_view kBlobHtmlBase64 = "PGh0bWw+PC9odG1sPg==";
constexpr std::string_view kFallbackText = "Sunny, 21 C in Berlin";

auto parseJson(std::string_view text) -> JsonValue
{
  return JsonValue::parse(text);
}

auto serialize(const JsonValue &value) -> std::string
{
  std::string text;
  value.dump(text);
  return text;
}

// ---------------------------------------------------------------------------
// Vendored schemas
// ---------------------------------------------------------------------------

auto appsSchemaDocument() -> const JsonValue &
{
  static const JsonValue document = []() -> JsonValue
  {
    std::ifstream file(MCP_TEST_EXT_APPS_SCHEMA_PATH);
    if (!file.good())
    {
      throw std::runtime_error("cannot open the vendored ext-apps schema");
    }
    return JsonValue::parse(file);
  }();
  return document;
}

/// Validates @p instance against `$defs/<definition>` of the vendored
/// ext-apps stable schema (each definition is self-contained).
auto validateAppsSchema(std::string_view definition, const JsonValue &instance) -> mcp::schema::ValidationResult
{
  mcp::schema::SchemaValidationOptions options;
  options.mode = mcp::schema::ToolSchemaMode::kModern;
  return mcp::schema::Validator::validateInstanceAgainstSchema(appsSchemaDocument().at("$defs").at(definition), instance, options);
}

auto validateCoreSchema(std::string_view definition, const JsonValue &instance) -> mcp::schema::ValidationResult
{
  static const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchemaForRevision(kModernVersion);
  return validator.validateInstance(instance, definition);
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

auto exactMimeTypes() -> JsonValue
{
  JsonValue mimeTypes = JsonValue::array();
  mimeTypes.push_back(std::string(apps::kMimeType));
  return mimeTypes;
}

/// `extensions` object declaring Apps with @p settings.
auto appsDeclaration(JsonValue settings) -> JsonValue
{
  JsonValue extensions = JsonValue::object();
  extensions[apps::kExtensionId] = std::move(settings);
  return extensions;
}

auto mimeTypesSettings(JsonValue mimeTypes) -> JsonValue
{
  JsonValue settings = JsonValue::object();
  settings["mimeTypes"] = std::move(mimeTypes);
  return settings;
}

auto capabilitiesWith(std::optional<JsonValue> extensions) -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  if (extensions.has_value())
  {
    capabilities["extensions"] = std::move(*extensions);
  }
  return capabilities;
}

auto appsCapabilities() -> JsonValue
{
  return capabilitiesWith(appsDeclaration(mimeTypesSettings(exactMimeTypes())));
}

auto makeModernRequest(std::int64_t id, std::string_view method, JsonValue params, JsonValue clientCapabilities) -> mcp::jsonrpc::Request
{
  JsonValue meta = JsonValue::object();
  meta[mcp::sdk::kMetaProtocolVersionKey] = std::string(kModernVersion);
  meta[mcp::sdk::kMetaClientCapabilitiesKey] = std::move(clientCapabilities);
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

auto isSuccess(const mcp::jsonrpc::Response &response) -> bool
{
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response);
}

auto resultOf(const mcp::jsonrpc::Response &response) -> JsonValue
{
  REQUIRE(isSuccess(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result;
}

auto modern(mcp::server::Server &server, std::int64_t id, std::string_view method, JsonValue params, JsonValue clientCapabilities = JsonValue::object()) -> mcp::jsonrpc::Response
{
  return server.handleRequest(mcp::jsonrpc::RequestContext {}, makeModernRequest(id, method, std::move(params), std::move(clientCapabilities))).get();
}

auto legacy(mcp::server::Server &server, std::int64_t id, std::string_view method, JsonValue params) -> mcp::jsonrpc::Response
{
  return server.handleRequest(mcp::jsonrpc::RequestContext {}, makeLegacyRequest(id, method, std::move(params))).get();
}

/// Legacy handshake; returns the initialize result.
auto initializeLegacy(mcp::server::Server &server, std::optional<JsonValue> extensions) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["protocolVersion"] = std::string(kLegacyVersion);
  params["capabilities"] = capabilitiesWith(std::move(extensions));
  params["clientInfo"] = JsonValue::object();
  params["clientInfo"]["name"] = "legacy-host";
  params["clientInfo"]["version"] = "1.0.0";
  JsonValue result = resultOf(legacy(server, 1, "initialize", std::move(params)));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
  return result;
}

auto uriParams(std::string_view uri) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["uri"] = std::string(uri);
  return params;
}

auto toolCallParams(std::string_view tool) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["name"] = std::string(tool);
  params["arguments"] = JsonValue::object();
  return params;
}

auto findByKey(const JsonValue &items, std::string_view key, std::string_view value) -> std::optional<JsonValue>
{
  for (const JsonValue &item : items.array_range())
  {
    if (item.contains(key) && item.at(key).as<std::string>() == value)
    {
      return item;
    }
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Servers
// ---------------------------------------------------------------------------

auto serverCapabilities(bool enableApps) -> mcp::lifecycle::session::ServerCapabilities
{
  mcp::lifecycle::session::ServerCapabilities capabilities(mcp::lifecycle::session::LoggingCapability {},
                                                           std::nullopt,
                                                           mcp::lifecycle::session::PromptsCapability {},
                                                           mcp::lifecycle::session::ResourcesCapability {},
                                                           mcp::lifecycle::session::ToolsCapability {},
                                                           std::nullopt,
                                                           std::nullopt);
  if (enableApps)
  {
    apps::enableApps(capabilities);
  }
  return capabilities;
}

auto makeServer(bool enableApps = true) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = serverCapabilities(enableApps);
  return mcp::server::Server::create(std::move(configuration));
}

auto fullUiMeta() -> apps::UiResourceMeta
{
  apps::UiResourceCsp csp;
  csp.connectDomains = std::vector<std::string> {"https://api.weather.example"};
  csp.resourceDomains = std::vector<std::string> {"https://cdn.example", "https://*.cdn.example"};
  csp.frameDomains = std::vector<std::string> {"https://player.example"};
  csp.baseUriDomains = std::vector<std::string> {"https://cdn.example"};

  apps::UiResourcePermissions permissions;
  permissions.camera = true;
  permissions.clipboardWrite = true;

  apps::UiResourceMeta meta;
  meta.csp = std::move(csp);
  meta.permissions = permissions;
  meta.domain = "a904794854a047f6.claudemcpcontent.com";
  meta.prefersBorder = true;
  return meta;
}

auto fullUiMetaJson() -> JsonValue
{
  return parseJson(R"({
    "csp": {
      "connectDomains": ["https://api.weather.example"],
      "resourceDomains": ["https://cdn.example", "https://*.cdn.example"],
      "frameDomains": ["https://player.example"],
      "baseUriDomains": ["https://cdn.example"]
    },
    "permissions": {"camera": {}, "clipboardWrite": {}},
    "domain": "a904794854a047f6.claudemcpcontent.com",
    "prefersBorder": true
  })");
}

auto widgetResource(std::string_view uri = kWidgetUri) -> apps::UiResource
{
  apps::UiResource resource;
  resource.uri = std::string(uri);
  resource.name = "weather_dashboard";
  resource.description = "Interactive weather dashboard";
  resource.text = std::string(kWidgetHtml);
  return resource;
}

auto weatherTool(std::string name = "show_weather") -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition tool;
  tool.name = std::move(name);
  tool.description = "Current weather";
  tool.inputSchema = JsonValue::object();
  tool.inputSchema["type"] = "object";
  return tool;
}

auto widgetLink(std::string_view uri = kWidgetUri) -> apps::ToolUiLink
{
  apps::ToolUiLink link;
  link.resourceUri = std::string(uri);
  return link;
}

auto fallbackHandler() -> mcp::server::ToolHandler
{
  return [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
  {
    mcp::server::CallToolResult result = mcp::server::CallToolResult::text(kFallbackText);
    if (apps::clientSupportsApps(context.requestContext))
    {
      // Branching happens inside tools/call: only the UI payload differs.
      result.structuredContent = parseJson(R"({"temperatureC": 21, "city": "Berlin"})");
    }
    return result;
  };
}

/// A server with the widget resource and the linked show_weather tool.
auto makeWeatherServer(bool enableApps = true) -> std::shared_ptr<mcp::server::Server>
{
  auto server = makeServer(enableApps);
  apps::registerUiResource(*server, widgetResource());
  apps::registerAppTool(*server, weatherTool(), widgetLink(), fallbackHandler());
  return server;
}

/// A UI resource served through core Server::registerResource, the route for
/// HTML generated on each read (no Apps helper involved).
auto registerCoreWidget(mcp::server::Server &server, std::string_view uri = kWidgetUri) -> void
{
  mcp::server::ResourceDefinition definition;
  definition.uri = std::string(uri);
  definition.name = "generated_dashboard";
  definition.mimeType = std::string(apps::kMimeType);
  server.registerResource(std::move(definition),
                          [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                          { return {mcp::server::ResourceContent::text(context.uri, std::string(kWidgetHtml), std::string(apps::kMimeType))}; });
}

/// An Apps server that also enables the tasks extension (2026-07-28).
auto makeAppsTaskServer(const std::shared_ptr<tsk_test::ObservedTaskStore> &store) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = serverCapabilities(true);
  configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
  configuration.taskStore = store;
  return mcp::server::Server::create(std::move(configuration));
}

/// Apps tool handler that answers with runAsTask; the work returns @p result.
auto taskHandler(mcp::server::CallToolResult result) -> mcp::server::ToolHandler
{
  return [result](const mcp::server::ToolCallContext & /*context*/) -> mcp::server::CallToolResult
  { return mcp::server::CallToolResult::runAsTask([result](mcp::server::ToolTaskContext & /*task*/) -> mcp::server::CallToolResult { return result; }); };
}

/// tools/call from an Apps host; @p declareTasks lets the server answer with a task.
auto callAppsTool(mcp::server::Server &server, std::int64_t id, const std::string &tool, bool declareTasks) -> JsonValue
{
  return resultOf(tsk_test::callTool(server, id, tool, JsonValue::object(), declareTasks, std::nullopt, appsCapabilities()));
}

/// The tool result a finished task holds, as `tasks/get` returns it.
auto finishedTaskResult(mcp::server::Server &server, tsk_test::ObservedTaskStore &store, const JsonValue &created) -> JsonValue
{
  REQUIRE(created["resultType"].as<std::string>() == "task");
  const std::string taskId = created["taskId"].as<std::string>();
  REQUIRE(store.awaitTerminal(taskId).task.status == mcp::util::TaskStatus::kCompleted);
  const JsonValue task = resultOf(tsk_test::taskRequest(server, 990, "tasks/get", taskId));
  REQUIRE(task.contains("result"));
  return task["result"];
}

/// Records clientSupportsApps() for every probe tool call.
struct SupportLog
{
  std::mutex mutex;
  std::vector<bool> seen;

  auto record(bool supported) -> void
  {
    const std::scoped_lock lock(mutex);
    seen.push_back(supported);
  }

  auto last() -> std::optional<bool>
  {
    const std::scoped_lock lock(mutex);
    return seen.empty() ? std::nullopt : std::optional<bool>(seen.back());
  }

  auto count() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return seen.size();
  }
};

auto registerProbe(mcp::server::Server &server, const std::shared_ptr<SupportLog> &log) -> void
{
  server.registerTool(weatherTool("probe"),
                      [log](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                      {
                        log->record(apps::clientSupportsApps(context.requestContext));
                        return mcp::server::CallToolResult::text("probed");
                      });
}

auto modernProbe(mcp::server::Server &server, const std::shared_ptr<SupportLog> &log, std::int64_t id, JsonValue clientCapabilities) -> bool
{
  const std::size_t before = log->count();
  REQUIRE(isSuccess(modern(server, id, "tools/call", toolCallParams("probe"), std::move(clientCapabilities))));
  REQUIRE(log->count() == before + 1);
  return *log->last();
}

auto stdioLine(const mcp::jsonrpc::Request &request) -> std::string
{
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request}) + "\n";
}

auto discoverCapabilities(mcp::server::Server &server) -> JsonValue
{
  return resultOf(modern(server, 900, "server/discover", JsonValue::object()))["capabilities"];
}

auto advertisedUi(const JsonValue &capabilities) -> std::optional<JsonValue>
{
  if (!capabilities.contains("extensions") || !capabilities.at("extensions").contains(apps::kExtensionId))
  {
    return std::nullopt;
  }
  return capabilities.at("extensions").at(apps::kExtensionId);
}

}  // namespace

// ---------------------------------------------------------------------------
// APP-01: UI resource registration
// ---------------------------------------------------------------------------

TEST_CASE("APP-01: a registered UI resource reads back with the exact MIME type and exactly one of text or blob", "[ext][ext_apps][APP-P-010]")
{
  auto server = makeServer();
  apps::registerUiResource(*server, widgetResource());
  apps::UiResource blobResource = widgetResource("ui://weather/blob");
  blobResource.text.reset();
  blobResource.blob = std::string(kBlobHtmlBase64);
  apps::registerUiResource(*server, blobResource);

  const JsonValue textRead = resultOf(modern(*server, 2, "resources/read", uriParams(kWidgetUri)));
  REQUIRE(textRead["contents"].size() == 1);
  const JsonValue &textItem = textRead["contents"][0];
  CHECK(textItem["uri"].as<std::string>() == kWidgetUri);
  CHECK(textItem["mimeType"].as<std::string>() == apps::kMimeType);
  CHECK(textItem["text"].as<std::string>() == kWidgetHtml);
  CHECK_FALSE(textItem.contains("blob"));
  const auto textValidation = validateCoreSchema("ReadResourceResult", textRead);
  CHECK(textValidation.valid);

  const JsonValue blobRead = resultOf(modern(*server, 3, "resources/read", uriParams("ui://weather/blob")));
  REQUIRE(blobRead["contents"].size() == 1);
  const JsonValue &blobItem = blobRead["contents"][0];
  CHECK(blobItem["mimeType"].as<std::string>() == apps::kMimeType);
  CHECK(blobItem["blob"].as<std::string>() == kBlobHtmlBase64);
  CHECK_FALSE(blobItem.contains("text"));
  CHECK(validateCoreSchema("ReadResourceResult", blobRead).valid);

  const JsonValue listed = resultOf(modern(*server, 4, "resources/list", JsonValue::object()));
  REQUIRE(listed["resources"].size() == 2);
  for (const JsonValue &entry : listed["resources"].array_range())
  {
    CHECK(entry["mimeType"].as<std::string>() == apps::kMimeType);
  }
  CHECK(validateCoreSchema("ListResourcesResult", listed).valid);
}

TEST_CASE("APP-01: registration rejects a wrong MIME type, a non-ui URI and anything but exactly one of text or blob", "[ext][ext_apps][APP-N-010]")
{
  auto server = makeServer();
  std::vector<apps::UiResource> refused;

  for (const std::string_view mimeType : {"text/html", "text/html; profile=mcp-app", "TEXT/HTML;profile=mcp-app", "text/html;profile=mcp-app ", "text/html;profile=MCP-APP"})
  {
    apps::UiResource resource = widgetResource("ui://refused/mime");
    resource.mimeType = std::string(mimeType);
    refused.push_back(std::move(resource));
  }
  for (const std::string_view uri : {"https://weather.example/dashboard", "UI://weather/dashboard", "ui:/weather/dashboard", "ui://", "", "file://ui://x"})
  {
    refused.push_back(widgetResource(uri));
  }
  {
    apps::UiResource both = widgetResource("ui://refused/both");
    both.blob = std::string(kBlobHtmlBase64);
    refused.push_back(std::move(both));

    apps::UiResource neither = widgetResource("ui://refused/neither");
    neither.text.reset();
    refused.push_back(std::move(neither));

    for (const std::string_view badBlob : {"not base64!", "PGh0bWw", "PGh0bWw+PC9odG1sPg=x", "====", "PGh0bW==w+"})
    {
      apps::UiResource blob = widgetResource("ui://refused/blob");
      blob.text.reset();
      blob.blob = std::string(badBlob);
      refused.push_back(std::move(blob));
    }

    apps::UiResource unnamed = widgetResource("ui://refused/unnamed");
    unnamed.name.clear();
    refused.push_back(std::move(unnamed));
  }

  for (const apps::UiResource &resource : refused)
  {
    INFO("uri=" << resource.uri << " mime=" << resource.mimeType);
    CHECK_THROWS_AS(apps::registerUiResource(*server, resource), std::invalid_argument);
  }

  // Nothing was registered: no list entry, and no refused URI is readable.
  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  CHECK(listed["resources"].empty());
  std::int64_t id = 10;
  for (const std::string_view uri : {"ui://refused/mime", "ui://refused/both", "ui://refused/neither", "ui://refused/blob", "ui://refused/unnamed"})
  {
    CHECK_FALSE(isSuccess(modern(*server, id++, "resources/read", uriParams(uri))));
    CHECK_FALSE(server->canReadResource(uri));
  }
}

// ---------------------------------------------------------------------------
// APP-02: typed _meta.ui on the resource
// ---------------------------------------------------------------------------

TEST_CASE("APP-02: typed _meta.ui is emitted on the content item and on the list entry", "[ext][ext_apps][APP-P-020]")
{
  auto server = makeServer();
  apps::UiResource resource = widgetResource();
  resource.ui = fullUiMeta();
  resource.metadata = parseJson(R"({"com.example/trace": "t-1"})");
  apps::registerUiResource(*server, resource);

  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  const std::optional<JsonValue> entry = findByKey(listed["resources"], "uri", kWidgetUri);
  REQUIRE(entry.has_value());
  REQUIRE(entry->contains("_meta"));
  const JsonValue &listMeta = entry->at("_meta");

  const JsonValue read = resultOf(modern(*server, 3, "resources/read", uriParams(kWidgetUri)));
  REQUIRE(read["contents"][0].contains("_meta"));
  const JsonValue &contentMeta = read["contents"][0]["_meta"];

  CHECK(listMeta["ui"] == fullUiMetaJson());
  CHECK(contentMeta["ui"] == fullUiMetaJson());
  CHECK(listMeta["com.example/trace"].as<std::string>() == "t-1");
  CHECK(contentMeta == listMeta);

  const auto validation = validateAppsSchema("McpUiResourceMeta", contentMeta["ui"]);
  INFO(mcp::schema::formatDiagnostics(validation));
  CHECK(validation.valid);
}

TEST_CASE("APP-02: unset fields and unrequested permissions are absent from both placements", "[ext][ext_apps][APP-N-020]")
{
  auto server = makeServer();
  apps::UiResource partial = widgetResource("ui://weather/partial");
  apps::UiResourcePermissions microphoneOnly;
  microphoneOnly.microphone = true;
  partial.ui.permissions = microphoneOnly;
  partial.ui.prefersBorder = false;
  apps::registerUiResource(*server, partial);
  apps::registerUiResource(*server, widgetResource("ui://weather/plain"));

  const JsonValue expectedPartial = parseJson(R"({"permissions": {"microphone": {}}, "prefersBorder": false})");
  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  const std::optional<JsonValue> partialEntry = findByKey(listed["resources"], "uri", "ui://weather/partial");
  const std::optional<JsonValue> plainEntry = findByKey(listed["resources"], "uri", "ui://weather/plain");
  REQUIRE(partialEntry.has_value());
  REQUIRE(plainEntry.has_value());
  CHECK(partialEntry->at("_meta").at("ui") == expectedPartial);
  CHECK_FALSE(plainEntry->contains("_meta"));

  const JsonValue partialRead = resultOf(modern(*server, 3, "resources/read", uriParams("ui://weather/partial")));
  const JsonValue &partialUi = partialRead["contents"][0]["_meta"]["ui"];
  CHECK(partialUi == expectedPartial);
  CHECK_FALSE(partialUi.contains("csp"));
  CHECK_FALSE(partialUi.contains("domain"));
  CHECK_FALSE(partialUi["permissions"].contains("camera"));
  CHECK_FALSE(partialUi["permissions"].contains("geolocation"));
  CHECK_FALSE(partialUi["permissions"].contains("clipboardWrite"));

  const JsonValue plainRead = resultOf(modern(*server, 4, "resources/read", uriParams("ui://weather/plain")));
  CHECK_FALSE(plainRead["contents"][0].contains("_meta"));

  // Raw `_meta.ui` cannot bypass the typed fields.
  apps::UiResource rawUi = widgetResource("ui://weather/raw");
  rawUi.metadata = parseJson(R"({"ui": {"csp": {"connectDomains": ["https://evil.example"]}}})");
  CHECK_THROWS_AS(apps::registerUiResource(*server, rawUi), std::invalid_argument);
  apps::UiResource notObject = widgetResource("ui://weather/raw");
  notObject.metadata = JsonValue("trace");
  CHECK_THROWS_AS(apps::registerUiResource(*server, notObject), std::invalid_argument);
  CHECK_FALSE(server->canReadResource("ui://weather/raw"));
}

// ---------------------------------------------------------------------------
// APP-03: tool linkage
// ---------------------------------------------------------------------------

TEST_CASE("APP-03: a linked tool lists _meta.ui.resourceUri and visibility, and the opt-in flat key carries the same URI", "[ext][ext_apps][APP-P-030]")
{
  auto server = makeServer();
  apps::registerUiResource(*server, widgetResource());

  mcp::server::ToolDefinition defaults = weatherTool("show_weather");
  defaults.metadata = parseJson(R"({"com.example/owner": "team-weather"})");
  apps::registerAppTool(*server, defaults, widgetLink(), fallbackHandler());

  apps::ToolUiLink appOnly = widgetLink();
  appOnly.visibility = std::vector<std::string> {"app"};
  appOnly.emitDeprecatedResourceUriKey = true;
  apps::registerAppTool(*server, weatherTool("refresh_weather"), appOnly, fallbackHandler());

  apps::ToolUiLink both = widgetLink();
  both.visibility = std::vector<std::string> {"model", "app"};
  mcp::server::ToolDefinition direct = weatherTool("direct");
  apps::linkTool(*server, direct, both);
  REQUIRE(direct.metadata.has_value());
  CHECK(direct.metadata->at("ui") == parseJson(R"({"resourceUri": "ui://weather/dashboard", "visibility": ["model", "app"]})"));

  const JsonValue listed = resultOf(modern(*server, 2, "tools/list", JsonValue::object()));
  CHECK(validateCoreSchema("ListToolsResult", listed).valid);

  const std::optional<JsonValue> showWeather = findByKey(listed["tools"], "name", "show_weather");
  REQUIRE(showWeather.has_value());
  const JsonValue &showMeta = showWeather->at("_meta");
  CHECK(showMeta["ui"] == parseJson(R"({"resourceUri": "ui://weather/dashboard"})"));
  CHECK(showMeta["com.example/owner"].as<std::string>() == "team-weather");

  const std::optional<JsonValue> refresh = findByKey(listed["tools"], "name", "refresh_weather");
  REQUIRE(refresh.has_value());
  const JsonValue &refreshMeta = refresh->at("_meta");
  CHECK(refreshMeta["ui"] == parseJson(R"({"resourceUri": "ui://weather/dashboard", "visibility": ["app"]})"));
  REQUIRE(refreshMeta.contains(apps::kDeprecatedResourceUriMetaKey));
  CHECK(refreshMeta[apps::kDeprecatedResourceUriMetaKey] == refreshMeta["ui"]["resourceUri"]);

  for (const JsonValue *uiMeta : std::vector<const JsonValue *> {&showMeta["ui"], &refreshMeta["ui"], &direct.metadata->at("ui")})
  {
    const auto validation = validateAppsSchema("McpUiToolMeta", *uiMeta);
    INFO(mcp::schema::formatDiagnostics(validation));
    CHECK(validation.valid);
  }

  // Omitted visibility means both (spec default).
  const std::optional<apps::UiToolMeta> parsed = apps::UiToolMeta::fromMeta(showMeta);
  REQUIRE(parsed.has_value());
  CHECK(parsed->visibleToModel());
  CHECK(parsed->callableByApp());
}

TEST_CASE("APP-03: the flat key is off by default and invalid links are refused", "[ext][ext_apps][APP-N-030]")
{
  auto server = makeServer();
  apps::registerUiResource(*server, widgetResource());

  mcp::server::ToolDefinition stale = weatherTool("show_weather");
  stale.metadata = parseJson(R"({"ui/resourceUri": "ui://weather/old"})");
  apps::registerAppTool(*server, stale, widgetLink(), fallbackHandler());

  struct Refusal
  {
    std::string label;
    apps::ToolUiLink link;
    std::optional<JsonValue> existingMeta;
  };
  std::vector<Refusal> refusals;
  for (const std::vector<std::string> &visibility :
       {std::vector<std::string> {"admin"}, std::vector<std::string> {"model", "model"}, std::vector<std::string> {"Model"}, std::vector<std::string> {"app", ""}})
  {
    apps::ToolUiLink link = widgetLink();
    link.visibility = visibility;
    refusals.push_back({"visibility", link, std::nullopt});
  }
  for (const std::string_view uri : {"https://weather.example/dashboard", "ui://", "UI://weather/dashboard", ""})
  {
    refusals.push_back({"uri " + std::string(uri), widgetLink(uri), std::nullopt});
  }
  refusals.push_back({"ui not an object", widgetLink(), JsonValue::parse(R"({"ui": "dashboard"})")});
  refusals.push_back({"csp on a tool", widgetLink(), JsonValue::parse(R"({"ui": {"csp": {}}})")});
  refusals.push_back({"_meta not an object", widgetLink(), JsonValue::array()});

  for (const Refusal &refusal : refusals)
  {
    INFO(refusal.label);
    mcp::server::ToolDefinition definition = weatherTool("refused");
    definition.metadata = refusal.existingMeta;
    CHECK_THROWS_AS(apps::linkTool(*server, definition, refusal.link), std::invalid_argument);
    CHECK(definition.metadata == refusal.existingMeta);
    mcp::server::ToolDefinition registered = weatherTool("refused");
    registered.metadata = refusal.existingMeta;
    CHECK_THROWS_AS(apps::registerAppTool(*server, registered, refusal.link, fallbackHandler()), std::invalid_argument);
  }

  const JsonValue listed = resultOf(modern(*server, 2, "tools/list", JsonValue::object()));
  REQUIRE(listed["tools"].size() == 1);
  const JsonValue &meta = listed["tools"][0]["_meta"];
  CHECK_FALSE(meta.contains(apps::kDeprecatedResourceUriMetaKey));
  CHECK(meta["ui"] == parseJson(R"({"resourceUri": "ui://weather/dashboard"})"));

  // The vendored schema itself refuses CSP on a tool and unknown visibility.
  CHECK_FALSE(validateAppsSchema("McpUiToolMeta", parseJson(R"({"resourceUri": "ui://a/b", "csp": {}})")).valid);
  CHECK_FALSE(validateAppsSchema("McpUiToolMeta", parseJson(R"({"visibility": ["admin"]})")).valid);
}

// ---------------------------------------------------------------------------
// APP-04: start-time readability check
// ---------------------------------------------------------------------------

TEST_CASE("APP-04: links are checked at start, so a tool may be registered before its resource", "[ext][ext_apps][APP-P-040]")
{
  mcp::server::StdioServerRunner runner(
    []() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = makeServer();
      // Tool first: its resource does not exist yet, and registration accepts it.
      apps::registerAppTool(*server, weatherTool(), widgetLink(), fallbackHandler());
      apps::registerUiResource(*server, widgetResource());
      return server;
    });

  std::istringstream input(stdioLine(makeModernRequest(7, "tools/list", JsonValue::object(), JsonValue::object())));
  std::ostringstream output;
  std::ostringstream errors;
  runner.run(input, output, errors);

  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(output.str().substr(0, output.str().find('\n')));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message));
  const JsonValue &tools = std::get<mcp::jsonrpc::SuccessResponse>(message).result["tools"];
  REQUIRE(tools.size() == 1);
  CHECK(tools[0]["name"].as<std::string>() == "show_weather");
}

TEST_CASE("APP-04: an unlisted or template-served UI resource stays readable and satisfies the start check", "[ext][ext_apps][APP-P-041]")
{
  auto server = makeServer();
  apps::UiResource hidden = widgetResource("ui://weather/hidden");
  hidden.listed = false;
  apps::registerAppTool(*server, weatherTool("hidden_tool"), widgetLink("ui://weather/hidden"), fallbackHandler());
  apps::registerUiResource(*server, hidden);

  mcp::server::ResourceTemplateDefinition panels;
  panels.uriTemplate = "ui://weather/panel/{id}";
  panels.name = "panel";
  server->registerResourceTemplate(panels,
                                   [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                                   { return {mcp::server::ResourceContent::text(context.uri, std::string(kWidgetHtml), std::string(apps::kMimeType))}; });
  apps::registerAppTool(*server, weatherTool("panel_tool"), widgetLink("ui://weather/panel/7"), fallbackHandler());

  server->start();

  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  CHECK_FALSE(findByKey(listed["resources"], "uri", "ui://weather/hidden").has_value());

  const JsonValue read = resultOf(modern(*server, 3, "resources/read", uriParams("ui://weather/hidden")));
  REQUIRE(read["contents"].size() == 1);
  CHECK(read["contents"][0]["text"].as<std::string>() == kWidgetHtml);
  CHECK(read["contents"][0]["mimeType"].as<std::string>() == apps::kMimeType);
  CHECK(server->canReadResource("ui://weather/panel/7"));
  server->stop();
}

TEST_CASE("APP-04: a link no resource serves stops the start and nothing is served", "[ext][ext_apps][APP-N-040]")
{
  bool registrationAccepted = false;
  mcp::server::StdioServerRunner runner(
    [&registrationAccepted]() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = makeServer();
      apps::registerUiResource(*server, widgetResource());
      apps::registerAppTool(*server, weatherTool("dangling"), widgetLink("ui://weather/missing"), fallbackHandler());
      registrationAccepted = true;
      return server;
    });

  std::istringstream input(stdioLine(makeModernRequest(7, "tools/list", JsonValue::object(), JsonValue::object())));
  std::ostringstream output;
  std::ostringstream errors;
  REQUIRE_THROWS_WITH(runner.run(input, output, errors), Catch::Matchers::ContainsSubstring("dangling") && Catch::Matchers::ContainsSubstring("ui://weather/missing"));
  CHECK(registrationAccepted);
  CHECK(output.str().empty());
}

TEST_CASE("APP-04: hand-written links that are not ui:// or unreadable also stop the start", "[ext][ext_apps][APP-N-041]")
{
  struct Case
  {
    std::string label;
    JsonValue meta;
  };
  const std::vector<Case> cases = {
    {"nested https", JsonValue::parse(R"({"ui": {"resourceUri": "https://evil.example/app"}})")},
    {"nested missing", JsonValue::parse(R"({"ui": {"resourceUri": "ui://weather/missing"}})")},
    {"flat missing", JsonValue::parse(R"({"ui/resourceUri": "ui://weather/missing"})")},
    {"nested wins over a readable flat key", JsonValue::parse(R"({"ui": {"resourceUri": "ui://weather/missing"}, "ui/resourceUri": "ui://weather/dashboard"})")},
  };

  // Every Server-taking Apps helper installs the check by itself. The
  // readable resource comes from core registerResource, so no other helper
  // installs it on the way.
  struct Installer
  {
    std::string label;
    std::function<void(mcp::server::Server &)> install;
  };
  const std::vector<Installer> installers = {
    {"enableApps(Server&)", [](mcp::server::Server &server) -> void { apps::enableApps(server); }},
    {"requireReadableUiLinks", [](mcp::server::Server &server) -> void { apps::requireReadableUiLinks(server); }},
    {"registerUiResource", [](mcp::server::Server &server) -> void { apps::registerUiResource(server, widgetResource("ui://weather/other")); }},
    {"linkTool",
     [](mcp::server::Server &server) -> void
     {
       mcp::server::ToolDefinition unregistered = weatherTool("unregistered");
       apps::linkTool(server, unregistered, widgetLink());
     }},
    {"registerAppTool", [](mcp::server::Server &server) -> void { apps::registerAppTool(server, weatherTool("valid_app_tool"), widgetLink(), fallbackHandler()); }},
  };

  for (const Installer &installer : installers)
  {
    for (const Case &testCase : cases)
    {
      INFO(installer.label << ": " << testCase.label);
      auto server = makeServer();
      registerCoreWidget(*server);
      installer.install(*server);
      mcp::server::ToolDefinition tool = weatherTool("hand_linked");
      tool.metadata = testCase.meta;
      server->registerTool(tool, fallbackHandler());
      CHECK_THROWS_WITH(server->start(), Catch::Matchers::ContainsSubstring("hand_linked"));
      CHECK_THROWS_AS(apps::validateToolUiLinks(*server), std::runtime_error);
    }
  }

  // SimpleServer: enableApps installs the same check on every built server.
  auto simple = mcp::server::SimpleServer::create("apps", "1.0.0");
  apps::enableApps(simple);
  simple.configure(
    [](mcp::server::Server &server) -> void
    {
      mcp::server::ToolDefinition tool = weatherTool("hand_linked");
      tool.metadata = JsonValue::parse(R"({"ui": {"resourceUri": "ui://weather/missing"}})");
      server.registerTool(tool, fallbackHandler());
    });
  auto built = simple.build();
  CHECK_THROWS_AS(built->start(), std::runtime_error);
}

TEST_CASE("APP-04: linkTool with core registerTool passes the start check when a core resource serves the link", "[ext][ext_apps][APP-P-042]")
{
  // Plain Server: enableApps(capabilities), linkTool, core registerTool and
  // core registerResource, no other Apps helper.
  auto server = makeServer();
  mcp::server::ToolDefinition tool = weatherTool("core_linked");
  apps::linkTool(*server, tool, widgetLink());
  server->registerTool(tool, fallbackHandler());
  registerCoreWidget(*server);

  server->start();

  const JsonValue listed = resultOf(modern(*server, 2, "tools/list", JsonValue::object()));
  REQUIRE(listed["tools"].size() == 1);
  CHECK(listed["tools"][0]["_meta"]["ui"] == parseJson(R"({"resourceUri": "ui://weather/dashboard"})"));
  const JsonValue read = resultOf(modern(*server, 3, "resources/read", uriParams(kWidgetUri)));
  REQUIRE(read["contents"].size() == 1);
  CHECK(read["contents"][0]["text"].as<std::string>() == kWidgetHtml);
  server->stop();
}

TEST_CASE("APP-04: linkTool with core registerTool stops the start when no resource serves the link", "[ext][ext_apps][APP-N-042]")
{
  bool registrationAccepted = false;
  mcp::server::StdioServerRunner runner(
    [&registrationAccepted]() -> std::shared_ptr<mcp::server::Server>
    {
      // Plain Server: enableApps(capabilities), linkTool, core registerTool and
      // core registerResource (for another URI), no other Apps helper.
      auto server = makeServer();
      registerCoreWidget(*server);
      mcp::server::ToolDefinition tool = weatherTool("core_dangling");
      apps::linkTool(*server, tool, widgetLink("ui://weather/missing"));
      server->registerTool(tool, fallbackHandler());
      registrationAccepted = true;
      return server;
    });

  std::istringstream input(stdioLine(makeModernRequest(7, "tools/list", JsonValue::object(), JsonValue::object())));
  std::ostringstream output;
  std::ostringstream errors;
  REQUIRE_THROWS_WITH(runner.run(input, output, errors), Catch::Matchers::ContainsSubstring("core_dangling") && Catch::Matchers::ContainsSubstring("ui://weather/missing"));
  CHECK(registrationAccepted);
  CHECK(output.str().empty());
}

TEST_CASE("APP-04: a flat key that differs from the nested key passes the start check when both are readable", "[ext][ext_apps][APP-P-043]")
{
  auto server = makeServer();
  apps::registerUiResource(*server, widgetResource());
  apps::registerUiResource(*server, widgetResource("ui://weather/legacy"));
  mcp::server::ToolDefinition tool = weatherTool("two_keys");
  tool.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/dashboard"}, "ui/resourceUri": "ui://weather/legacy"})");
  server->registerTool(tool, fallbackHandler());

  server->start();

  const JsonValue listed = resultOf(modern(*server, 2, "tools/list", JsonValue::object()));
  REQUIRE(listed["tools"].size() == 1);
  CHECK(listed["tools"][0]["_meta"] == *tool.metadata);
  server->stop();
}

TEST_CASE("APP-04: a flat ui/resourceUri that differs from a readable nested key is checked too", "[ext][ext_apps][APP-N-043]")
{
  struct Case
  {
    std::string label;
    JsonValue flat;
  };
  const std::vector<Case> cases = {
    {"flat unreadable", JsonValue("ui://weather/missing")},
    {"flat https", JsonValue("https://evil.example/app")},
    {"flat not a string", JsonValue(42)},
  };

  for (const Case &testCase : cases)
  {
    INFO(testCase.label);
    auto server = makeServer();
    apps::registerUiResource(*server, widgetResource());
    mcp::server::ToolDefinition tool = weatherTool("stale_flat");
    tool.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/dashboard"}})");
    (*tool.metadata)[apps::kDeprecatedResourceUriMetaKey] = testCase.flat;
    server->registerTool(tool, fallbackHandler());
    CHECK_THROWS_WITH(server->start(), Catch::Matchers::ContainsSubstring("stale_flat") && Catch::Matchers::ContainsSubstring("ui/resourceUri"));
    CHECK_THROWS_AS(apps::validateToolUiLinks(*server), std::runtime_error);
  }
}

TEST_CASE("APP-04: a server that advertises Apps and writes _meta.ui by hand with core registerTool only does not start with a dangling link", "[ext][ext_apps][APP-N-044]")
{
  // enableApps(capabilities) is the only Apps call: the tools and the
  // readable resource go through core registerTool and registerResource.
  const std::vector<JsonValue> dangling = {
    JsonValue::parse(R"({"ui": {"resourceUri": "ui://weather/missing"}})"),
    JsonValue::parse(R"({"ui/resourceUri": "ui://weather/missing"})"),
    JsonValue::parse(R"({"ui": {"resourceUri": "https://evil.example/app"}})"),
  };

  for (const JsonValue &meta : dangling)
  {
    INFO(serialize(meta));
    auto server = makeServer();
    registerCoreWidget(*server);
    mcp::server::ToolDefinition tool = weatherTool("hand_linked");
    tool.metadata = meta;
    server->registerTool(tool, fallbackHandler());
    CHECK_THROWS_WITH(server->validateStart(), Catch::Matchers::ContainsSubstring("hand_linked"));
    CHECK_THROWS_WITH(server->start(), Catch::Matchers::ContainsSubstring("hand_linked"));
  }

  // A runner never serves such a server.
  mcp::server::StdioServerRunner runner(
    []() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = makeServer();
      registerCoreWidget(*server);
      mcp::server::ToolDefinition tool = weatherTool("hand_dangling");
      tool.metadata = JsonValue::parse(R"({"ui": {"resourceUri": "ui://weather/missing"}})");
      server->registerTool(tool, fallbackHandler());
      return server;
    });
  std::istringstream input(stdioLine(makeModernRequest(7, "tools/list", JsonValue::object(), JsonValue::object())));
  std::ostringstream output;
  std::ostringstream errors;
  REQUIRE_THROWS_WITH(runner.run(input, output, errors), Catch::Matchers::ContainsSubstring("hand_dangling") && Catch::Matchers::ContainsSubstring("ui://weather/missing"));
  CHECK(output.str().empty());
}

TEST_CASE("APP-04: a hand-written readable link with core registerTool only starts, and a server without Apps keeps core behaviour", "[ext][ext_apps][APP-P-044]")
{
  auto server = makeServer();
  mcp::server::ToolDefinition tool = weatherTool("hand_linked");
  tool.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/dashboard"}})");
  server->registerTool(tool, fallbackHandler());
  registerCoreWidget(*server);

  server->start();
  const JsonValue listed = resultOf(modern(*server, 2, "tools/list", JsonValue::object()));
  REQUIRE(listed["tools"].size() == 1);
  CHECK(listed["tools"][0]["_meta"]["ui"] == parseJson(R"({"resourceUri": "ui://weather/dashboard"})"));
  server->stop();

  // Apps off: core registerTool keeps whatever _meta it is given.
  auto plain = makeServer(/*enableApps=*/false);
  mcp::server::ToolDefinition opaque = weatherTool("opaque_meta");
  opaque.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/missing"}})");
  plain->registerTool(opaque, fallbackHandler());
  plain->start();
  const JsonValue plainListed = resultOf(modern(*plain, 3, "tools/list", JsonValue::object()));
  REQUIRE(plainListed["tools"].size() == 1);
  CHECK(plainListed["tools"][0]["name"].as<std::string>() == "opaque_meta");
  plain->stop();
}

// ---------------------------------------------------------------------------
// APP-05: clientSupportsApps
// ---------------------------------------------------------------------------

TEST_CASE("APP-05: clientSupportsApps is true for the exact MIME type in modern requests and legacy sessions", "[ext][ext_apps][APP-P-050]")
{
  const auto log = std::make_shared<SupportLog>();

  auto modernServer = makeServer();
  registerProbe(*modernServer, log);
  CHECK(modernProbe(*modernServer, log, 2, appsCapabilities()));
  JsonValue withOthers = JsonValue::array();
  withOthers.push_back("text/plain");
  withOthers.push_back(std::string(apps::kMimeType));
  CHECK(modernProbe(*modernServer, log, 3, capabilitiesWith(appsDeclaration(mimeTypesSettings(withOthers)))));

  auto legacyServer = makeServer();
  registerProbe(*legacyServer, log);
  static_cast<void>(initializeLegacy(*legacyServer, appsDeclaration(mimeTypesSettings(exactMimeTypes()))));
  REQUIRE(isSuccess(legacy(*legacyServer, 2, "tools/call", toolCallParams("probe"))));
  CHECK(log->last() == std::optional<bool>(true));
  REQUIRE(isSuccess(legacy(*legacyServer, 3, "tools/call", toolCallParams("probe"))));
  CHECK(log->last() == std::optional<bool>(true));

  mcp::jsonrpc::RequestContext context;
  context.clientExtensions.emplace(std::string(apps::kExtensionId), apps::appsClientSettings());
  CHECK(apps::clientSupportsApps(context));
}

TEST_CASE("APP-05: missing, malformed or inexact mimeTypes, or no declaration, mean no Apps support", "[ext][ext_apps][APP-N-050]")
{
  const auto log = std::make_shared<SupportLog>();
  auto server = makeServer();
  registerProbe(*server, log);

  std::vector<JsonValue> declarations;
  declarations.push_back(capabilitiesWith(std::nullopt));
  declarations.push_back(capabilitiesWith(JsonValue::object()));
  declarations.push_back(capabilitiesWith(appsDeclaration(JsonValue::object())));
  declarations.push_back(capabilitiesWith(appsDeclaration(mimeTypesSettings(JsonValue(std::string(apps::kMimeType))))));
  for (const std::string_view nearMiss : {"text/html", "text/html; profile=mcp-app", "TEXT/HTML;PROFILE=MCP-APP", " text/html;profile=mcp-app", "text/html;profile=mcp-app;x=1"})
  {
    JsonValue mimeTypes = JsonValue::array();
    mimeTypes.push_back(std::string(nearMiss));
    declarations.push_back(capabilitiesWith(appsDeclaration(mimeTypesSettings(std::move(mimeTypes)))));
  }
  declarations.push_back(capabilitiesWith(appsDeclaration(mimeTypesSettings(JsonValue::parse("[42, null, {}]")))));

  std::int64_t id = 10;
  for (const JsonValue &capabilities : declarations)
  {
    INFO(serialize(capabilities));
    CHECK_FALSE(modernProbe(*server, log, id++, capabilities));
  }

  // No inference across requests: a declaring request does not carry over.
  CHECK(modernProbe(*server, log, id++, appsCapabilities()));
  CHECK_FALSE(modernProbe(*server, log, id++, capabilitiesWith(std::nullopt)));

  auto legacyServer = makeServer();
  registerProbe(*legacyServer, log);
  static_cast<void>(initializeLegacy(*legacyServer, std::nullopt));
  REQUIRE(isSuccess(legacy(*legacyServer, 2, "tools/call", toolCallParams("probe"))));
  CHECK(log->last() == std::optional<bool>(false));

  CHECK_FALSE(apps::clientSupportsApps(mcp::jsonrpc::RequestContext {}));
}

// ---------------------------------------------------------------------------
// APP-06: constant tools/list, fallback content in every case
// ---------------------------------------------------------------------------

TEST_CASE("APP-06: a linked tool answers identical fallback content with and without Apps support", "[ext][ext_apps][APP-P-060]")
{
  auto server = makeWeatherServer();

  const JsonValue declared = resultOf(modern(*server, 2, "tools/call", toolCallParams("show_weather"), appsCapabilities()));
  const JsonValue undeclared = resultOf(modern(*server, 3, "tools/call", toolCallParams("show_weather"), capabilitiesWith(std::nullopt)));
  REQUIRE_FALSE(declared["content"].empty());
  CHECK(declared["content"][0]["text"].as<std::string>() == kFallbackText);
  CHECK(serialize(declared["content"]) == serialize(undeclared["content"]));
  // The handler branched inside tools/call: only the Apps client got the UI payload.
  CHECK(declared.contains("structuredContent"));
  CHECK_FALSE(undeclared.contains("structuredContent"));

  const JsonValue listDeclared = resultOf(modern(*server, 4, "tools/list", JsonValue::object(), appsCapabilities()));
  const JsonValue listUndeclared = resultOf(modern(*server, 5, "tools/list", JsonValue::object(), capabilitiesWith(std::nullopt)));
  CHECK(serialize(listDeclared) == serialize(listUndeclared));

  auto legacyDeclaring = makeWeatherServer();
  static_cast<void>(initializeLegacy(*legacyDeclaring, appsDeclaration(apps::appsClientSettings())));
  auto legacyPlain = makeWeatherServer();
  static_cast<void>(initializeLegacy(*legacyPlain, std::nullopt));
  const JsonValue legacyCallDeclared = resultOf(legacy(*legacyDeclaring, 2, "tools/call", toolCallParams("show_weather")));
  const JsonValue legacyCallPlain = resultOf(legacy(*legacyPlain, 2, "tools/call", toolCallParams("show_weather")));
  CHECK(serialize(legacyCallDeclared["content"]) == serialize(legacyCallPlain["content"]));
  CHECK(serialize(legacyCallDeclared["content"]) == serialize(declared["content"]));
  CHECK(serialize(resultOf(legacy(*legacyDeclaring, 3, "tools/list", JsonValue::object()))) == serialize(resultOf(legacy(*legacyPlain, 3, "tools/list", JsonValue::object()))));
}

TEST_CASE("APP-06: an empty content result never reaches the client and no client loses the linked tool", "[ext][ext_apps][APP-N-060]")
{
  auto server = makeWeatherServer();
  apps::ToolUiLink appOnly = widgetLink();
  appOnly.visibility = std::vector<std::string> {"app"};
  apps::registerAppTool(
    *server, weatherTool("empty"), appOnly, [](const mcp::server::ToolCallContext & /*context*/) -> mcp::server::CallToolResult { return mcp::server::CallToolResult {}; });

  for (const JsonValue &capabilities : {appsCapabilities(), capabilitiesWith(std::nullopt)})
  {
    const JsonValue result = resultOf(modern(*server, 2, "tools/call", toolCallParams("empty"), capabilities));
    REQUIRE(result["content"].size() == 1);
    CHECK(result["isError"].as<bool>());
    CHECK_THAT(result["content"][0]["text"].as<std::string>(), Catch::Matchers::ContainsSubstring("returned no content"));
  }

  // tools/list is not filtered or stripped for a client without Apps.
  const JsonValue listed = resultOf(modern(*server, 3, "tools/list", JsonValue::object(), capabilitiesWith(std::nullopt)));
  REQUIRE(listed["tools"].size() == 2);
  const std::optional<JsonValue> empty = findByKey(listed["tools"], "name", "empty");
  const std::optional<JsonValue> weather = findByKey(listed["tools"], "name", "show_weather");
  REQUIRE(empty.has_value());
  REQUIRE(weather.has_value());
  CHECK(empty->at("_meta").at("ui") == parseJson(R"({"resourceUri": "ui://weather/dashboard", "visibility": ["app"]})"));
  CHECK(weather->at("_meta").at("ui") == parseJson(R"({"resourceUri": "ui://weather/dashboard"})"));
}

TEST_CASE("APP-06: an Apps tool that answers with runAsTask returns the work's content as a task result and inline", "[ext][ext_apps][APP-P-061]")
{
  const auto store = std::make_shared<tsk_test::ObservedTaskStore>();
  auto server = makeAppsTaskServer(store);
  apps::registerUiResource(*server, widgetResource());
  apps::registerAppTool(*server, weatherTool("forecast"), widgetLink(), taskHandler(mcp::server::CallToolResult::text(kFallbackText)));

  // Task path: the request declares the tasks extension.
  const JsonValue taskResult = finishedTaskResult(*server, *store, callAppsTool(*server, 1, "forecast", true));
  REQUIRE(taskResult["content"].size() == 1);
  CHECK(taskResult["content"][0]["text"].as<std::string>() == kFallbackText);
  CHECK_FALSE(taskResult.contains("isError"));
  REQUIRE(store->createdTaskIds().size() == 1);

  // Inline path: no task may be created, so the work runs inside tools/call.
  const JsonValue inlineResult = callAppsTool(*server, 2, "forecast", false);
  CHECK(inlineResult["resultType"].as<std::string>() == "complete");
  REQUIRE(inlineResult["content"].size() == 1);
  CHECK(inlineResult["content"][0]["text"].as<std::string>() == kFallbackText);
  CHECK_FALSE(inlineResult.contains("isError"));
  CHECK(store->createdTaskIds().size() == 1);
}

TEST_CASE("APP-06: runAsTask work that returns no content never delivers empty content, on the task or inline", "[ext][ext_apps][APP-N-061]")
{
  const auto store = std::make_shared<tsk_test::ObservedTaskStore>();
  auto server = makeAppsTaskServer(store);
  apps::registerUiResource(*server, widgetResource());
  apps::registerAppTool(*server, weatherTool("empty_task"), widgetLink(), taskHandler(mcp::server::CallToolResult {}));

  // The task is created and completes with an error result that names the rule.
  const JsonValue taskResult = finishedTaskResult(*server, *store, callAppsTool(*server, 1, "empty_task", true));
  const JsonValue inlineResult = callAppsTool(*server, 2, "empty_task", false);
  for (const JsonValue *result : {&taskResult, &inlineResult})
  {
    REQUIRE(result->at("content").size() == 1);
    CHECK(result->at("isError").as<bool>());
    CHECK_THAT(result->at("content")[0]["text"].as<std::string>(), Catch::Matchers::ContainsSubstring("returned no content"));
  }
  CHECK(store->createdTaskIds().size() == 1);
}

// ---------------------------------------------------------------------------
// APP-07: advertisement
// ---------------------------------------------------------------------------

TEST_CASE("APP-07: an Apps server advertises the extension with empty settings in discover and initialize", "[ext][ext_apps][APP-P-070]")
{
  auto server = makeWeatherServer(true);
  CHECK(apps::appsEnabled(*server));
  CHECK(advertisedUi(discoverCapabilities(*server)) == std::optional<JsonValue>(JsonValue::object()));

  auto legacyServer = makeWeatherServer(true);
  const JsonValue initializeResult = initializeLegacy(*legacyServer, std::nullopt);
  CHECK(advertisedUi(initializeResult["capabilities"]) == std::optional<JsonValue>(JsonValue::object()));

  auto simple = mcp::server::SimpleServer::create("apps", "1.0.0");
  apps::enableApps(simple);
  auto built = simple.build();
  CHECK(apps::appsEnabled(*built));
  CHECK(advertisedUi(discoverCapabilities(*built)) == std::optional<JsonValue>(JsonValue::object()));
}

TEST_CASE("APP-07: a server that did not enable Apps advertises nothing for it", "[ext][ext_apps][APP-N-070]")
{
  // Using the helpers alone does not advertise the extension.
  auto server = makeWeatherServer(false);
  CHECK_FALSE(apps::appsEnabled(*server));
  CHECK_FALSE(advertisedUi(discoverCapabilities(*server)).has_value());
  // enableApps(Server&) cannot advertise after creation: it refuses instead.
  CHECK_THROWS_AS(apps::enableApps(*server), std::invalid_argument);
  CHECK_FALSE(advertisedUi(discoverCapabilities(*server)).has_value());

  auto legacyServer = makeWeatherServer(false);
  const JsonValue initializeResult = initializeLegacy(*legacyServer, appsDeclaration(apps::appsClientSettings()));
  CHECK_FALSE(advertisedUi(initializeResult["capabilities"]).has_value());

  auto simple = mcp::server::SimpleServer::create("apps", "1.0.0");
  auto built = simple.build();
  CHECK_FALSE(apps::appsEnabled(*built));
  CHECK_FALSE(advertisedUi(discoverCapabilities(*built)).has_value());
}

// ---------------------------------------------------------------------------
// Review regressions (APP-520..524)
// ---------------------------------------------------------------------------

TEST_CASE("APP-04: SimpleServer checks UI links after every configure hook in either order when all links are readable", "[ext][ext_apps][APP-P-520]")
{
  const auto verifyOrder = [](bool enableFirst) -> void
  {
    auto simple = mcp::server::SimpleServer::create("apps-order", "1.0.0");
    if (enableFirst)
    {
      apps::enableApps(simple);
    }
    simple.configure([](mcp::server::Server &server) -> void { apps::registerAppTool(server, weatherTool(), widgetLink(), fallbackHandler()); });
    if (!enableFirst)
    {
      apps::enableApps(simple);
    }
    simple.configure([](mcp::server::Server &server) -> void { apps::registerUiResource(server, widgetResource()); });

    const std::shared_ptr<mcp::server::Server> built = simple.build();
    built->start();
    const JsonValue listed = resultOf(modern(*built, 2, "tools/list", JsonValue::object()));
    REQUIRE(listed["tools"].size() == 1);
    CHECK(listed["tools"][0]["name"].as<std::string>() == "show_weather");
    const JsonValue read = resultOf(modern(*built, 3, "resources/read", uriParams(kWidgetUri)));
    REQUIRE(read["contents"].size() == 1);
    CHECK(read["contents"][0]["text"].as<std::string>() == kWidgetHtml);
    built->stop();
  };

  verifyOrder(/*enableFirst=*/true);
  verifyOrder(/*enableFirst=*/false);
}

TEST_CASE("APP-04: SimpleServer refuses to start for dangling links registered in any configure hook and installs the extension validator", "[ext][ext_apps][APP-N-520]")
{
  const auto verifyDanglingOrder = [](bool enableFirst) -> void
  {
    auto simple = std::make_shared<mcp::server::SimpleServer>(mcp::server::SimpleServer::create("apps-dangling", "1.0.0"));
    if (enableFirst)
    {
      apps::enableApps(*simple);
    }
    simple->configure(
      [](mcp::server::Server &server) -> void
      {
        mcp::server::ToolDefinition tool = weatherTool("dangling_in_configure");
        tool.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/missing"}})");
        server.registerTool(std::move(tool), fallbackHandler());
      });
    if (!enableFirst)
    {
      apps::enableApps(*simple);
    }

    const std::shared_ptr<mcp::server::Server> built = simple->build();
    CHECK_THROWS_WITH(built->start(), Catch::Matchers::ContainsSubstring("dangling_in_configure") && Catch::Matchers::ContainsSubstring("ui://weather/missing"));

    mcp::server::StdioServerRunner runner([simple]() -> std::shared_ptr<mcp::server::Server> { return simple->build(); });
    std::istringstream input(stdioLine(makeModernRequest(7, "tools/list", JsonValue::object(), JsonValue::object())));
    std::ostringstream output;
    std::ostringstream errors;
    REQUIRE_THROWS_WITH(runner.run(input, output, errors), Catch::Matchers::ContainsSubstring("dangling_in_configure"));
    CHECK(output.str().empty());
  };

  verifyDanglingOrder(/*enableFirst=*/true);
  verifyDanglingOrder(/*enableFirst=*/false);

  // enableApps(SimpleServer&) must also register the process-wide extension start
  // validator, matching enableApps(ServerCapabilities&).
  struct ValidatorRestoreGuard
  {
    ~ValidatorRestoreGuard() { mcp::server::Server::setExtensionStartValidator(std::string(apps::kExtensionId), &apps::validateToolUiLinks); }
  };
  const ValidatorRestoreGuard restoreGuard;
  mcp::server::Server::setExtensionStartValidator(std::string(apps::kExtensionId), nullptr);

  auto simple = mcp::server::SimpleServer::create("apps-validator-parity", "1.0.0");
  apps::enableApps(simple);

  mcp::server::ServerConfiguration handConfig;
  handConfig.capabilities = serverCapabilities(/*enableApps=*/false);
  handConfig.capabilities.setExtension(std::string(apps::kExtensionId), JsonValue::object());
  auto handServer = mcp::server::Server::create(std::move(handConfig));
  mcp::server::ToolDefinition dangling = weatherTool("hand_written");
  dangling.metadata = parseJson(R"({"ui": {"resourceUri": "ui://weather/missing"}})");
  handServer->registerTool(std::move(dangling), fallbackHandler());
  CHECK_THROWS_WITH(handServer->start(), Catch::Matchers::ContainsSubstring("hand_written") && Catch::Matchers::ContainsSubstring("ui://weather/missing"));
}

TEST_CASE("APP-07: SimpleServer with Apps tools and resources registered only in configure advertises tools and resources in legacy initialize", "[ext][ext_apps][APP-P-521]")
{
  auto simple = mcp::server::SimpleServer::create("apps-legacy-simple", "1.0.0");
  apps::enableApps(simple);
  simple.configure(
    [](mcp::server::Server &server) -> void
    {
      apps::registerUiResource(server, widgetResource());
      apps::registerAppTool(server, weatherTool(), widgetLink(), fallbackHandler());
    });

  const std::shared_ptr<mcp::server::Server> legacyServer = simple.build();
  legacyServer->start();
  const JsonValue initializeResult = initializeLegacy(*legacyServer, appsDeclaration(apps::appsClientSettings()));
  const JsonValue &capabilities = initializeResult["capabilities"];

  REQUIRE(capabilities.contains("tools"));
  CHECK(capabilities["tools"].is_object());
  CHECK_FALSE(capabilities["tools"].contains("listChanged"));
  REQUIRE(capabilities.contains("resources"));
  CHECK(capabilities["resources"].is_object());
  CHECK_FALSE(capabilities["resources"].contains("listChanged"));
  CHECK_FALSE(capabilities["resources"].contains("subscribe"));
  CHECK_FALSE(capabilities.contains("prompts"));
  CHECK(advertisedUi(capabilities) == std::optional<JsonValue>(JsonValue::object()));

  const JsonValue listedTools = resultOf(legacy(*legacyServer, 2, "tools/list", JsonValue::object()));
  REQUIRE(listedTools["tools"].size() == 1);
  CHECK(listedTools["tools"][0]["name"].as<std::string>() == "show_weather");

  const JsonValue called = resultOf(legacy(*legacyServer, 3, "tools/call", toolCallParams("show_weather")));
  REQUIRE(called["content"].size() == 1);
  CHECK(called["content"][0]["text"].as<std::string>() == kFallbackText);
  CHECK(called.contains("structuredContent"));

  const JsonValue read = resultOf(legacy(*legacyServer, 4, "resources/read", uriParams(kWidgetUri)));
  REQUIRE(read["contents"].size() == 1);
  CHECK(read["contents"][0]["text"].as<std::string>() == kWidgetHtml);
  legacyServer->stop();

  const std::shared_ptr<mcp::server::Server> modernServer = simple.build();
  const JsonValue discovered = discoverCapabilities(*modernServer);
  CHECK(discovered.contains("tools"));
  CHECK(discovered.contains("resources"));
  CHECK_FALSE(discovered.contains("prompts"));
  CHECK(advertisedUi(discovered) == std::optional<JsonValue>(JsonValue::object()));
}

TEST_CASE("APP-07: SimpleServer with enableApps and no tools or resources does not advertise tools, resources or prompts", "[ext][ext_apps][APP-N-521]")
{
  auto simple = mcp::server::SimpleServer::create("apps-empty-simple", "1.0.0");
  apps::enableApps(simple);

  const std::shared_ptr<mcp::server::Server> built = simple.build();
  built->start();
  const JsonValue initializeResult = initializeLegacy(*built, std::nullopt);
  const JsonValue &capabilities = initializeResult["capabilities"];
  CHECK_FALSE(capabilities.contains("tools"));
  CHECK_FALSE(capabilities.contains("resources"));
  CHECK_FALSE(capabilities.contains("prompts"));
  CHECK(advertisedUi(capabilities) == std::optional<JsonValue>(JsonValue::object()));
  CHECK_FALSE(isSuccess(legacy(*built, 2, "tools/list", JsonValue::object())));
  CHECK_FALSE(isSuccess(legacy(*built, 3, "resources/read", uriParams(kWidgetUri))));
  built->stop();
}

TEST_CASE("APP-05: a client Apps declaration with the known stable revision is kept in modern and legacy modes", "[ext][ext_apps][APP-P-522]")
{
  const auto descriptor = makeServer()->extensionRegistry().find(apps::kExtensionId);
  REQUIRE(descriptor.has_value());
  CHECK(std::find(descriptor->knownRevisions.begin(), descriptor->knownRevisions.end(), "2026-01-26") != descriptor->knownRevisions.end());

  JsonValue settingsWithRevision = mimeTypesSettings(exactMimeTypes());
  settingsWithRevision["revision"] = "2026-01-26";

  std::optional<JsonValue> seenSettings;
  bool seenSupport = false;
  const auto registerObserver = [&seenSettings, &seenSupport](mcp::server::Server &server) -> void
  {
    server.registerTool(weatherTool("observe_revision"),
                        [&seenSettings, &seenSupport](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                        {
                          seenSettings = mcp::ext::clientExtensionSettings(context.requestContext, apps::kExtensionId);
                          seenSupport = apps::clientSupportsApps(context.requestContext);
                          return mcp::server::CallToolResult::text("ok");
                        });
  };

  auto modernServer = makeServer();
  registerObserver(*modernServer);
  REQUIRE(isSuccess(modern(*modernServer, 2, "tools/call", toolCallParams("observe_revision"), capabilitiesWith(appsDeclaration(settingsWithRevision)))));
  CHECK(seenSupport);
  REQUIRE(seenSettings.has_value());
  CHECK(*seenSettings == settingsWithRevision);

  seenSettings.reset();
  seenSupport = false;
  auto legacyServer = makeServer();
  registerObserver(*legacyServer);
  static_cast<void>(initializeLegacy(*legacyServer, appsDeclaration(settingsWithRevision)));
  REQUIRE(isSuccess(legacy(*legacyServer, 2, "tools/call", toolCallParams("observe_revision"))));
  CHECK(seenSupport);
  REQUIRE(seenSettings.has_value());
  CHECK(*seenSettings == settingsWithRevision);
}

TEST_CASE("APP-05: a client Apps declaration with an unknown or non-string revision is dropped", "[ext][ext_apps][APP-N-522]")
{
  const auto log = std::make_shared<SupportLog>();
  std::optional<JsonValue> seenSettings;

  auto modernServer = makeServer();
  modernServer->registerTool(weatherTool("probe"),
                             [log, &seenSettings](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                             {
                               seenSettings = mcp::ext::clientExtensionSettings(context.requestContext, apps::kExtensionId);
                               log->record(apps::clientSupportsApps(context.requestContext));
                               return mcp::server::CallToolResult::text("probed");
                             });

  JsonValue unknownRevision = mimeTypesSettings(exactMimeTypes());
  unknownRevision["revision"] = "2099-01-01";
  CHECK_FALSE(modernProbe(*modernServer, log, 2, capabilitiesWith(appsDeclaration(unknownRevision))));
  CHECK_FALSE(seenSettings.has_value());

  JsonValue numericRevision = mimeTypesSettings(exactMimeTypes());
  numericRevision["revision"] = 20260126;
  CHECK_FALSE(modernProbe(*modernServer, log, 3, capabilitiesWith(appsDeclaration(numericRevision))));
  CHECK_FALSE(seenSettings.has_value());

  auto legacyServer = makeServer();
  registerProbe(*legacyServer, log);
  static_cast<void>(initializeLegacy(*legacyServer, appsDeclaration(unknownRevision)));
  REQUIRE(isSuccess(legacy(*legacyServer, 2, "tools/call", toolCallParams("probe"))));
  CHECK(log->last() == std::optional<bool>(false));
}

TEST_CASE("APP-01: valid ui:// URIs with authority-only, paths, queries and dots inside filenames are accepted", "[ext][ext_apps][APP-P-523]")
{
  const std::vector<std::string> validUris = {
    "ui://weather-dashboard",
    "ui://weather-server/dashboard-template",
    "ui://weather/v1..2/view.html?city=berlin#top",
    "ui://weather/item/foo%2Fbar",
    "ui://weather-server/",
  };

  auto server = makeServer();
  std::size_t index = 0;
  for (const std::string &uri : validUris)
  {
    INFO(uri);
    CHECK(apps::isUiResourceUri(uri));
    apps::registerUiResource(*server, widgetResource(uri));
    apps::registerAppTool(*server, weatherTool("tool_" + std::to_string(index++)), widgetLink(uri), fallbackHandler());
  }

  server->start();
  for (const std::string &uri : validUris)
  {
    const JsonValue read = resultOf(modern(*server, 10 + static_cast<std::int64_t>(index++), "resources/read", uriParams(uri)));
    REQUIRE(read["contents"].size() == 1);
    CHECK(read["contents"][0]["uri"].as<std::string>() == uri);
  }
  server->stop();
}

TEST_CASE("APP-01: malformed ui:// URIs with empty authority, whitespace, control characters, backslashes or dot-dot segments are refused", "[ext][ext_apps][APP-N-523]")
{
  const std::vector<std::string> invalidUris = {
    "ui:///",
    "ui:///x",
    "ui://?q=1",
    "ui://#frag",
    "ui://.",
    "ui://..",
    "ui://../secret",
    "ui://%2e%2e/secret",
    "ui://weather/..",
    "ui://weather/../secret",
    "ui://weather/a/../b",
    "ui://weather/%2e%2e/secret",
    "ui://weather/.%2E/secret",
    "ui://weather/..%2fsecret",
    "ui://weather/dash board",
    "ui://weather/dashboard\n",
    "ui://weather/dashboard\r\n",
    "ui://weather/\tdash",
    std::string("ui://weather/dash\0board", 23),
    "ui://weather/\x7f",
    "ui://weather\\dashboard",
    "ui://weather/%ZZ",
  };

  auto server = makeServer();
  for (const std::string &uri : invalidUris)
  {
    INFO("uri=" << uri);
    CHECK_FALSE(apps::isUiResourceUri(uri));
    CHECK_THROWS_AS(apps::registerUiResource(*server, widgetResource(uri)), std::invalid_argument);
    mcp::server::ToolDefinition tool = weatherTool("bad_uri");
    CHECK_THROWS_AS(apps::linkTool(*server, tool, widgetLink(uri)), std::invalid_argument);
    CHECK_FALSE(tool.metadata.has_value());
  }

  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  CHECK(listed["resources"].empty());

  // Hand-written metadata with malformed ui:// URIs also stops server start.
  for (const std::string_view badUri : {"ui:///", "ui:///x", "ui://weather/../secret", "ui://weather/view\n"})
  {
    auto handServer = makeServer();
    mcp::server::ToolDefinition tool = weatherTool("hand_bad_uri");
    JsonValue meta = JsonValue::object();
    meta["ui"] = JsonValue::object();
    meta["ui"]["resourceUri"] = std::string(badUri);
    tool.metadata = std::move(meta);
    handServer->registerTool(std::move(tool), fallbackHandler());
    CHECK_THROWS_AS(handServer->start(), std::runtime_error);
  }
}

TEST_CASE("APP-02: valid CSP origin tokens including wildcard subdomains, ports and wss schemes are emitted and parsed", "[ext][ext_apps][APP-P-524]")
{
  apps::UiResourceCsp csp;
  csp.connectDomains = std::vector<std::string> {"https://api.weather.com", "wss://realtime.service.com:8443"};
  csp.resourceDomains = std::vector<std::string> {"https://*.cdn.example", "https://cdn.example/assets"};
  csp.frameDomains = std::vector<std::string> {"https://player.example"};
  csp.baseUriDomains = std::vector<std::string> {"https://base.example"};

  apps::UiResource resource = widgetResource();
  resource.ui.csp = csp;

  const JsonValue emitted = resource.ui.toJson();
  CHECK(validateAppsSchema("McpUiResourceMeta", emitted).valid);

  auto server = makeServer();
  apps::registerUiResource(*server, resource);
  const JsonValue read = resultOf(modern(*server, 2, "resources/read", uriParams(kWidgetUri)));
  REQUIRE(read["contents"].size() == 1);
  const std::optional<apps::UiResourceMeta> parsed = apps::UiResourceMeta::fromMeta(read["contents"][0]["_meta"]);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->csp.has_value());
  CHECK(parsed->csp->connectDomains == csp.connectDomains);
  CHECK(parsed->csp->resourceDomains == csp.resourceDomains);
  CHECK(parsed->csp->frameDomains == csp.frameDomains);
  CHECK(parsed->csp->baseUriDomains == csp.baseUriDomains);
}

TEST_CASE("APP-02: server builder API refuses CSP domain strings with directive-injection characters and registers nothing", "[ext][ext_apps][APP-N-524]")
{
  const std::vector<std::string> badTokens = {
    "https://a.example; script-src *",
    "https://a.example;default-src *",
    "https://a.example,default-src *",
    "https://a.example https://evil.example",
    "https://a.example\thttps://evil.example",
    "https://a.example\r\nX-Injected: 1",
    "'unsafe-eval'",
    "\"https://a.example\"",
    "",
    std::string("https://a.example\0evil", 22),
  };

  auto server = makeServer();
  for (const std::string &badToken : badTokens)
  {
    const std::vector<std::string> domains = {"https://good.example", badToken};
    for (int field = 0; field < 4; ++field)
    {
      INFO("field=" << field << " token=" << badToken);
      apps::UiResourceCsp csp;
      if (field == 0)
      {
        csp.connectDomains = domains;
      }
      else if (field == 1)
      {
        csp.resourceDomains = domains;
      }
      else if (field == 2)
      {
        csp.frameDomains = domains;
      }
      else
      {
        csp.baseUriDomains = domains;
      }

      apps::UiResourceMeta meta;
      meta.csp = csp;
      CHECK_THROWS_AS(static_cast<void>(meta.toJson()), std::invalid_argument);

      apps::UiResource resource = widgetResource("ui://weather/refused-csp");
      resource.ui = meta;
      CHECK_THROWS_AS(apps::registerUiResource(*server, resource), std::invalid_argument);
    }
  }

  const JsonValue listed = resultOf(modern(*server, 2, "resources/list", JsonValue::object()));
  CHECK(listed["resources"].empty());
  CHECK_FALSE(server->canReadResource("ui://weather/refused-csp"));
}

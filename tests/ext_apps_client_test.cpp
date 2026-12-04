// APP: MCP Apps client helpers (plan section 6.4, rows APP-08 to APP-11).
// Round trips run the SDK's own Client against its own Server behind a real
// Streamable HTTP runner on 127.0.0.1; the client's HTTP executor records
// every request body it sends.

#include <algorithm>
#include <cstdint>
#include <fstream>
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
#include <jsoncons/json.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/ext/apps/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;
namespace apps = mcp::ext::apps;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kWidgetUri = "ui://weather/dashboard";
constexpr std::string_view kPlainUri = "test://plain";
constexpr std::string_view kFallbackText = "Sunny, 21 C in Berlin";

enum class Mode
{
  kModern,
  kLegacy,
};

auto parseJson(std::string_view text) -> JsonValue
{
  return JsonValue::parse(text);
}

auto validateAppsSchema(std::string_view definition, const JsonValue &instance) -> mcp::schema::ValidationResult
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
  mcp::schema::SchemaValidationOptions options;
  options.mode = mcp::schema::ToolSchemaMode::kModern;
  return mcp::schema::Validator::validateInstanceAgainstSchema(document.at("$defs").at(definition), instance, options);
}

// ---------------------------------------------------------------------------
// Server fixture
// ---------------------------------------------------------------------------

/// clientSupportsApps() as seen by each server handler call.
struct ServerLog
{
  std::mutex mutex;
  std::vector<bool> supported;

  auto record(const mcp::jsonrpc::RequestContext &context) -> void
  {
    const bool value = apps::clientSupportsApps(context);
    const std::scoped_lock lock(mutex);
    supported.push_back(value);
  }

  auto snapshot() -> std::vector<bool>
  {
    const std::scoped_lock lock(mutex);
    return supported;
  }
};

/// Every request body the client sent.
struct WireLog
{
  std::mutex mutex;
  std::vector<std::string> bodies;

  auto record(const std::string &body) -> void
  {
    if (body.empty())
    {
      return;
    }
    const std::scoped_lock lock(mutex);
    bodies.push_back(body);
  }

  auto requests() -> std::vector<mcp::jsonrpc::Request>
  {
    std::vector<std::string> copy;
    {
      const std::scoped_lock lock(mutex);
      copy = bodies;
    }
    std::vector<mcp::jsonrpc::Request> parsed;
    for (const std::string &body : copy)
    {
      const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(body);
      if (std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        parsed.push_back(std::get<mcp::jsonrpc::Request>(message));
      }
    }
    return parsed;
  }
};

auto vendorMeta() -> JsonValue
{
  return parseJson(R"({"com.example/vendor": {"nested": [1, {"deep": true}, null], "ratio": 1.5, "label": "\u00e9t\u00e9"}})");
}

auto widgetUiMeta() -> apps::UiResourceMeta
{
  apps::UiResourceCsp csp;
  csp.connectDomains = std::vector<std::string> {"https://api.weather.example"};
  csp.resourceDomains = std::vector<std::string> {};
  apps::UiResourcePermissions permissions;
  permissions.geolocation = true;
  apps::UiResourceMeta meta;
  meta.csp = std::move(csp);
  meta.permissions = permissions;
  meta.domain = "weather.example.host";
  meta.prefersBorder = false;
  return meta;
}

auto expectedResourceMeta() -> JsonValue
{
  JsonValue meta = vendorMeta();
  meta["ui"] = parseJson(R"({
    "csp": {"connectDomains": ["https://api.weather.example"], "resourceDomains": []},
    "permissions": {"geolocation": {}},
    "domain": "weather.example.host",
    "prefersBorder": false
  })");
  return meta;
}

auto weatherTool(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition tool;
  tool.name = std::move(name);
  tool.description = "Current weather";
  tool.inputSchema = JsonValue::object();
  tool.inputSchema["type"] = "object";
  return tool;
}

auto weatherLink() -> apps::ToolUiLink
{
  apps::ToolUiLink link;
  link.resourceUri = std::string(kWidgetUri);
  link.visibility = std::vector<std::string> {"model", "app"};
  link.emitDeprecatedResourceUriKey = true;
  return link;
}

/// The app tool's definition as registered (linkTool applied), so its
/// `_meta` is exactly what the server lists.
auto linkedWeatherTool() -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition tool = weatherTool("show_weather");
  tool.metadata = vendorMeta();
  const auto scratch = mcp::server::Server::create();
  apps::linkTool(*scratch, tool, weatherLink());
  return tool;
}

auto makeServerFactory(const std::shared_ptr<ServerLog> &log) -> mcp::server::ServerFactory
{
  return [log]() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::lifecycle::session::ServerCapabilities capabilities(
      std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    apps::enableApps(capabilities);
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities = std::move(capabilities);
    auto server = mcp::server::Server::create(std::move(configuration));

    apps::UiResource widget;
    widget.uri = std::string(kWidgetUri);
    widget.name = "weather_dashboard";
    widget.text = "<!DOCTYPE html><html><body>weather</body></html>";
    widget.ui = widgetUiMeta();
    widget.metadata = vendorMeta();
    apps::registerUiResource(*server, widget);

    mcp::server::ToolDefinition tool = weatherTool("show_weather");
    tool.metadata = vendorMeta();
    apps::registerAppTool(*server,
                          tool,
                          weatherLink(),
                          [log](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                          {
                            log->record(context.requestContext);
                            return mcp::server::CallToolResult::text(kFallbackText);
                          });

    server->registerTool(weatherTool("plain"),
                         [log](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                         {
                           log->record(context.requestContext);
                           return mcp::server::CallToolResult::text("plain");
                         });

    mcp::server::ResourceDefinition plain;
    plain.uri = std::string(kPlainUri);
    plain.name = "plain";
    plain.mimeType = "text/plain";
    server->registerResource(plain,
                             [log](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                             {
                               log->record(context.requestContext);
                               return {mcp::server::ResourceContent::text(context.uri, "plain", std::string("text/plain"))};
                             });
    return server;
  };
}

auto makeRunnerOptions() -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.endpoint.port = 0;
  return options;
}

/// One runner; clients in either mode connect to it.
struct Fixture
{
  std::shared_ptr<ServerLog> serverLog = std::make_shared<ServerLog>();
  mcp::server::StreamableHttpServerRunner runner;
  std::vector<std::shared_ptr<mcp::client::Client>> clients;

  Fixture()
    : runner(makeServerFactory(serverLog), makeRunnerOptions())
  {
    runner.start();
  }

  Fixture(const Fixture &) = delete;
  Fixture(Fixture &&) = delete;
  auto operator=(const Fixture &) -> Fixture & = delete;
  auto operator=(Fixture &&) -> Fixture & = delete;

  ~Fixture()
  {
    for (const auto &client : clients)
    {
      client->stop();
    }
    runner.stop();
  }

  auto connect(Mode mode, bool declareApps, const std::shared_ptr<WireLog> &wire) -> std::shared_ptr<mcp::client::Client>
  {
    auto client = mcp::client::Client::create();
    if (mode == Mode::kModern)
    {
      client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    }
    if (declareApps)
    {
      apps::declareAppsSupport(*client);
    }

    const std::string endpoint = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    mcp_http::HttpClientOptions runtimeOptions;
    runtimeOptions.endpointUrl = endpoint;
    auto runtime = std::make_shared<mcp_http::HttpClientRuntime>(std::move(runtimeOptions));

    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = endpoint;
    options.enableGetListen = false;
    client->connectHttp(std::move(options),
                        [runtime, wire](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          wire->record(request.body);
                          return runtime->execute(request);
                        });
    client->start();
    clients.push_back(client);

    if (mode == Mode::kLegacy)
    {
      const mcp::jsonrpc::Response initialized = client->initialize().get();
      REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized));
    }
    return client;
  }
};

/// Drives every request kind an Apps host sends.
auto exercise(mcp::client::Client &client) -> void
{
  REQUIRE_FALSE(client.listTools().tools.empty());
  REQUIRE(client.callTool("show_weather").content[0]["text"].as<std::string>() == kFallbackText);
  REQUIRE_FALSE(client.listResources().resources.empty());
  REQUIRE(client.readResource(std::string(kPlainUri)).contents.size() == 1);
  REQUIRE(client.callTool("plain").content[0]["text"].as<std::string>() == "plain");
}

/// The Apps declaration a request carries, if any.
auto declaredUi(const mcp::jsonrpc::Request &request, Mode mode) -> std::optional<JsonValue>
{
  if (!request.params.has_value())
  {
    return std::nullopt;
  }
  const JsonValue &params = *request.params;
  const JsonValue *capabilities = nullptr;
  if (mode == Mode::kModern)
  {
    if (params.contains("_meta") && params.at("_meta").contains(mcp::sdk::kMetaClientCapabilitiesKey))
    {
      capabilities = &params.at("_meta").at(mcp::sdk::kMetaClientCapabilitiesKey);
    }
  }
  else if (request.method == "initialize" && params.contains("capabilities"))
  {
    capabilities = &params.at("capabilities");
  }

  if (capabilities == nullptr || !capabilities->contains("extensions") || !capabilities->at("extensions").contains(apps::kExtensionId))
  {
    return std::nullopt;
  }
  return capabilities->at("extensions").at(apps::kExtensionId);
}

auto findTool(const std::vector<mcp::server::ToolDefinition> &tools, std::string_view name) -> std::optional<mcp::server::ToolDefinition>
{
  for (const auto &tool : tools)
  {
    if (tool.name == name)
    {
      return tool;
    }
  }
  return std::nullopt;
}

auto findResource(const std::vector<mcp::server::ResourceDefinition> &resources, std::string_view uri) -> std::optional<mcp::server::ResourceDefinition>
{
  for (const auto &resource : resources)
  {
    if (resource.uri == uri)
    {
      return resource;
    }
  }
  return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------
// APP-08: opt-in declaration
// ---------------------------------------------------------------------------

TEST_CASE("APP-08: a declared client sends mimeTypes in every stateless request and in legacy initialize", "[ext][ext_apps][APP-P-080]")
{
  const JsonValue settings = apps::appsClientSettings();
  CHECK(settings == parseJson(R"({"mimeTypes": ["text/html;profile=mcp-app"]})"));
  CHECK(validateAppsSchema("McpUiClientCapabilities", settings).valid);

  Fixture fixture;

  const auto modernWire = std::make_shared<WireLog>();
  auto modernClient = fixture.connect(Mode::kModern, true, modernWire);
  exercise(*modernClient);
  CHECK(apps::serverSupportsApps(*modernClient));
  const std::vector<mcp::jsonrpc::Request> modernRequests = modernWire->requests();
  REQUIRE(modernRequests.size() >= 5);
  for (const mcp::jsonrpc::Request &request : modernRequests)
  {
    INFO(request.method);
    CHECK(declaredUi(request, Mode::kModern) == std::optional<JsonValue>(settings));
  }

  const auto legacyWire = std::make_shared<WireLog>();
  auto legacyClient = fixture.connect(Mode::kLegacy, true, legacyWire);
  exercise(*legacyClient);
  CHECK(apps::serverSupportsApps(*legacyClient));
  const std::vector<mcp::jsonrpc::Request> legacyRequests = legacyWire->requests();
  REQUIRE_FALSE(legacyRequests.empty());
  REQUIRE(legacyRequests.front().method == "initialize");
  CHECK(declaredUi(legacyRequests.front(), Mode::kLegacy) == std::optional<JsonValue>(settings));

  // Both modes: every handler saw Apps support (3 handler calls per client).
  const std::vector<bool> seen = fixture.serverLog->snapshot();
  REQUIRE(seen.size() == 6);
  for (const bool supported : seen)
  {
    CHECK(supported);
  }
}

TEST_CASE("APP-08: an undeclared client sends no Apps declaration and the server sees no Apps support", "[ext][ext_apps][APP-N-080]")
{
  Fixture fixture;

  const auto modernWire = std::make_shared<WireLog>();
  auto modernClient = fixture.connect(Mode::kModern, false, modernWire);
  exercise(*modernClient);
  const auto legacyWire = std::make_shared<WireLog>();
  auto legacyClient = fixture.connect(Mode::kLegacy, false, legacyWire);
  exercise(*legacyClient);

  for (const auto &[wire, mode] : {std::pair {modernWire, Mode::kModern}, std::pair {legacyWire, Mode::kLegacy}})
  {
    const std::vector<mcp::jsonrpc::Request> requests = wire->requests();
    REQUIRE_FALSE(requests.empty());
    for (const mcp::jsonrpc::Request &request : requests)
    {
      INFO(request.method);
      CHECK_FALSE(declaredUi(request, mode).has_value());
    }
  }

  // A withdrawn declaration is gone from the next stateless request.
  const auto withdrawnWire = std::make_shared<WireLog>();
  auto withdrawn = fixture.connect(Mode::kModern, true, withdrawnWire);
  REQUIRE(withdrawn->withdrawExtension(apps::kExtensionId));
  REQUIRE(withdrawn->callTool("plain").content[0]["text"].as<std::string>() == "plain");
  const std::vector<mcp::jsonrpc::Request> withdrawnRequests = withdrawnWire->requests();
  REQUIRE_FALSE(withdrawnRequests.empty());
  CHECK(withdrawnRequests.back().method == "tools/call");
  CHECK_FALSE(declaredUi(withdrawnRequests.back(), Mode::kModern).has_value());

  const std::vector<bool> seen = fixture.serverLog->snapshot();
  REQUIRE(seen.size() == 7);
  for (const bool supported : seen)
  {
    CHECK_FALSE(supported);
  }
}

// ---------------------------------------------------------------------------
// APP-09: _meta pass-through
// ---------------------------------------------------------------------------

TEST_CASE("APP-09: tool, resource and content _meta survive a round trip through the SDK client and server unchanged", "[ext][ext_apps][APP-P-090]")
{
  Fixture fixture;
  const JsonValue toolMeta = *linkedWeatherTool().metadata;
  const JsonValue resourceMeta = expectedResourceMeta();

  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    INFO((mode == Mode::kModern ? "modern" : "legacy"));
    auto client = fixture.connect(mode, true, std::make_shared<WireLog>());

    const std::optional<mcp::server::ToolDefinition> tool = findTool(client->listTools().tools, "show_weather");
    REQUIRE(tool.has_value());
    REQUIRE(tool->metadata.has_value());
    CHECK(*tool->metadata == toolMeta);

    const std::optional<mcp::server::ResourceDefinition> resource = findResource(client->listResources().resources, kWidgetUri);
    REQUIRE(resource.has_value());
    REQUIRE(resource->metadata.has_value());
    CHECK(*resource->metadata == resourceMeta);

    const mcp::client::ReadResourceResult read = client->readResource(std::string(kWidgetUri));
    REQUIRE(read.contents.size() == 1);
    CHECK(read.contents[0].mimeType == std::optional<std::string>(std::string(apps::kMimeType)));
    REQUIRE(read.contents[0].metadata.has_value());
    CHECK(*read.contents[0].metadata == resourceMeta);
  }
}

TEST_CASE("APP-09: the client adds no _meta where the server sent none", "[ext][ext_apps][APP-N-090]")
{
  Fixture fixture;

  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    INFO((mode == Mode::kModern ? "modern" : "legacy"));
    auto client = fixture.connect(mode, true, std::make_shared<WireLog>());

    const std::optional<mcp::server::ToolDefinition> tool = findTool(client->listTools().tools, "plain");
    REQUIRE(tool.has_value());
    CHECK_FALSE(tool->metadata.has_value());
    CHECK_FALSE(apps::resolveToolUiResourceUri(*tool).has_value());

    const std::optional<mcp::server::ResourceDefinition> resource = findResource(client->listResources().resources, kPlainUri);
    REQUIRE(resource.has_value());
    CHECK_FALSE(resource->metadata.has_value());

    const mcp::client::ReadResourceResult read = client->readResource(std::string(kPlainUri));
    REQUIRE(read.contents.size() == 1);
    CHECK_FALSE(read.contents[0].metadata.has_value());
    CHECK_FALSE(apps::UiResourceMeta::select(read.contents[0].metadata, resource->metadata).has_value());
  }
}

// ---------------------------------------------------------------------------
// APP-10: UI resource URI resolution
// ---------------------------------------------------------------------------

TEST_CASE("APP-10: the nested resourceUri wins over a conflicting flat key, and the flat key is the fallback", "[ext][ext_apps][APP-P-100]")
{
  CHECK(apps::resolveToolUiResourceUri(parseJson(R"({"ui": {"resourceUri": "ui://a/nested"}, "ui/resourceUri": "ui://b/flat"})")) == std::optional<std::string>("ui://a/nested"));
  CHECK(apps::resolveToolUiResourceUri(parseJson(R"({"ui/resourceUri": "ui://b/flat"})")) == std::optional<std::string>("ui://b/flat"));
  CHECK(apps::resolveToolUiResourceUri(parseJson(R"({"ui": {"visibility": ["app"]}, "ui/resourceUri": "ui://b/flat"})")) == std::optional<std::string>("ui://b/flat"));
  CHECK(apps::resolveToolUiResourceUri(parseJson(R"({"ui": "legacy", "ui/resourceUri": "ui://b/flat"})")) == std::optional<std::string>("ui://b/flat"));

  // On a tool listed by the SDK client from the SDK server.
  Fixture fixture;
  auto client = fixture.connect(Mode::kModern, true, std::make_shared<WireLog>());
  const std::optional<mcp::server::ToolDefinition> tool = findTool(client->listTools().tools, "show_weather");
  REQUIRE(tool.has_value());
  CHECK(apps::resolveToolUiResourceUri(*tool) == std::optional<std::string>(std::string(kWidgetUri)));
}

TEST_CASE("APP-10: values that are not ui:// strings resolve to nothing", "[ext][ext_apps][APP-N-100]")
{
  const std::vector<std::optional<JsonValue>> metas = {
    std::nullopt,
    JsonValue::array(),
    JsonValue::object(),
    parseJson(R"({"ui": {"resourceUri": "https://evil.example/app"}})"),
    // A present but invalid nested value does not fall back to the flat key.
    parseJson(R"({"ui": {"resourceUri": "https://evil.example/app"}, "ui/resourceUri": "ui://b/flat"})"),
    parseJson(R"({"ui": {"resourceUri": 42}, "ui/resourceUri": "ui://b/flat"})"),
    parseJson(R"({"ui": {"resourceUri": "UI://a/upper"}})"),
    parseJson(R"({"ui": {"resourceUri": "ui://"}})"),
    parseJson(R"({"ui/resourceUri": "https://evil.example/app"})"),
    parseJson(R"({"ui/resourceUri": ["ui://b/flat"]})"),
  };
  for (const std::optional<JsonValue> &meta : metas)
  {
    INFO((meta.has_value() ? meta->to_string() : std::string("absent")));
    CHECK_FALSE(apps::resolveToolUiResourceUri(meta).has_value());
  }

  mcp::server::ToolDefinition tool;
  tool.name = "no_meta";
  CHECK_FALSE(apps::resolveToolUiResourceUri(tool).has_value());
}

// ---------------------------------------------------------------------------
// APP-11: typed, tolerant parse of _meta.ui
// ---------------------------------------------------------------------------

TEST_CASE("APP-11: the typed _meta.ui parse reads known fields and ignores unknown keys", "[ext][ext_apps][APP-P-110]")
{
  const JsonValue resourceMeta = parseJson(R"({
    "com.example/other": true,
    "ui": {
      "future": {"x": 1},
      "csp": {"connectDomains": ["https://api.example"], "frameDomains": [], "workerDomains": ["https://w.example"]},
      "permissions": {"camera": {}, "geolocation": {"precise": true}, "usb": {}},
      "domain": "abc.host.example",
      "prefersBorder": true
    }
  })");
  const std::optional<apps::UiResourceMeta> parsed = apps::UiResourceMeta::fromMeta(resourceMeta);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->csp.has_value());
  CHECK(parsed->csp->connectDomains == std::optional<std::vector<std::string>>(std::vector<std::string> {"https://api.example"}));
  CHECK(parsed->csp->frameDomains == std::optional<std::vector<std::string>>(std::vector<std::string> {}));
  CHECK_FALSE(parsed->csp->resourceDomains.has_value());
  REQUIRE(parsed->permissions.has_value());
  CHECK(parsed->permissions->camera);
  CHECK(parsed->permissions->geolocation);
  CHECK_FALSE(parsed->permissions->microphone);
  CHECK(parsed->domain == std::optional<std::string>("abc.host.example"));
  CHECK(parsed->prefersBorder == std::optional<bool>(true));
  const JsonValue canonical = parsed->toJson();
  CHECK(canonical == parseJson(R"({
    "csp": {"connectDomains": ["https://api.example"], "frameDomains": []},
    "permissions": {"camera": {}, "geolocation": {}},
    "domain": "abc.host.example",
    "prefersBorder": true
  })"));
  CHECK(validateAppsSchema("McpUiResourceMeta", canonical).valid);

  const std::optional<apps::UiToolMeta> tool = apps::UiToolMeta::fromMeta(parseJson(R"({"ui": {"resourceUri": "ui://a/b", "visibility": ["app"], "preload": true}})"));
  REQUIRE(tool.has_value());
  CHECK(tool->resourceUri == std::optional<std::string>("ui://a/b"));
  CHECK(tool->visibility == std::optional<std::vector<std::string>>(std::vector<std::string> {"app"}));
  CHECK_FALSE(tool->visibleToModel());
  CHECK(tool->callableByApp());
  CHECK(validateAppsSchema("McpUiToolMeta", tool->toJson()).valid);

  const std::optional<apps::UiToolMeta> defaults = apps::UiToolMeta::fromMeta(parseJson(R"({"ui": {"resourceUri": "ui://a/b"}})"));
  REQUIRE(defaults.has_value());
  CHECK(defaults->visibleToModel());
  CHECK(defaults->callableByApp());

  // Placement: the content item wins, the list entry is the fallback.
  const JsonValue contentMeta = parseJson(R"({"ui": {"prefersBorder": false}})");
  const JsonValue listMeta = parseJson(R"({"ui": {"prefersBorder": true, "domain": "list.example"}})");
  const std::optional<apps::UiResourceMeta> fromContent = apps::UiResourceMeta::select(contentMeta, listMeta);
  REQUIRE(fromContent.has_value());
  CHECK(fromContent->prefersBorder == std::optional<bool>(false));
  CHECK_FALSE(fromContent->domain.has_value());
  const std::optional<apps::UiResourceMeta> fromList = apps::UiResourceMeta::select(parseJson(R"({"com.example/x": 1})"), listMeta);
  REQUIRE(fromList.has_value());
  CHECK(fromList->domain == std::optional<std::string>("list.example"));
}

TEST_CASE("APP-11: malformed _meta.ui fields are dropped and never widen permissions or visibility", "[ext][ext_apps][APP-N-110]")
{
  const std::optional<apps::UiResourceMeta> parsed = apps::UiResourceMeta::fromMeta(parseJson(R"({
    "ui": {
      "csp": {"connectDomains": ["https://a.example", 7], "resourceDomains": "https://a.example", "baseUriDomains": null},
      "permissions": {"camera": true, "microphone": "yes", "geolocation": null, "clipboardWrite": []},
      "domain": 5,
      "prefersBorder": "true"
    }
  })"));
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->csp.has_value());
  CHECK_FALSE(parsed->csp->connectDomains.has_value());
  CHECK_FALSE(parsed->csp->resourceDomains.has_value());
  CHECK_FALSE(parsed->csp->baseUriDomains.has_value());
  REQUIRE(parsed->permissions.has_value());
  CHECK_FALSE(parsed->permissions->camera);
  CHECK_FALSE(parsed->permissions->microphone);
  CHECK_FALSE(parsed->permissions->geolocation);
  CHECK_FALSE(parsed->permissions->clipboardWrite);
  CHECK_FALSE(parsed->domain.has_value());
  CHECK_FALSE(parsed->prefersBorder.has_value());

  const std::optional<apps::UiResourceMeta> wrongShape = apps::UiResourceMeta::fromMeta(parseJson(R"({"ui": {"csp": ["https://a.example"], "permissions": "all"}})"));
  REQUIRE(wrongShape.has_value());
  CHECK_FALSE(wrongShape->csp.has_value());
  CHECK_FALSE(wrongShape->permissions.has_value());

  CHECK_FALSE(apps::UiResourceMeta::fromMeta(parseJson(R"({"ui": "dashboard"})")).has_value());
  CHECK_FALSE(apps::UiResourceMeta::fromMeta(JsonValue::array()).has_value());
  CHECK_FALSE(apps::UiResourceMeta::fromMeta(std::nullopt).has_value());
  CHECK_FALSE(apps::UiToolMeta::fromMeta(parseJson(R"({"ui": 3})")).has_value());

  const std::optional<apps::UiToolMeta> unknownValues = apps::UiToolMeta::fromMeta(parseJson(R"({"ui": {"resourceUri": 9, "visibility": ["model", "admin", 3, "model"]}})"));
  REQUIRE(unknownValues.has_value());
  CHECK_FALSE(unknownValues->resourceUri.has_value());
  CHECK(unknownValues->visibility == std::optional<std::vector<std::string>>(std::vector<std::string> {"model"}));
  CHECK_FALSE(unknownValues->callableByApp());

  const std::optional<apps::UiToolMeta> notArray = apps::UiToolMeta::fromMeta(parseJson(R"({"ui": {"visibility": "app"}})"));
  REQUIRE(notArray.has_value());
  CHECK(notArray->visibility == std::optional<std::vector<std::string>>(std::vector<std::string> {}));
  CHECK_FALSE(notArray->visibleToModel());
  CHECK_FALSE(notArray->callableByApp());
}

// ---------------------------------------------------------------------------
// Review regressions (APP-525..527)
// ---------------------------------------------------------------------------

TEST_CASE("APP-08: client extension registry keeps a server Apps advertisement carrying the known stable revision", "[ext][ext_apps][APP-P-525]")
{
  auto client = mcp::client::Client::create();
  const auto descriptor = client->extensionRegistry().find(apps::kExtensionId);
  REQUIRE(descriptor.has_value());
  CHECK(std::find(descriptor->knownRevisions.begin(), descriptor->knownRevisions.end(), "2026-01-26") != descriptor->knownRevisions.end());

  const JsonValue advertised = parseJson(R"({"io.modelcontextprotocol/ui": {"revision": "2026-01-26"}})");
  const mcp::sdk::ExtensionsMap accepted = client->extensionRegistry().acceptPeerExtensions(advertised);
  REQUIRE(accepted.count(std::string(apps::kExtensionId)) == 1);
  CHECK(accepted.at(std::string(apps::kExtensionId))["revision"].as<std::string>() == "2026-01-26");
}

TEST_CASE("APP-08: client extension registry drops a server Apps advertisement carrying an unknown or non-string revision", "[ext][ext_apps][APP-N-525]")
{
  auto client = mcp::client::Client::create();
  const JsonValue unknownRevision = parseJson(R"({"io.modelcontextprotocol/ui": {"revision": "2099-01-01"}})");
  CHECK(client->extensionRegistry().acceptPeerExtensions(unknownRevision).empty());

  const JsonValue nonStringRevision = parseJson(R"({"io.modelcontextprotocol/ui": {"revision": 20260126}})");
  CHECK(client->extensionRegistry().acceptPeerExtensions(nonStringRevision).empty());
}

TEST_CASE("APP-10: malformed ui:// URIs with empty authority, whitespace, control characters or dot-dot segments resolve to nothing", "[ext][ext_apps][APP-N-526]")
{
  const std::vector<std::string> badUris = {
    "ui:///",
    "ui:///x",
    "ui://weather/../secret",
    "ui://weather/%2e%2e/secret",
    "ui://weather/..%2fsecret",
    "ui://weather/view\n",
    "ui://weather/has space",
    "ui://weather\\back",
    "ui://..",
  };

  for (const std::string &badUri : badUris)
  {
    INFO(badUri);
    JsonValue nestedOnly = JsonValue::object();
    nestedOnly["ui"] = JsonValue::object();
    nestedOnly["ui"]["resourceUri"] = badUri;
    CHECK_FALSE(apps::resolveToolUiResourceUri(nestedOnly).has_value());

    // A present but malformed nested URI must not fall back to a valid flat key.
    nestedOnly["ui/resourceUri"] = "ui://weather/dashboard";
    CHECK_FALSE(apps::resolveToolUiResourceUri(nestedOnly).has_value());

    JsonValue flatOnly = JsonValue::object();
    flatOnly["ui/resourceUri"] = badUri;
    CHECK_FALSE(apps::resolveToolUiResourceUri(flatOnly).has_value());
  }
}

TEST_CASE("APP-11: peer CSP domain lists with directive-injection tokens are dropped so the host default applies", "[ext][ext_apps][APP-N-527]")
{
  const std::optional<apps::UiResourceMeta> injected = apps::UiResourceMeta::fromMeta(parseJson(R"({
    "ui": {
      "csp": {
        "connectDomains": ["https://good.example", "https://bad.example; script-src *"],
        "resourceDomains": ["https://good.example https://evil.example"],
        "frameDomains": ["'unsafe-inline'"],
        "baseUriDomains": ["https://a.example,https://b.example"]
      }
    }
  })"));
  REQUIRE(injected.has_value());
  REQUIRE(injected->csp.has_value());
  CHECK_FALSE(injected->csp->connectDomains.has_value());
  CHECK_FALSE(injected->csp->resourceDomains.has_value());
  CHECK_FALSE(injected->csp->frameDomains.has_value());
  CHECK_FALSE(injected->csp->baseUriDomains.has_value());

  // Dropping one poisoned list leaves valid sibling lists intact.
  const std::optional<apps::UiResourceMeta> mixed = apps::UiResourceMeta::fromMeta(parseJson(R"({
    "ui": {
      "csp": {
        "connectDomains": ["https://bad.example\r\nX-Injected: 1"],
        "resourceDomains": ["\"https://quoted.example\""],
        "frameDomains": ["https://player.example"],
        "baseUriDomains": [""]
      }
    }
  })"));
  REQUIRE(mixed.has_value());
  REQUIRE(mixed->csp.has_value());
  CHECK_FALSE(mixed->csp->connectDomains.has_value());
  CHECK_FALSE(mixed->csp->resourceDomains.has_value());
  CHECK(mixed->csp->frameDomains == std::optional<std::vector<std::string>>(std::vector<std::string> {"https://player.example"}));
  CHECK_FALSE(mixed->csp->baseUriDomains.has_value());
}

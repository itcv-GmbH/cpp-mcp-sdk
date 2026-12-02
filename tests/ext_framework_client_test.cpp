// F1 extension framework, client side: client-wide declarations (F1-02),
// extension Mcp-Name emission (F1-04), extensible resultType handling
// (F1-07), settings validation on receipt (F1-08) and typed access to the
// server's advertised extensions (F1-09).

#include <atomic>
#include <cstdint>
#include <functional>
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
#include <mcp/client/client.hpp>
#include <mcp/client/client_initialize_configuration.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/ext/all.hpp>
#include <mcp/ext/apps/apps_client.hpp>
#include <mcp/ext/apps/constants.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/client_capabilities.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/transport.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;

constexpr std::string_view kExtensionId = "com.example/widgets";
constexpr std::string_view kExtensionMethod = "widgets/get";
constexpr std::string_view kExtensionResultType = "com.example/deferred";
constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;

auto makeSuccess(const mcp::jsonrpc::RequestId &id, JsonValue result) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return mcp::jsonrpc::Response {std::move(response)};
}

/// In-memory transport: answers requests through a responder and records
/// every outbound message.
class ScriptedTransport final : public mcp::transport::Transport
{
public:
  using Responder = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;

  ScriptedTransport(std::weak_ptr<mcp::client::Client> client, Responder responder)
    : client_(std::move(client))
    , responder_(std::move(responder))
  {
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    {
      const std::scoped_lock lock(mutex_);
      messages_.push_back(message);
    }

    if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto response = responder_(std::get<mcp::jsonrpc::Request>(message));
    const auto client = client_.lock();
    if (!response.has_value() || !client)
    {
      return;
    }

    std::visit([&client](const auto &typed) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typed}); }, *response);
  }

  [[nodiscard]] auto requestsFor(std::string_view method) const -> std::vector<mcp::jsonrpc::Request>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<mcp::jsonrpc::Request> requests;
    for (const auto &message : messages_)
    {
      if (std::holds_alternative<mcp::jsonrpc::Request>(message) && std::get<mcp::jsonrpc::Request>(message).method == method)
      {
        requests.push_back(std::get<mcp::jsonrpc::Request>(message));
      }
    }
    return requests;
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<mcp::client::Client> client_;
  Responder responder_;
  std::atomic<bool> running_ {false};
  std::vector<mcp::jsonrpc::Message> messages_;
};

/// Scripted peer behaviour: which extensions the server advertises and what
/// a tools/call answers.
struct PeerScript
{
  std::optional<JsonValue> advertisedExtensions;
  JsonValue toolResult = JsonValue::object();
};

auto serverCapabilitiesJson(const PeerScript &script) -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  capabilities["tools"] = JsonValue::object();
  capabilities["prompts"] = JsonValue::object();
  if (script.advertisedExtensions.has_value())
  {
    capabilities["extensions"] = *script.advertisedExtensions;
  }
  return capabilities;
}

auto makeResponder(const std::shared_ptr<PeerScript> &script) -> ScriptedTransport::Responder
{
  return [script](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
  {
    if (request.method == "server/discover")
    {
      JsonValue result = JsonValue::object();
      result["resultType"] = "complete";
      result["supportedVersions"] = JsonValue::array();
      result["supportedVersions"].push_back(std::string(kModernVersion));
      result["capabilities"] = serverCapabilitiesJson(*script);
      return makeSuccess(request.id, std::move(result));
    }

    if (request.method == "initialize")
    {
      JsonValue result = JsonValue::object();
      result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
      result["capabilities"] = serverCapabilitiesJson(*script);
      result["serverInfo"] = JsonValue::object();
      result["serverInfo"]["name"] = "scripted";
      result["serverInfo"]["version"] = "1.0.0";
      return makeSuccess(request.id, std::move(result));
    }

    if (request.method == "tools/call")
    {
      return makeSuccess(request.id, script->toolResult);
    }

    JsonValue result = JsonValue::object();
    result["resultType"] = "complete";
    return makeSuccess(request.id, std::move(result));
  };
}

struct ClientHarness
{
  std::shared_ptr<mcp::client::Client> client;
  std::shared_ptr<ScriptedTransport> transport;
};

enum class Mode : std::uint8_t
{
  kStateless,
  kLegacy,
};

auto makeHarness(Mode mode, const std::shared_ptr<PeerScript> &script, const std::function<void(mcp::client::Client &)> &prepare = {}) -> ClientHarness
{
  ClientHarness harness;
  harness.client = mcp::client::Client::create();
  if (mode == Mode::kStateless)
  {
    harness.client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  }
  if (prepare)
  {
    prepare(*harness.client);
  }

  harness.transport = std::make_shared<ScriptedTransport>(harness.client, makeResponder(script));
  harness.client->attachTransport(harness.transport);
  harness.client->start();
  if (mode == Mode::kLegacy)
  {
    static_cast<void>(harness.client->initialize().get());
  }
  else
  {
    static_cast<void>(harness.client->discover());
  }
  return harness;
}

auto extensionsWith(std::string_view id, JsonValue settings) -> JsonValue
{
  JsonValue extensions = JsonValue::object();
  extensions[id] = std::move(settings);
  return extensions;
}

auto settingsWithRevision(std::optional<std::string> revision) -> JsonValue
{
  JsonValue settings = JsonValue::object();
  settings["mimeTypes"] = JsonValue::array();
  settings["mimeTypes"].push_back("text/html");
  if (revision.has_value())
  {
    settings["revision"] = *revision;
  }
  return settings;
}

auto deferredToolResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(kExtensionResultType);
  result["deferredId"] = "d-1";
  return result;
}

auto registerDeferredResultType(mcp::client::Client &client, std::vector<std::string> methods = {"tools/call"}) -> void
{
  mcp::ext::ExtensionDescriptor descriptor;
  descriptor.id = std::string(kExtensionId);
  mcp::ext::ResultTypeMapping mapping;
  mapping.resultType = std::string(kExtensionResultType);
  mapping.methods = std::move(methods);
  descriptor.resultTypes.push_back(std::move(mapping));
  client.extensionRegistry().registerExtension(descriptor);
}

auto declaredExtensionsOf(const mcp::jsonrpc::Request &request, bool modern) -> JsonValue
{
  const JsonValue &params = request.params.value();
  const JsonValue capabilities = modern ? params["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)] : params["capabilities"];
  return capabilities.contains("extensions") ? capabilities["extensions"] : JsonValue::object();
}

}  // namespace

// ---------------------------------------------------------------------------
// F1-02 client-wide declarations
// ---------------------------------------------------------------------------

TEST_CASE("F1-02: a declared extension travels in every stateless request and in legacy initialize", "[ext][ext_framework][F1-P-022]")
{
  const auto script = std::make_shared<PeerScript>();
  const auto declare = [](mcp::client::Client &client) -> void { client.declareExtension(std::string(kExtensionId), settingsWithRevision(std::nullopt)); };

  ClientHarness modern = makeHarness(Mode::kStateless, script, declare);
  static_cast<void>(modern.client->sendRequest("custom/ping", JsonValue::object()).get());
  const auto modernRequests = modern.transport->requestsFor("custom/ping");
  REQUIRE(modernRequests.size() == 1);
  const JsonValue declared = declaredExtensionsOf(modernRequests.front(), /*modern=*/true);
  REQUIRE(declared[std::string(kExtensionId)]["mimeTypes"][0].as<std::string>() == "text/html");
  modern.client->stop();

  ClientHarness legacy = makeHarness(Mode::kLegacy, script, declare);
  const auto initializeRequests = legacy.transport->requestsFor("initialize");
  REQUIRE(initializeRequests.size() == 1);
  REQUIRE(declaredExtensionsOf(initializeRequests.front(), /*modern=*/false).contains(kExtensionId));
  legacy.client->stop();
}

TEST_CASE("F1-02: an undeclared or withdrawn extension is absent from requests", "[ext][ext_framework][F1-N-022]")
{
  const auto script = std::make_shared<PeerScript>();
  ClientHarness harness = makeHarness(Mode::kStateless, script);
  REQUIRE_THROWS_AS(harness.client->declareExtension("no-prefix"), std::invalid_argument);

  static_cast<void>(harness.client->sendRequest("custom/ping", JsonValue::object()).get());
  harness.client->declareExtension(std::string(kExtensionId));
  REQUIRE(harness.client->withdrawExtension(kExtensionId));
  REQUIRE_FALSE(harness.client->withdrawExtension(kExtensionId));
  static_cast<void>(harness.client->sendRequest("custom/ping", JsonValue::object()).get());

  const auto requests = harness.transport->requestsFor("custom/ping");
  REQUIRE(requests.size() == 2);
  for (const auto &request : requests)
  {
    REQUIRE_FALSE(declaredExtensionsOf(request, /*modern=*/true).contains(kExtensionId));
  }
  harness.client->stop();
}

namespace
{

/// A configuration that sets clientInfo, declares a second extension and
/// declares kExtensionId again with other settings.
auto replacementConfiguration() -> mcp::client::ClientInitializeConfiguration
{
  mcp::lifecycle::session::ClientCapabilities capabilities;
  capabilities.setExtension("com.example/other");
  JsonValue conflicting = JsonValue::object();
  conflicting["mimeTypes"] = JsonValue::array();
  conflicting["mimeTypes"].push_back("text/plain");
  capabilities.setExtension(std::string(kExtensionId), std::move(conflicting));

  mcp::client::ClientInitializeConfiguration configuration;
  configuration.clientInfo = mcp::lifecycle::session::Implementation("configured-client", "2.0.0");
  configuration.capabilities = std::move(capabilities);
  return configuration;
}

}  // namespace

TEST_CASE("F1-02: declarations made with declareExtension survive a later setInitializeConfiguration", "[ext][ext_framework][F1-P-023]")
{
  const auto script = std::make_shared<PeerScript>();
  const auto declareThenConfigure = [](mcp::client::Client &client) -> void
  {
    client.declareExtension(std::string(kExtensionId), settingsWithRevision(std::nullopt));
    mcp::ext::apps::declareAppsSupport(client);
    client.setInitializeConfiguration(replacementConfiguration());
  };

  ClientHarness modern = makeHarness(Mode::kStateless, script, declareThenConfigure);
  static_cast<void>(modern.client->sendRequest("custom/ping", JsonValue::object()).get());
  const auto modernRequests = modern.transport->requestsFor("custom/ping");
  REQUIRE(modernRequests.size() == 1);
  const JsonValue declared = declaredExtensionsOf(modernRequests.front(), /*modern=*/true);
  // The declareExtension settings win over the configuration's entry for the same id.
  REQUIRE(declared[std::string(kExtensionId)]["mimeTypes"].size() == 1);
  REQUIRE(declared[std::string(kExtensionId)]["mimeTypes"][0].as<std::string>() == "text/html");
  REQUIRE(declared[std::string(mcp::ext::apps::kExtensionId)]["mimeTypes"][0].as<std::string>() == mcp::ext::apps::kMimeType);
  REQUIRE(declared.contains("com.example/other"));
  // The rest of the configuration took effect.
  REQUIRE(modernRequests.front().params.value()["_meta"][std::string(mcp::sdk::kMetaClientInfoKey)]["name"].as<std::string>() == "configured-client");
  const auto configured = modern.client->initializeConfiguration().capabilities;
  REQUIRE(configured.has_value());
  REQUIRE(configured->extensionSettings(kExtensionId).value()["mimeTypes"][0].as<std::string>() == "text/html");
  modern.client->stop();

  // Legacy initialize, and a configuration without any capabilities: the
  // declarations are still sent.
  const auto declareThenConfigureBare = [](mcp::client::Client &client) -> void
  {
    client.declareExtension(std::string(kExtensionId));
    mcp::client::ClientInitializeConfiguration configuration;
    configuration.clientInfo = mcp::lifecycle::session::Implementation("bare-client", "1.0.0");
    client.setInitializeConfiguration(configuration);
  };
  ClientHarness legacy = makeHarness(Mode::kLegacy, script, declareThenConfigureBare);
  const auto initializeRequests = legacy.transport->requestsFor("initialize");
  REQUIRE(initializeRequests.size() == 1);
  REQUIRE(declaredExtensionsOf(initializeRequests.front(), /*modern=*/false).contains(kExtensionId));
  REQUIRE(initializeRequests.front().params.value()["clientInfo"]["name"].as<std::string>() == "bare-client");
  legacy.client->stop();
}

TEST_CASE("F1-02: a withdrawn declaration stays absent across setInitializeConfiguration", "[ext][ext_framework][F1-N-023]")
{
  const auto script = std::make_shared<PeerScript>();
  const auto declareConfigureWithdraw = [](mcp::client::Client &client) -> void
  {
    client.declareExtension(std::string(kExtensionId));
    mcp::ext::apps::declareAppsSupport(client);
    client.setInitializeConfiguration(mcp::client::ClientInitializeConfiguration {});
    // Withdrawing after the configuration was replaced removes the declaration.
    REQUIRE(client.withdrawExtension(kExtensionId));
    REQUIRE(client.withdrawExtension(mcp::ext::apps::kExtensionId));
    REQUIRE_FALSE(client.withdrawExtension(kExtensionId));
    // A later configuration does not bring a withdrawn declaration back.
    client.setInitializeConfiguration(mcp::client::ClientInitializeConfiguration {});
  };

  ClientHarness harness = makeHarness(Mode::kStateless, script, declareConfigureWithdraw);
  static_cast<void>(harness.client->sendRequest("custom/ping", JsonValue::object()).get());
  const auto requests = harness.transport->requestsFor("custom/ping");
  REQUIRE(requests.size() == 1);
  const JsonValue declared = declaredExtensionsOf(requests.front(), /*modern=*/true);
  REQUIRE_FALSE(declared.contains(kExtensionId));
  REQUIRE_FALSE(declared.contains(mcp::ext::apps::kExtensionId));
  const auto configured = harness.client->initializeConfiguration().capabilities;
  const bool stillConfigured = configured.has_value() && configured->hasExtension(kExtensionId);
  REQUIRE_FALSE(stillConfigured);
  harness.client->stop();
}

// ---------------------------------------------------------------------------
// F1-09 typed access to advertised extensions, F1-08 on the client
// ---------------------------------------------------------------------------

TEST_CASE("F1-09: the client reads the server's advertised extensions in stateless and legacy mode", "[ext][ext_framework][F1-P-090]")
{
  const auto script = std::make_shared<PeerScript>();
  script->advertisedExtensions = extensionsWith(kExtensionId, settingsWithRevision(std::nullopt));

  for (const Mode mode : {Mode::kStateless, Mode::kLegacy})
  {
    ClientHarness harness = makeHarness(mode, script);
    REQUIRE(harness.client->serverSupportsExtension(kExtensionId));
    const std::optional<JsonValue> settings = harness.client->serverExtensionSettings(kExtensionId);
    REQUIRE(settings.has_value());
    REQUIRE((*settings)["mimeTypes"][0].as<std::string>() == "text/html");
    REQUIRE(harness.client->serverExtensions().size() == 1);
    harness.client->stop();
  }
}

TEST_CASE("F1-09: a server that advertises nothing exposes no extension", "[ext][ext_framework][F1-N-090]")
{
  auto unconnected = mcp::client::Client::create();
  REQUIRE(unconnected->serverExtensions().empty());
  REQUIRE_FALSE(unconnected->serverSupportsExtension(kExtensionId));

  const auto script = std::make_shared<PeerScript>();
  for (const Mode mode : {Mode::kStateless, Mode::kLegacy})
  {
    ClientHarness harness = makeHarness(mode, script);
    REQUIRE(harness.client->serverExtensions().empty());
    REQUIRE_FALSE(harness.client->serverSupportsExtension(kExtensionId));
    REQUIRE_FALSE(harness.client->serverExtensionSettings(kExtensionId).has_value());
    harness.client->stop();
  }
}

TEST_CASE("F1-08: the client accepts an advertised revision it knows", "[ext][ext_framework][F1-P-081]")
{
  const auto script = std::make_shared<PeerScript>();
  script->advertisedExtensions = extensionsWith(kExtensionId, settingsWithRevision("2"));
  const auto knowsRevisionTwo = [](mcp::client::Client &client) -> void
  {
    mcp::ext::ExtensionDescriptor descriptor;
    descriptor.id = std::string(kExtensionId);
    descriptor.knownRevisions = {"2"};
    client.extensionRegistry().registerExtension(descriptor);
  };

  for (const Mode mode : {Mode::kStateless, Mode::kLegacy})
  {
    ClientHarness harness = makeHarness(mode, script, knowsRevisionTwo);
    REQUIRE(harness.client->serverSupportsExtension(kExtensionId));
    REQUIRE(harness.client->serverExtensionSettings(kExtensionId).value()["revision"].as<std::string>() == "2");
    harness.client->stop();
  }
}

TEST_CASE("F1-08: an unknown revision or malformed entry means the extension is not enabled", "[ext][ext_framework][F1-N-081]")
{
  const auto script = std::make_shared<PeerScript>();
  JsonValue advertised = extensionsWith(kExtensionId, settingsWithRevision("9"));
  advertised["no-prefix"] = JsonValue::object();
  advertised["com.example/flag"] = true;
  script->advertisedExtensions = advertised;

  for (const Mode mode : {Mode::kStateless, Mode::kLegacy})
  {
    ClientHarness harness = makeHarness(mode, script);
    REQUIRE_FALSE(harness.client->serverSupportsExtension(kExtensionId));
    REQUIRE_FALSE(harness.client->serverSupportsExtension("com.example/flag"));
    REQUIRE(harness.client->serverExtensions().empty());
    harness.client->stop();
  }
}

// ---------------------------------------------------------------------------
// F1-07 extensible resultType
// ---------------------------------------------------------------------------

TEST_CASE("F1-07: a registered and negotiated extension resultType is accepted and surfaced raw", "[ext][ext_framework][F1-P-070]")
{
  const auto script = std::make_shared<PeerScript>();
  script->advertisedExtensions = extensionsWith(kExtensionId, JsonValue::object());
  script->toolResult = deferredToolResult();

  ClientHarness harness = makeHarness(Mode::kStateless,
                                      script,
                                      [](mcp::client::Client &client) -> void
                                      {
                                        registerDeferredResultType(client);
                                        client.declareExtension(std::string(kExtensionId));
                                      });

  const auto result = harness.client->callTool("deferred");
  REQUIRE(result.resultType == kExtensionResultType);
  REQUIRE(result.structuredContent.has_value());
  REQUIRE((*result.structuredContent)["deferredId"].as<std::string>() == "d-1");
  REQUIRE(harness.client->validateResultType("tools/call", deferredToolResult()) == kExtensionResultType);
  harness.client->stop();
}

TEST_CASE("F1-07: unregistered, unnegotiated or misplaced resultType values stay invalid", "[ext][ext_framework][F1-N-070]")
{
  const auto advertising = std::make_shared<PeerScript>();
  advertising->advertisedExtensions = extensionsWith(kExtensionId, JsonValue::object());
  advertising->toolResult = deferredToolResult();

  SECTION("not registered")
  {
    ClientHarness harness = makeHarness(Mode::kStateless, advertising, [](mcp::client::Client &client) -> void { client.declareExtension(std::string(kExtensionId)); });
    REQUIRE_THROWS_WITH(harness.client->callTool("deferred"), Catch::Matchers::ContainsSubstring("unrecognized resultType"));
    harness.client->stop();
  }

  SECTION("server does not advertise the extension")
  {
    const auto silent = std::make_shared<PeerScript>();
    silent->toolResult = deferredToolResult();
    ClientHarness harness = makeHarness(Mode::kStateless,
                                        silent,
                                        [](mcp::client::Client &client) -> void
                                        {
                                          registerDeferredResultType(client);
                                          client.declareExtension(std::string(kExtensionId));
                                        });
    REQUIRE_THROWS_WITH(harness.client->callTool("deferred"), Catch::Matchers::ContainsSubstring("unrecognized resultType"));
    harness.client->stop();
  }

  SECTION("client did not declare the extension")
  {
    ClientHarness harness = makeHarness(Mode::kStateless, advertising, [](mcp::client::Client &client) -> void { registerDeferredResultType(client); });
    REQUIRE_THROWS_WITH(harness.client->callTool("deferred"), Catch::Matchers::ContainsSubstring("unrecognized resultType"));
    harness.client->stop();
  }

  SECTION("registered for another method")
  {
    ClientHarness harness = makeHarness(Mode::kStateless,
                                        advertising,
                                        [](mcp::client::Client &client) -> void
                                        {
                                          registerDeferredResultType(client);
                                          client.declareExtension(std::string(kExtensionId));
                                        });
    REQUIRE_THROWS_AS(harness.client->validateResultType("prompts/get", deferredToolResult()), std::runtime_error);
    JsonValue core = JsonValue::object();
    core["resultType"] = "complete";
    REQUIRE(harness.client->validateResultType("prompts/get", core) == "complete");
    harness.client->stop();
  }

  SECTION("core values cannot be registered")
  {
    auto client = mcp::client::Client::create();
    mcp::ext::ExtensionDescriptor descriptor;
    descriptor.id = std::string(kExtensionId);
    descriptor.resultTypes.push_back(mcp::ext::ResultTypeMapping {"complete", {"tools/call"}});
    REQUIRE_THROWS_AS(client->extensionRegistry().registerExtension(descriptor), std::invalid_argument);
  }
}

// ---------------------------------------------------------------------------
// F1-04 client emission of extension Mcp-Name headers
// ---------------------------------------------------------------------------

namespace
{

struct RecordedHeaders
{
  std::mutex mutex;
  std::vector<std::pair<std::string, mcp::transport::http::HeaderList>> postsByMethod;
};

/// Real HTTP round trip: Client::connectHttp -> HttpServerRuntime that records
/// request headers and answers through a scripted StreamableHttpServer.
struct RecordingHttpPeer
{
  std::shared_ptr<RecordedHeaders> recorded = std::make_shared<RecordedHeaders>();
  std::shared_ptr<mcp::transport::http::StreamableHttpServer> streamable = std::make_shared<mcp::transport::http::StreamableHttpServer>();
  std::unique_ptr<mcp::transport::http::HttpServerRuntime> runtime;

  RecordingHttpPeer()
  {
    streamable->setRequestHandler(
      [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp::transport::http::StreamableRequestResult
      {
        mcp::transport::http::StreamableRequestResult result;
        JsonValue body = JsonValue::object();
        body["resultType"] = "complete";
        if (request.method == "server/discover")
        {
          body["supportedVersions"] = JsonValue::array();
          body["supportedVersions"].push_back(std::string(kModernVersion));
          body["capabilities"] = JsonValue::object();
        }
        result.response = makeSuccess(request.id, std::move(body));
        return result;
      });

    mcp::transport::http::HttpServerOptions options;
    options.endpoint.path = "/mcp";
    options.endpoint.bindAddress = "127.0.0.1";
    options.endpoint.bindLocalhostOnly = true;
    options.endpoint.port = 0;
    runtime = std::make_unique<mcp::transport::http::HttpServerRuntime>(options);
    runtime->setRequestHandler(
      [recorded = recorded, streamable = streamable](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse
      {
        const std::optional<std::string> method = mcp::transport::http::getHeader(request.headers, mcp::transport::http::kHeaderMcpMethod);
        {
          const std::scoped_lock lock(recorded->mutex);
          recorded->postsByMethod.emplace_back(method.value_or(""), request.headers);
        }
        return streamable->handleRequest(request);
      });
    runtime->start();
  }

  RecordingHttpPeer(const RecordingHttpPeer &) = delete;
  RecordingHttpPeer(RecordingHttpPeer &&) = delete;
  auto operator=(const RecordingHttpPeer &) -> RecordingHttpPeer & = delete;
  auto operator=(RecordingHttpPeer &&) -> RecordingHttpPeer & = delete;

  ~RecordingHttpPeer() { runtime->stop(); }

  [[nodiscard]] auto url() const -> std::string { return "http://127.0.0.1:" + std::to_string(runtime->localPort()) + "/mcp"; }

  [[nodiscard]] auto mcpNameFor(std::string_view method) const -> std::optional<std::string>
  {
    const std::scoped_lock lock(recorded->mutex);
    for (const auto &[recordedMethod, headers] : recorded->postsByMethod)
    {
      if (recordedMethod == method)
      {
        return mcp::transport::http::getHeader(headers, mcp::transport::http::kHeaderMcpName);
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] auto sawMethod(std::string_view method) const -> bool
  {
    const std::scoped_lock lock(recorded->mutex);
    for (const auto &entry : recorded->postsByMethod)
    {
      if (entry.first == method)
      {
        return true;
      }
    }
    return false;
  }
};

auto connectClient(const RecordingHttpPeer &peer, bool registerMapping) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  if (registerMapping)
  {
    mcp::ext::ExtensionDescriptor descriptor;
    descriptor.id = std::string(kExtensionId);
    descriptor.methods = {std::string(kExtensionMethod)};
    descriptor.mcpNameMappings = {mcp::ext::McpNameMapping {std::string(kExtensionMethod), "widgetId"}};
    client->extensionRegistry().registerExtension(descriptor);
  }

  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = peer.url();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client->connectHttp(options);
  client->start();
  return client;
}

}  // namespace

TEST_CASE("F1-04: the client emits Mcp-Name for a registered extension method", "[ext][ext_framework][F1-P-040]")
{
  const RecordingHttpPeer peer;
  auto client = connectClient(peer, /*registerMapping=*/true);

  JsonValue params = JsonValue::object();
  params["widgetId"] = "w-1";
  const mcp::jsonrpc::Response plain = client->sendRequest(std::string(kExtensionMethod), params).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(plain));
  REQUIRE(peer.mcpNameFor(kExtensionMethod) == std::optional<std::string>("w-1"));
  client->stop();

  // Non-ASCII values use the Base64 sentinel encoding.
  const RecordingHttpPeer encodedPeer;
  auto encodedClient = connectClient(encodedPeer, /*registerMapping=*/true);
  params["widgetId"] = "w\xC3\xA9";
  static_cast<void>(encodedClient->sendRequest(std::string(kExtensionMethod), params).get());
  const std::optional<std::string> encoded = encodedPeer.mcpNameFor(kExtensionMethod);
  REQUIRE(encoded.has_value());
  REQUIRE(encoded->rfind("=?base64?", 0) == 0);
  REQUIRE(mcp::transport::http::decodeMcpHeaderValue(*encoded) == std::optional<std::string>("w\xC3\xA9"));
  encodedClient->stop();
}

TEST_CASE("F1-04: without a registered mapping no Mcp-Name is emitted for an extension method", "[ext][ext_framework][F1-N-040]")
{
  const RecordingHttpPeer peer;
  auto client = connectClient(peer, /*registerMapping=*/false);

  JsonValue params = JsonValue::object();
  params["widgetId"] = "w-1";
  static_cast<void>(client->sendRequest(std::string(kExtensionMethod), params).get());
  REQUIRE(peer.sawMethod(kExtensionMethod));
  REQUIRE_FALSE(peer.mcpNameFor(kExtensionMethod).has_value());
  client->stop();
}

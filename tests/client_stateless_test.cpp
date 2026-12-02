// Focused tests for the 2026-07-28 stateless client core:
// revision-aware mode, per-request _meta, server/discover probe and fallback,
// -32022 soft handling, resultType enforcement, x-mcp-header tools/list
// filtering, and the MRTR round driver.
//
// The tests run against a scripted in-memory transport (no real I/O). Legacy
// behavior (initialize handshake, no _meta) remains covered by client_test.cpp.
//
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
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
#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/success_response.hpp>
#include <mcp/lifecycle/session/lifecycle_error.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/http/header.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/http_server_options.hpp>
#include <mcp/transport/http/http_server_runtime.hpp>
#include <mcp/transport/http/http_status_error.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/http/streamable_http_server.hpp>

namespace
{

constexpr std::string_view kServerName = "stateless-test-server";
constexpr std::string_view kServerVersion = "1.2.3";

auto makeModernMeta(const mcp::jsonrpc::JsonValue &_meta) -> bool
{
  return _meta.is_object() && _meta.contains(mcp::sdk::kMetaProtocolVersionKey) && _meta.contains(mcp::sdk::kMetaClientCapabilitiesKey);
}

auto requestMethod(const mcp::jsonrpc::Message &message) -> std::optional<std::string>
{
  if (std::holds_alternative<mcp::jsonrpc::Request>(message))
  {
    return std::get<mcp::jsonrpc::Request>(message).method;
  }

  if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
  {
    return std::get<mcp::jsonrpc::Notification>(message).method;
  }

  return std::nullopt;
}

auto requestParams(const mcp::jsonrpc::Message &message) -> const mcp::jsonrpc::JsonValue *
{
  if (std::holds_alternative<mcp::jsonrpc::Request>(message))
  {
    const auto &request = std::get<mcp::jsonrpc::Request>(message);
    return request.params.has_value() ? &*request.params : nullptr;
  }

  return nullptr;
}

auto makeDiscoverResult(mcp::jsonrpc::JsonValue _meta) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  result["resultType"] = mcp::sdk::kResultTypeComplete;
  mcp::jsonrpc::JsonValue versions = mcp::jsonrpc::JsonValue::array();
  versions.push_back(mcp::sdk::kProtocolVersion20260728);
  versions.push_back(mcp::sdk::kProtocolVersion20251125);
  result["supportedVersions"] = std::move(versions);
  mcp::jsonrpc::JsonValue capabilities = mcp::jsonrpc::JsonValue::object();
  capabilities["tools"] = mcp::jsonrpc::JsonValue::object();
  result["capabilities"] = std::move(capabilities);
  mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
  serverInfo["name"] = kServerName;
  serverInfo["version"] = kServerVersion;
  _meta[mcp::sdk::kMetaServerInfoKey] = std::move(serverInfo);
  result["_meta"] = std::move(_meta);
  return result;
}

auto makeSuccessResponse(const mcp::jsonrpc::RequestId &id, mcp::jsonrpc::JsonValue result) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return mcp::jsonrpc::Response {std::move(response)};
}

auto makeErrorResponse(const mcp::jsonrpc::RequestId &id, std::int32_t code, std::string message, mcp::jsonrpc::JsonValue data = mcp::jsonrpc::JsonValue::object())
  -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::ErrorResponse response;
  response.id = id;
  response.error.code = code;
  response.error.message = std::move(message);
  if (data.is_object() && !data.empty())
  {
    response.error.data = std::move(data);
  }

  return mcp::jsonrpc::Response {std::move(response)};
}

/**
 * @brief Scripted in-memory transport for stateless client tests.
 *
 * Each test installs a responder that maps a request method to a response
 * (built from the request id). Every outbound message is recorded so tests
 * can assert self-describing _meta and initialize-free traffic.
 */
class ScriptedTransport final : public mcp::transport::Transport
{
public:
  using Responder = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;

  explicit ScriptedTransport(std::weak_ptr<mcp::client::Client> client)
    : client_(std::move(client))
  {
  }

  auto setResponder(Responder responder) -> void
  {
    const std::scoped_lock lock(mutex_);
    responder_ = std::move(responder);
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> session) -> void override
  {
    const std::scoped_lock lock(mutex_);
    attachedSession_ = std::move(session);
  }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    running_ = true;
  }

  auto stop() -> void override
  {
    const std::scoped_lock lock(mutex_);
    running_ = false;
  }

  auto isRunning() const noexcept -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return running_;
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    Responder responder;
    {
      const std::scoped_lock lock(mutex_);
      if (!running_)
      {
        throw std::runtime_error("ScriptedTransport must be running before send().");
      }

      messages_.push_back(message);
      responder = responder_;
    }

    if (std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      if (!responder)
      {
        return;
      }

      const auto response = responder(request);
      if (!response.has_value())
      {
        return;
      }

      if (const auto client = client_.lock())
      {
        std::visit([&client](const auto &typedResponse) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typedResponse}); }, *response);
      }
    }
  }

  [[nodiscard]] auto messages() const -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<mcp::client::Client> client_;
  std::weak_ptr<mcp::lifecycle::Session> attachedSession_;
  bool running_ = false;
  std::vector<mcp::jsonrpc::Message> messages_;
  Responder responder_;
};

auto containsMethod(const std::vector<mcp::jsonrpc::Message> &messages, std::string_view method) -> bool
{
  for (const auto &message : messages)
  {
    const auto candidate = requestMethod(message);
    if (candidate.has_value() && *candidate == method)
    {
      return true;
    }
  }

  return false;
}

}  // namespace

using mcp::client::Client;
using mcp::client::ClientProtocolMode;
using mcp::client::kStatelessProtocolVersion;

TEST_CASE("stateless client: configured modern client sends self-describing requests without initialize", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (request.method == "tools/list")
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        result["tools"] = mcp::jsonrpc::JsonValue::array();
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";
        mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
        serverInfo["name"] = kServerName;
        serverInfo["version"] = kServerVersion;
        meta[mcp::sdk::kMetaServerInfoKey] = std::move(serverInfo);
        result["_meta"] = std::move(meta);
        return makeSuccessResponse(request.id, std::move(result));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  const auto tools = client->listTools();
  REQUIRE(tools.tools.empty());
  REQUIRE(tools.resultType == mcp::sdk::kResultTypeComplete);
  REQUIRE(tools.serverInfo.has_value());
  REQUIRE(tools.serverInfo->name() == kServerName);

  const auto messages = transport->messages();
  // The modern client never sends initialize/initialized.
  REQUIRE_FALSE(containsMethod(messages, "initialize"));
  REQUIRE_FALSE(containsMethod(messages, "notifications/initialized"));
  // A probe precedes the first ordinary request.
  REQUIRE(containsMethod(messages, "server/discover"));
  REQUIRE(containsMethod(messages, "tools/list"));

  // Every request is self-describing: _meta carries version + capabilities.
  for (const auto &message : messages)
  {
    const auto method = requestMethod(message);
    if (!method.has_value())
    {
      continue;
    }

    const auto *params = requestParams(message);
    REQUIRE(params != nullptr);
    REQUIRE((*params).contains("_meta"));
    const auto &meta = (*params)["_meta"];
    REQUIRE(makeModernMeta(meta));
    if (*method != "server/discover")
    {
      REQUIRE(meta[mcp::sdk::kMetaProtocolVersionKey].as<std::string>() == std::string(kStatelessProtocolVersion));
    }
  }

  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  REQUIRE(client->selectedProtocolVersion().has_value());
}

TEST_CASE("stateless client: configuration protocolVersion 2026-07-28 selects stateless mode", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = std::string(kStatelessProtocolVersion);
  client->setInitializeConfiguration(configuration);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  REQUIRE(client->protocolMode() == ClientProtocolMode::kStateless);
  static_cast<void>(client->discover());
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
}

TEST_CASE("stateless client: typed server/discover returns versions, capabilities and serverInfo", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  const auto discovered = client->discover();
  REQUIRE(discovered.supportedVersions.size() == 2);
  REQUIRE(discovered.supportedVersions[0] == std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE(discovered.capabilities.hasCapability("tools"));
  REQUIRE(discovered.serverInfo.has_value());
  REQUIRE(discovered.serverInfo->name() == kServerName);
  REQUIRE(discovered.resultType == mcp::sdk::kResultTypeComplete);
  // Mutual version selection keeps the newest mutually supported revision.
  REQUIRE(client->selectedProtocolVersion().has_value());
  REQUIRE(*client->selectedProtocolVersion() == mcp::sdk::kProtocolVersion20260728);
}

TEST_CASE("stateless client: -32022 on discover retries with a mutual version without corrupting lifecycle", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  std::atomic<int> discoverCalls {0};
  transport->setResponder(
    [&discoverCalls](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        ++discoverCalls;
        if (discoverCalls.load() == 1)
        {
          // Modern server that does not support the requested version.
          mcp::jsonrpc::JsonValue data = mcp::jsonrpc::JsonValue::object();
          mcp::jsonrpc::JsonValue supported = mcp::jsonrpc::JsonValue::array();
          supported.push_back(mcp::sdk::kProtocolVersion20251125);
          data["supported"] = std::move(supported);
          data["requested"] = mcp::sdk::kProtocolVersion20260728;
          return makeErrorResponse(request.id, mcp::client::kUnsupportedProtocolVersionErrorCode, "Unsupported protocol version", std::move(data));
        }

        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (request.method == "tools/list")
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        result["tools"] = mcp::jsonrpc::JsonValue::array();
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";
        return makeSuccessResponse(request.id, std::move(result));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  // The probe retries with the mutual version; no exception, mode stays
  // stateless, and the subsequent request carries the retried version.
  const auto tools = client->listTools();
  REQUIRE(tools.tools.empty());
  REQUIRE(discoverCalls.load() == 2);
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

  const auto messages = transport->messages();
  bool foundToolsList = false;
  for (const auto &message : messages)
  {
    const auto method = requestMethod(message);
    if (!method.has_value() || *method != "tools/list")
    {
      continue;
    }

    const auto *params = requestParams(message);
    REQUIRE(params != nullptr);
    REQUIRE((*params).contains("_meta"));
    REQUIRE((*params)["_meta"][mcp::sdk::kMetaProtocolVersionKey].as<std::string>() == std::string(mcp::sdk::kProtocolVersion20251125));
    foundToolsList = true;
  }

  REQUIRE(foundToolsList);
}

TEST_CASE("stateless client: legacy peer falls back to initialize semantics without corrupting lifecycle", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        // Legacy server: unknown method.
        return makeErrorResponse(request.id, static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kMethodNotFound), "Method not found");
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  // The probe fails with a non-modern error: the client falls back to legacy
  // mode, where ordinary requests still require the initialize handshake.
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);
  REQUIRE_THROWS_AS(client->listTools(), mcp::lifecycle::session::LifecycleError);
  // A subsequent explicit legacy initialize flows normally (no _meta).
  REQUIRE_NOTHROW(static_cast<void>(client->initialize()));
}

TEST_CASE("stateless client: modern results enforce resultType; legacy omission remains accepted", "[client][stateless]")
{
  auto makeListToolsResult = []() -> mcp::jsonrpc::JsonValue
  {
    mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
    result["tools"] = mcp::jsonrpc::JsonValue::array();
    result["ttlMs"] = std::int64_t {0};
    result["cacheScope"] = "private";
    return result;
  };

  SECTION("modern mode rejects a result without resultType")
  {
    auto client = Client::create();
    auto transport = std::make_shared<ScriptedTransport>(client);
    client->setProtocolMode(ClientProtocolMode::kStateless);
    transport->setResponder(
      [&makeListToolsResult](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
      {
        if (request.method == "server/discover")
        {
          const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
          return makeSuccessResponse(request.id, makeDiscoverResult(meta));
        }

        if (request.method == "tools/list")
        {
          return makeSuccessResponse(request.id, makeListToolsResult());
        }

        return std::nullopt;
      });

    client->attachTransport(transport);
    client->start();

    REQUIRE_THROWS_WITH(client->listTools(), Catch::Matchers::ContainsSubstring("resultType"));
  }

  SECTION("legacy mode accepts the same result with resultType defaulting to complete")
  {
    auto client = Client::create();
    auto transport = std::make_shared<ScriptedTransport>(client);
    transport->setResponder(
      [&makeListToolsResult](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
      {
        if (request.method == "initialize")
        {
          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
          result["protocolVersion"] = mcp::sdk::kProtocolVersion20251125;
          mcp::jsonrpc::JsonValue capabilities = mcp::jsonrpc::JsonValue::object();
          capabilities["tools"] = mcp::jsonrpc::JsonValue::object();
          result["capabilities"] = std::move(capabilities);
          mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
          serverInfo["name"] = kServerName;
          serverInfo["version"] = kServerVersion;
          result["serverInfo"] = std::move(serverInfo);
          return makeSuccessResponse(request.id, std::move(result));
        }

        if (request.method == "tools/list")
        {
          return makeSuccessResponse(request.id, makeListToolsResult());
        }

        return std::nullopt;
      });

    client->attachTransport(transport);
    client->start();

    static_cast<void>(client->initialize().get());
    const auto tools = client->listTools();
    REQUIRE(tools.tools.empty());
    REQUIRE(tools.resultType == mcp::sdk::kResultTypeComplete);
  }
}

TEST_CASE("stateless client: tools/list excludes tools with invalid x-mcp-header annotations", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (request.method == "tools/list")
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";

        // Valid tool: string param annotated with x-mcp-header.
        mcp::jsonrpc::JsonValue validTool = mcp::jsonrpc::JsonValue::object();
        validTool["name"] = "valid";
        mcp::jsonrpc::JsonValue validSchema = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue validProperties = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue textParam = mcp::jsonrpc::JsonValue::object();
        textParam["type"] = "string";
        textParam["x-mcp-header"] = "text-param";
        validProperties["textParam"] = std::move(textParam);
        validSchema["type"] = "object";
        validSchema["properties"] = std::move(validProperties);
        validTool["inputSchema"] = std::move(validSchema);

        // Invalid tool: number-typed param cannot be mirrored into a header.
        mcp::jsonrpc::JsonValue invalidTool = mcp::jsonrpc::JsonValue::object();
        invalidTool["name"] = "invalid";
        mcp::jsonrpc::JsonValue invalidSchema = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue invalidProperties = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue ratioParam = mcp::jsonrpc::JsonValue::object();
        ratioParam["type"] = "number";
        ratioParam["x-mcp-header"] = "ratio";
        invalidProperties["ratio"] = std::move(ratioParam);
        invalidSchema["type"] = "object";
        invalidSchema["properties"] = std::move(invalidProperties);
        invalidTool["inputSchema"] = std::move(invalidSchema);

        mcp::jsonrpc::JsonValue tools = mcp::jsonrpc::JsonValue::array();
        tools.push_back(std::move(validTool));
        tools.push_back(std::move(invalidTool));
        result["tools"] = std::move(tools);
        return makeSuccessResponse(request.id, std::move(result));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  const auto tools = client->listTools();
  REQUIRE(tools.tools.size() == 1);
  REQUIRE(tools.tools[0].name == "valid");
}

TEST_CASE("stateless client: generic sendRequest accepts an x-mcp-header parameter schema", "[client][stateless][headers]")
{
  auto client = Client::create();
  std::mutex headerMutex;
  std::optional<std::string> mirroredRegion;

  mcp::transport::http::StreamableHttpClientOptions httpOptions;
  httpOptions.endpointUrl = "http://localhost/mcp";
  client->setProtocolMode(ClientProtocolMode::kStateless);
  client->connectHttp(std::move(httpOptions),
                      [&headerMutex, &mirroredRegion](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse
                      {
                        const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(request.body);
                        const auto &wireRequest = std::get<mcp::jsonrpc::Request>(message);
                        if (wireRequest.method == "custom/run")
                        {
                          const std::scoped_lock lock(headerMutex);
                          mirroredRegion = mcp::transport::http::getHeader(request.headers, "Mcp-Param-Region");
                        }

                        mcp::jsonrpc::SuccessResponse response;
                        response.id = wireRequest.id;
                        response.result = wireRequest.method == "server/discover" ? makeDiscoverResult((*wireRequest.params)["_meta"]) : mcp::jsonrpc::JsonValue::object();
                        if (wireRequest.method != "server/discover")
                        {
                          response.result["resultType"] = mcp::sdk::kResultTypeComplete;
                        }

                        mcp::transport::http::ServerResponse httpResponse;
                        httpResponse.statusCode = 200;
                        mcp::transport::http::setHeader(httpResponse.headers, mcp::transport::http::kHeaderContentType, "application/json");
                        httpResponse.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(response)});
                        return httpResponse;
                      });
  client->start();

  mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
  schema["type"] = "object";
  schema["properties"] = mcp::jsonrpc::JsonValue::object();
  schema["properties"]["region"] = mcp::jsonrpc::JsonValue::object();
  schema["properties"]["region"]["type"] = "string";
  schema["properties"]["region"]["x-mcp-header"] = "Region";

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["region"] = "eu-west-1";
  mcp::lifecycle::session::RequestOptions options;
  options.inputSchema = std::move(schema);
  const mcp::jsonrpc::Response response = client->sendRequest("custom/run", std::move(params), std::move(options)).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

  const std::scoped_lock lock(headerMutex);
  REQUIRE(mirroredRegion == std::optional<std::string>("eu-west-1"));
}

TEST_CASE("stateless client: MRTR round retries input_required with requestState and a fresh wire id", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (request.method == "tools/call")
      {
        const bool isRetry = request.params.has_value() && (*request.params).contains("requestState");
        if (!isRetry)
        {
          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
          result["resultType"] = mcp::sdk::kResultTypeInputRequired;
          result["requestState"] = "server-state-42";
          result["inputRequests"] = mcp::jsonrpc::JsonValue::object();
          return makeSuccessResponse(request.id, std::move(result));
        }

        REQUIRE((*request.params)["requestState"].as<std::string>() == "server-state-42");
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::array();
        mcp::jsonrpc::JsonValue textBlock = mcp::jsonrpc::JsonValue::object();
        textBlock["type"] = "text";
        textBlock["text"] = "done";
        content.push_back(std::move(textBlock));
        result["content"] = std::move(content);
        return makeSuccessResponse(request.id, std::move(result));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["query"] = "hello";
  const auto result = client->callTool("search", std::move(arguments));
  REQUIRE(result.resultType == mcp::sdk::kResultTypeComplete);
  REQUIRE(result.content.size() == 1);

  // Two wire attempts with distinct ids; the retry echoes requestState.
  const auto messages = transport->messages();
  std::vector<mcp::jsonrpc::RequestId> callIds;
  for (const auto &message : messages)
  {
    if (std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      if (request.method == "tools/call")
      {
        callIds.push_back(request.id);
      }
    }
  }

  REQUIRE(callIds.size() == 2);
  REQUIRE_FALSE(callIds[0] == callIds[1]);
}

TEST_CASE("stateless client: per-request logLevel is emitted in _meta when configured", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        const mcp::jsonrpc::JsonValue meta = request.params.has_value() && (*request.params).contains("_meta") ? (*request.params)["_meta"] : mcp::jsonrpc::JsonValue::object();
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (request.method == "tools/list")
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        result["tools"] = mcp::jsonrpc::JsonValue::array();
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";
        return makeSuccessResponse(request.id, std::move(result));
      }

      return std::nullopt;
    });

  client->attachTransport(transport);
  client->start();

  mcp::lifecycle::session::RequestOptions options;
  options.logLevel = "debug";
  static_cast<void>(client->listTools(std::nullopt, options));

  const auto messages = transport->messages();
  for (const auto &message : messages)
  {
    const auto method = requestMethod(message);
    if (!method.has_value() || *method != "tools/list")
    {
      continue;
    }

    const auto *params = requestParams(message);
    REQUIRE(params != nullptr);
    REQUIRE((*params).contains("_meta"));
    REQUIRE((*params)["_meta"][mcp::sdk::kMetaLogLevelKey].as<std::string>() == "debug");
  }
}

TEST_CASE("stateless client: Mcp-Param headers emitted through Client::connectHttp from recorded tool schemas", "[client][stateless][http]")
{
  // Server-side recording of the raw HTTP request headers so the test asserts
  // the full chain: Client::connectHttp wiring -> headerAnnotationProvider ->
  // transport emission -> server receipt.
  std::mutex headerMutex;
  std::vector<mcp::transport::http::HeaderList> recordedPostHeaders;

  mcp::transport::http::StreamableHttpServer streamableServer;
  streamableServer.setRequestHandler(
    [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp::transport::http::StreamableRequestResult
    {
      mcp::transport::http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();

      if (request.method == "server/discover")
      {
        response.result["resultType"] = mcp::sdk::kResultTypeComplete;
        mcp::jsonrpc::JsonValue versions = mcp::jsonrpc::JsonValue::array();
        versions.push_back(mcp::sdk::kProtocolVersion20260728);
        response.result["supportedVersions"] = std::move(versions);
        mcp::jsonrpc::JsonValue capabilities = mcp::jsonrpc::JsonValue::object();
        capabilities["tools"] = mcp::jsonrpc::JsonValue::object();
        response.result["capabilities"] = std::move(capabilities);
        mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
        serverInfo["name"] = kServerName;
        serverInfo["version"] = kServerVersion;
        response.result["_meta"] = mcp::jsonrpc::JsonValue::object();
        response.result["_meta"][mcp::sdk::kMetaServerInfoKey] = std::move(serverInfo);
      }
      else if (request.method == "tools/list")
      {
        response.result["resultType"] = mcp::sdk::kResultTypeComplete;
        mcp::jsonrpc::JsonValue validTool = mcp::jsonrpc::JsonValue::object();
        validTool["name"] = "search";
        mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue properties = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue queryParam = mcp::jsonrpc::JsonValue::object();
        queryParam["type"] = "string";
        queryParam["x-mcp-header"] = "query";
        properties["query"] = std::move(queryParam);
        schema["type"] = "object";
        schema["properties"] = std::move(properties);
        validTool["inputSchema"] = std::move(schema);
        mcp::jsonrpc::JsonValue tools = mcp::jsonrpc::JsonValue::array();
        tools.push_back(std::move(validTool));
        response.result["tools"] = std::move(tools);
        response.result["ttlMs"] = std::int64_t {0};
        response.result["cacheScope"] = "private";
      }
      else if (request.method == "tools/call")
      {
        response.result["resultType"] = mcp::sdk::kResultTypeComplete;
        mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::array();
        mcp::jsonrpc::JsonValue textBlock = mcp::jsonrpc::JsonValue::object();
        textBlock["type"] = "text";
        textBlock["text"] = "ok";
        content.push_back(std::move(textBlock));
        response.result["content"] = std::move(content);
      }

      result.response = std::move(response);
      return result;
    });

  mcp::transport::http::HttpServerOptions serverOptions;
  serverOptions.endpoint.path = "/mcp";
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.bindLocalhostOnly = true;
  serverOptions.endpoint.port = 0;

  mcp::transport::http::HttpServerRuntime serverRuntime(serverOptions);
  serverRuntime.setRequestHandler(
    [&streamableServer, &headerMutex, &recordedPostHeaders](const mcp::transport::http::ServerRequest &request) -> mcp::transport::http::ServerResponse
    {
      {
        const std::scoped_lock lock(headerMutex);
        recordedPostHeaders.push_back(request.headers);
      }

      return streamableServer.handleRequest(request);
    });
  serverRuntime.start();

  auto client = mcp::client::Client::create();
  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(serverRuntime.localPort()) + "/mcp";
  client->setProtocolMode(ClientProtocolMode::kStateless);
  client->connectHttp(clientOptions);
  client->start();

  const auto tools = client->listTools();
  REQUIRE(tools.tools.size() == 1);
  REQUIRE(tools.tools[0].name == "search");

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["query"] = "hello";
  const auto result = client->callTool("search", std::move(arguments));
  REQUIRE(result.resultType == mcp::sdk::kResultTypeComplete);

  // The tools/call POST carried the mirrored Mcp-Param header.
  bool sawMcpParamHeader = false;
  {
    const std::scoped_lock lock(headerMutex);
    for (const auto &headers : recordedPostHeaders)
    {
      for (const auto &header : headers)
      {
        if (header.name == "Mcp-Param-query")
        {
          REQUIRE(header.value == "hello");
          sawMcpParamHeader = true;
        }
      }
    }
  }

  REQUIRE(sawMcpParamHeader);

  client->stop();
  serverRuntime.stop();
}

// ---------------------------------------------------------------------------
// Authorization failures (HTTP 401/403, token provider errors) are reported to
// the caller and never classify the peer as a legacy server.
// ---------------------------------------------------------------------------

namespace
{

namespace http = mcp::transport::http;

constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusUnauthorized = 401;
constexpr std::uint16_t kStatusForbidden = 403;
constexpr std::uint16_t kStatusNotFound = 404;

/// One POST as the in-process endpoint received it.
struct ReceivedPost
{
  std::string method;
  std::optional<std::string> protocolVersionHeader;
  std::optional<std::string> authorization;
};

/// In-process Streamable HTTP endpoint behind Client::connectHttp. Each POST
/// gets the status `statusFor(method, attempt)` returns (attempt counts the
/// POSTs of that method from 1). A 200 carries a complete 2026-07-28 result;
/// 401 and 403 carry a Bearer challenge.
class ScriptedHttpEndpoint
{
public:
  using StatusPolicy = std::function<std::uint16_t(const std::string &method, std::size_t attempt)>;

  explicit ScriptedHttpEndpoint(StatusPolicy statusFor) { state_->statusFor = std::move(statusFor); }

  [[nodiscard]] auto executor() const -> http::StreamableHttpClient::RequestExecutor
  {
    return [state = state_](const http::ServerRequest &request) -> http::ServerResponse { return state->answer(request); };
  }

  [[nodiscard]] auto posts() const -> std::vector<ReceivedPost>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->posts;
  }

private:
  struct State
  {
    std::mutex mutex;
    StatusPolicy statusFor;
    std::vector<ReceivedPost> posts;

    auto answer(const http::ServerRequest &request) -> http::ServerResponse
    {
      const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
      ReceivedPost post;
      post.method = body["method"].as<std::string>();
      post.protocolVersionHeader = http::getHeader(request.headers, http::kHeaderMcpProtocolVersion);
      post.authorization = http::getHeader(request.headers, http::kHeaderAuthorization);

      std::size_t attempt = 0;
      {
        const std::scoped_lock lock(mutex);
        posts.push_back(post);
        for (const ReceivedPost &earlier : posts)
        {
          attempt += earlier.method == post.method ? 1U : 0U;
        }
      }

      http::ServerResponse response;
      response.statusCode = statusFor(post.method, attempt);
      if (response.statusCode == kStatusUnauthorized)
      {
        http::setHeader(response.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="invalid_token")");
      }
      else if (response.statusCode == kStatusForbidden)
      {
        http::setHeader(response.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope", scope="mcp")");
      }

      if (response.statusCode != kStatusOk)
      {
        return response;
      }

      mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
      if (post.method == "server/discover")
      {
        result = makeDiscoverResult(mcp::jsonrpc::JsonValue::object());
      }
      else
      {
        result["resultType"] = mcp::sdk::kResultTypeComplete;
        result["tools"] = mcp::jsonrpc::JsonValue::array();
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";
      }

      mcp::jsonrpc::JsonValue message = mcp::jsonrpc::JsonValue::object();
      message["jsonrpc"] = "2.0";
      message["id"] = body["id"];
      message["result"] = std::move(result);
      http::setHeader(response.headers, http::kHeaderContentType, "application/json");
      response.body = message.to_string();
      return response;
    }
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// The test provider's own error type: it must reach the application as is.
class ProviderRefusal final : public std::runtime_error
{
public:
  explicit ProviderRefusal(std::string reason)
    : std::runtime_error("identity provider refused: " + reason)
    , reason_(std::move(reason))
  {
  }

  [[nodiscard]] auto reason() const -> const std::string & { return reason_; }

private:
  std::string reason_;
};

/// Hands out tok-1, tok-2, ... (a new one after each 401), or refuses every
/// acquisition with ProviderRefusal.
class CountingTokenProvider final : public mcp::auth::AccessTokenProvider
{
public:
  explicit CountingTokenProvider(bool refuse = false)
    : refuse_(refuse)
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    const std::scoped_lock lock(mutex_);
    ++calls_;
    if (refuse_)
    {
      throw ProviderRefusal("invalid_token_exchange_response");
    }

    if (!token_.has_value())
    {
      token_ = "tok-" + std::to_string(++issued_);
    }
    return token_;
  }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection &rejection) -> void override
  {
    const std::scoped_lock lock(mutex_);
    ++rejections_;
    if (rejection.rejectedToken == token_)
    {
      token_.reset();
    }
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    const std::scoped_lock lock(mutex_);
    return token_.has_value() ? std::optional<std::string>("context-" + std::to_string(issued_)) : std::nullopt;
  }

  [[nodiscard]] auto calls() const -> int
  {
    const std::scoped_lock lock(mutex_);
    return calls_;
  }

  [[nodiscard]] auto issued() const -> int
  {
    const std::scoped_lock lock(mutex_);
    return issued_;
  }

  [[nodiscard]] auto rejections() const -> int
  {
    const std::scoped_lock lock(mutex_);
    return rejections_;
  }

private:
  mutable std::mutex mutex_;
  bool refuse_;
  std::optional<std::string> token_;
  int calls_ = 0;
  int issued_ = 0;
  int rejections_ = 0;
};

/// A stateless client in front of @p endpoint; not started.
auto connectToEndpoint(const ScriptedHttpEndpoint &endpoint, std::shared_ptr<mcp::auth::AccessTokenProvider> provider = nullptr) -> std::shared_ptr<Client>
{
  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.accessTokenProvider = std::move(provider);
  client->connectHttp(std::move(options), endpoint.executor());
  return client;
}

/// The @p Error that @p action throws; std::nullopt when it returns. Any other
/// exception propagates and fails the test.
template<typename Error, typename Action>
auto captureError(Action &&action) -> std::optional<Error>
{
  try
  {
    std::forward<Action>(action)();
  }
  catch (const Error &error)
  {
    return error;
  }

  return std::nullopt;
}

auto allCarryModernHeader(const std::vector<ReceivedPost> &posts) -> bool
{
  return std::all_of(
    posts.begin(), posts.end(), [](const ReceivedPost &post) -> bool { return post.protocolVersionHeader == std::optional<std::string>(mcp::sdk::kProtocolVersion20260728); });
}

}  // namespace

TEST_CASE("stateless client: a 403 on the start-up probe reaches the caller and never selects legacy mode", "[client][stateless][auth][AU0-N-073]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusForbidden; });
  const auto client = connectToEndpoint(endpoint);

  const auto refused = captureError<http::HttpStatusError>([&client]() -> void { client->start(); });
  REQUIRE(refused.has_value());
  REQUIRE(refused->statusCode() == kStatusForbidden);
  REQUIRE(refused->isAuthorizationFailure());
  REQUIRE(refused->wwwAuthenticate().size() == 1);
  REQUIRE_THAT(refused->wwwAuthenticate().front(), Catch::Matchers::ContainsSubstring("insufficient_scope"));
  REQUIRE_THAT(refused->what(), Catch::Matchers::ContainsSubstring("403"));

  // No legacy fallback: the mode stays stateless, the probe is not re-sent
  // without the 2026-07-28 headers and no initialize goes out.
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  REQUIRE(endpoint.posts().size() == 1);

  const auto again = captureError<http::HttpStatusError>([&client]() -> void { static_cast<void>(client->discover()); });
  REQUIRE(again.has_value());
  REQUIRE(again->statusCode() == kStatusForbidden);
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

  const auto posts = endpoint.posts();
  REQUIRE(posts.size() == 2);
  for (const ReceivedPost &post : posts)
  {
    REQUIRE(post.method == "server/discover");
  }
  REQUIRE(allCarryModernHeader(posts));
  client->stop();
}

TEST_CASE("stateless client: a persistent 401 on the probe gets one re-acquisition and one retry, then reaches the caller", "[client][stateless][auth][AU0-N-074]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusUnauthorized; });
  const auto provider = std::make_shared<CountingTokenProvider>();
  const auto client = connectToEndpoint(endpoint, provider);

  const auto refused = captureError<http::HttpStatusError>([&client]() -> void { client->start(); });
  REQUIRE(refused.has_value());
  REQUIRE(refused->statusCode() == kStatusUnauthorized);
  REQUIRE_THAT(refused->what(), Catch::Matchers::ContainsSubstring("401"));

  // Exactly one 401 report and one renewed token: the initial request and its single retry.
  REQUIRE(provider->rejections() == 1);
  REQUIRE(provider->issued() == 2);
  const auto posts = endpoint.posts();
  REQUIRE(posts.size() == 2);
  REQUIRE(posts[0].authorization == std::optional<std::string>("Bearer tok-1"));
  REQUIRE(posts[1].authorization == std::optional<std::string>("Bearer tok-2"));
  REQUIRE(allCarryModernHeader(posts));
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  client->stop();
}

TEST_CASE("stateless client: a token provider error on the probe reaches the caller with the provider's type, once", "[client][stateless][auth][AU0-N-075]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusOk; });
  const auto provider = std::make_shared<CountingTokenProvider>(/*refuse=*/true);
  const auto client = connectToEndpoint(endpoint, provider);

  const auto refused = captureError<ProviderRefusal>([&client]() -> void { client->start(); });
  REQUIRE(refused.has_value());
  REQUIRE(refused->reason() == "invalid_token_exchange_response");
  // The provider ran once; nothing was sent and the client did not fall back.
  REQUIRE(provider->calls() == 1);
  REQUIRE(endpoint.posts().empty());
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

  // The next request asks the provider exactly once more and gets the same typed error.
  const auto again = captureError<ProviderRefusal>([&client]() -> void { static_cast<void>(client->discover()); });
  REQUIRE(again.has_value());
  REQUIRE(provider->calls() == 2);
  REQUIRE(endpoint.posts().empty());
  client->stop();
}

TEST_CASE("stateless client: an authorization failure on a modern request reaches the caller typed", "[client][stateless][auth][AU0-N-076]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &method, std::size_t) -> std::uint16_t { return method == "server/discover" ? kStatusOk : kStatusForbidden; });
  const auto client = connectToEndpoint(endpoint);
  client->start();
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

  const auto typed = captureError<http::HttpStatusError>([&client]() -> void { static_cast<void>(client->listTools()); });
  REQUIRE(typed.has_value());
  REQUIRE(typed->statusCode() == kStatusForbidden);

  const auto untyped = captureError<http::HttpStatusError>([&client]() -> void { static_cast<void>(client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get()); });
  REQUIRE(untyped.has_value());
  REQUIRE(untyped->statusCode() == kStatusForbidden);

  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  const auto posts = endpoint.posts();
  REQUIRE(posts.size() == 3);
  REQUIRE(allCarryModernHeader(posts));
  client->stop();
}

TEST_CASE("stateless client: after an authorization failure at start the next request probes again", "[client][stateless][auth][AU0-P-070]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &method, std::size_t attempt) -> std::uint16_t
                                      { return method == "server/discover" && attempt == 1 ? kStatusForbidden : kStatusOk; });
  const auto client = connectToEndpoint(endpoint);
  REQUIRE(captureError<http::HttpStatusError>([&client]() -> void { client->start(); }).has_value());

  const auto tools = client->listTools();
  REQUIRE(tools.tools.empty());
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

  const auto posts = endpoint.posts();
  REQUIRE(posts.size() == 3);
  REQUIRE(posts[0].method == "server/discover");
  REQUIRE(posts[1].method == "server/discover");
  REQUIRE(posts[2].method == "tools/list");
  REQUIRE(allCarryModernHeader(posts));
  client->stop();
}

TEST_CASE("stateless client: a 404 on the probe still selects legacy mode and the failure keeps its detail", "[client][stateless][auth][AU0-P-071]")
{
  const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusNotFound; });
  const auto provider = std::make_shared<CountingTokenProvider>();
  const auto client = connectToEndpoint(endpoint, provider);

  REQUIRE_NOTHROW(client->start());
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);
  REQUIRE(provider->issued() == 1);
  REQUIRE(endpoint.posts().size() == 1);
  REQUIRE(endpoint.posts().front().authorization == std::optional<std::string>("Bearer tok-1"));

  // An explicit discover against the legacy peer names the HTTP status
  // (error.data of the send failure) in its message.
  REQUIRE_THROWS_WITH(client->discover(), Catch::Matchers::ContainsSubstring("HTTP status 404"));
  client->stop();
}

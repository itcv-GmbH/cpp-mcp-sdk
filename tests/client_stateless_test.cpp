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
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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
#include <mcp/transport/transport.hpp>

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

TEST_CASE("stateless client: a peer that names another version on every -32022 gets one retry only", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  std::atomic<int> discoverCalls {0};
  transport->setResponder(
    [&discoverCalls](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method != "server/discover")
      {
        return std::nullopt;
      }

      // Always names the version the client did not just request.
      ++discoverCalls;
      const std::string requested = (*request.params)["_meta"][mcp::sdk::kMetaProtocolVersionKey].as<std::string>();
      mcp::jsonrpc::JsonValue data = mcp::jsonrpc::JsonValue::object();
      mcp::jsonrpc::JsonValue supported = mcp::jsonrpc::JsonValue::array();
      supported.push_back(requested == mcp::sdk::kProtocolVersion20260728 ? mcp::sdk::kProtocolVersion20251125 : mcp::sdk::kProtocolVersion20260728);
      data["supported"] = std::move(supported);
      return makeErrorResponse(request.id, mcp::client::kUnsupportedProtocolVersionErrorCode, "Unsupported protocol version", std::move(data));
    });

  client->attachTransport(transport);
  client->start();

  const int callsBefore = discoverCalls.load();
  REQUIRE_THROWS_AS(client->discover(), mcp::client::UnsupportedProtocolVersionError);
  REQUIRE(discoverCalls.load() - callsBefore == 2);
  // The version the retry tried in vain is not kept.
  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  REQUIRE(*client->selectedProtocolVersion() == mcp::sdk::kProtocolVersion20260728);
  client->stop();
}

TEST_CASE("stateless client: a failed probe does not leave its retry version behind", "[client][stateless]")
{
  auto client = Client::create();
  auto transport = std::make_shared<ScriptedTransport>(client);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  std::atomic<bool> peerIsModern {false};
  transport->setResponder(
    [&peerIsModern](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method != "server/discover")
      {
        return std::nullopt;
      }

      const mcp::jsonrpc::JsonValue meta = (*request.params)["_meta"];
      if (peerIsModern.load())
      {
        return makeSuccessResponse(request.id, makeDiscoverResult(meta));
      }

      if (meta[mcp::sdk::kMetaProtocolVersionKey].as<std::string>() == mcp::sdk::kProtocolVersion20260728)
      {
        mcp::jsonrpc::JsonValue data = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue supported = mcp::jsonrpc::JsonValue::array();
        supported.push_back(mcp::sdk::kProtocolVersion20251125);
        data["supported"] = std::move(supported);
        return makeErrorResponse(request.id, mcp::client::kUnsupportedProtocolVersionErrorCode, "Unsupported protocol version", std::move(data));
      }

      // The retry with the older version meets a peer without server/discover.
      constexpr std::int32_t kMethodNotFound = -32601;
      return makeErrorResponse(request.id, kMethodNotFound, "Method not found");
    });

  const auto discoverVersions = [&transport]() -> std::vector<std::string>
  {
    std::vector<std::string> versions;
    for (const auto &message : transport->messages())
    {
      const auto method = requestMethod(message);
      const auto *params = requestParams(message);
      if (method.has_value() && *method == "server/discover" && params != nullptr)
      {
        versions.push_back((*params)["_meta"][mcp::sdk::kMetaProtocolVersionKey].as<std::string>());
      }
    }
    return versions;
  };

  client->attachTransport(transport);
  client->start();

  REQUIRE_THROWS_AS(client->discover(), std::runtime_error);
  const std::vector<std::string> failedVersions = discoverVersions();
  REQUIRE(failedVersions.size() >= 2);
  REQUIRE(failedVersions.back() == mcp::sdk::kProtocolVersion20251125);

  // Opting into stateless again starts from the stateless revision.
  peerIsModern.store(true);
  client->setProtocolMode(ClientProtocolMode::kLegacy);
  client->setProtocolMode(ClientProtocolMode::kStateless);
  static_cast<void>(client->discover());

  const std::vector<std::string> allVersions = discoverVersions();
  REQUIRE(allVersions.size() == failedVersions.size() + 1);
  REQUIRE(allVersions.back() == mcp::sdk::kProtocolVersion20260728);
  REQUIRE(*client->selectedProtocolVersion() == mcp::sdk::kProtocolVersion20260728);
  client->stop();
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

TEST_CASE("legacy-mode client: an explicit discover() is sent as a 2026-07-28 HTTP request", "[client][stateless]")
{
  const auto connectLegacy = [](const ScriptedHttpEndpoint &endpoint, const std::shared_ptr<http::SharedHeaderState> &headerState) -> std::shared_ptr<Client>
  {
    auto client = Client::create();
    http::StreamableHttpClientOptions options;
    options.endpointUrl = "https://mcp.example.com/mcp";
    options.enableGetListen = false;
    options.headerState = headerState;
    client->connectHttp(std::move(options), endpoint.executor());
    client->start();
    return client;
  };

  SECTION("the probe carries the modern version header and switches the client to stateless")
  {
    const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusOk; });
    const auto headerState = std::make_shared<http::SharedHeaderState>();
    const auto client = connectLegacy(endpoint, headerState);
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);

    static_cast<void>(client->discover());
    const std::vector<ReceivedPost> posts = endpoint.posts();
    REQUIRE(posts.size() == 1);
    REQUIRE(posts.front().method == "server/discover");
    REQUIRE(posts.front().protocolVersionHeader == std::optional<std::string>(mcp::sdk::kProtocolVersion20260728));
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
    client->stop();
  }

  SECTION("a refused probe leaves the legacy header state as it was")
  {
    const ScriptedHttpEndpoint endpoint([](const std::string &, std::size_t) -> std::uint16_t { return kStatusNotFound; });
    const auto headerState = std::make_shared<http::SharedHeaderState>();
    const auto client = connectLegacy(endpoint, headerState);

    REQUIRE_THROWS(client->discover());
    const std::vector<ReceivedPost> posts = endpoint.posts();
    REQUIRE(posts.size() == 1);
    REQUIRE(posts.front().protocolVersionHeader == std::optional<std::string>(mcp::sdk::kProtocolVersion20260728));
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);
    REQUIRE_FALSE(headerState->negotiatedProtocolVersion().has_value());
    client->stop();
  }
}
// ---------------------------------------------------------------------------
// Important 4(d): cache key reflects post-request authorization context
// ---------------------------------------------------------------------------

namespace
{

/// Token provider with controllable current token/context and deterministic
/// rotation on 401.
class RotatableTokenProvider final : public mcp::auth::AccessTokenProvider
{
public:
  RotatableTokenProvider(std::optional<std::string> initialToken, std::optional<std::string> initialContext, std::string rotatedToken, std::string rotatedContext)
    : token_(std::move(initialToken))
    , context_(std::move(initialContext))
    , rotatedToken_(std::move(rotatedToken))
    , rotatedContext_(std::move(rotatedContext))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    const std::scoped_lock lock(mutex_);
    return token_;
  }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection &) -> void override
  {
    const std::scoped_lock lock(mutex_);
    ++unauthorizedCount_;
    token_ = rotatedToken_;
    context_ = rotatedContext_;
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    const std::scoped_lock lock(mutex_);
    return context_;
  }

  auto setCredentials(std::optional<std::string> token, std::optional<std::string> context) -> void
  {
    const std::scoped_lock lock(mutex_);
    token_ = std::move(token);
    context_ = std::move(context);
  }

  auto setRotationTarget(std::string nextToken, std::string nextContext) -> void
  {
    const std::scoped_lock lock(mutex_);
    rotatedToken_ = std::move(nextToken);
    rotatedContext_ = std::move(nextContext);
  }

  [[nodiscard]] auto unauthorizedCount() const -> int
  {
    const std::scoped_lock lock(mutex_);
    return unauthorizedCount_;
  }

private:
  mutable std::mutex mutex_;
  std::optional<std::string> token_;
  std::optional<std::string> context_;
  std::string rotatedToken_;
  std::string rotatedContext_;
  int unauthorizedCount_ = 0;
};

auto makeFullCapabilitiesDiscoverResult() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue result = makeDiscoverResult(mcp::jsonrpc::JsonValue::object());
  result["capabilities"]["resources"] = mcp::jsonrpc::JsonValue::object();
  result["capabilities"]["prompts"] = mcp::jsonrpc::JsonValue::object();
  return result;
}

auto makePrivateCachedPayload(const std::string &method, const std::string &label) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  result["resultType"] = mcp::sdk::kResultTypeComplete;
  result["ttlMs"] = std::int64_t {60000};
  result["cacheScope"] = "private";

  if (method == "tools/list")
  {
    mcp::jsonrpc::JsonValue tool = mcp::jsonrpc::JsonValue::object();
    tool["name"] = "tool-" + label;
    tool["inputSchema"] = mcp::jsonrpc::JsonValue::object();
    tool["inputSchema"]["type"] = "object";
    result["tools"] = mcp::jsonrpc::JsonValue::array({std::move(tool)});
  }
  else if (method == "resources/list")
  {
    mcp::jsonrpc::JsonValue resource = mcp::jsonrpc::JsonValue::object();
    resource["uri"] = "test://res/" + label;
    resource["name"] = "res-" + label;
    result["resources"] = mcp::jsonrpc::JsonValue::array({std::move(resource)});
  }
  else if (method == "resources/read")
  {
    mcp::jsonrpc::JsonValue item = mcp::jsonrpc::JsonValue::object();
    item["uri"] = "test://doc";
    item["text"] = "body-" + label;
    result["contents"] = mcp::jsonrpc::JsonValue::array({std::move(item)});
  }
  else if (method == "resources/templates/list")
  {
    mcp::jsonrpc::JsonValue tpl = mcp::jsonrpc::JsonValue::object();
    tpl["uriTemplate"] = "test://tpl/" + label + "/{id}";
    tpl["name"] = "tpl-" + label;
    result["resourceTemplates"] = mcp::jsonrpc::JsonValue::array({std::move(tpl)});
  }
  else if (method == "prompts/list")
  {
    mcp::jsonrpc::JsonValue prompt = mcp::jsonrpc::JsonValue::object();
    prompt["name"] = "prompt-" + label;
    result["prompts"] = mcp::jsonrpc::JsonValue::array({std::move(prompt)});
  }

  return result;
}

auto makeJsonHttpResponse(const mcp::jsonrpc::JsonValue &id, mcp::jsonrpc::JsonValue result) -> http::ServerResponse
{
  mcp::jsonrpc::JsonValue envelope = mcp::jsonrpc::JsonValue::object();
  envelope["jsonrpc"] = "2.0";
  envelope["id"] = id;
  envelope["result"] = std::move(result);
  http::ServerResponse response;
  response.statusCode = kStatusOk;
  http::setHeader(response.headers, http::kHeaderContentType, "application/json");
  response.body = envelope.to_string();
  return response;
}

auto make401HttpResponse() -> http::ServerResponse
{
  http::ServerResponse response;
  response.statusCode = kStatusUnauthorized;
  http::setHeader(response.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="invalid_token")");
  return response;
}

}  // namespace

TEST_CASE("stateless client: 401 token rotation caches private responses under the post-rotation authorization context", "[client][stateless][caching][F1-P-374]")
{
  struct ServerState
  {
    std::mutex mutex;
    std::string acceptedToken = "tok-initial";
    std::unordered_map<std::string, int> okCounts;
  };
  const auto state = std::make_shared<ServerState>();

  auto provider = std::make_shared<RotatableTokenProvider>(std::optional<std::string>("tok-initial"), std::optional<std::string>("ctx-initial"), "tok-1", "ctx-1");

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.accessTokenProvider = provider;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();
                        const std::optional<std::string> auth = http::getHeader(request.headers, http::kHeaderAuthorization);

                        std::string expected;
                        {
                          const std::scoped_lock lock(state->mutex);
                          expected = "Bearer " + state->acceptedToken;
                        }
                        if (auth != std::optional<std::string>(expected))
                        {
                          return make401HttpResponse();
                        }

                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeFullCapabilitiesDiscoverResult());
                        }

                        std::string label;
                        {
                          const std::scoped_lock lock(state->mutex);
                          ++state->okCounts[method];
                          label = state->acceptedToken;
                        }
                        return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, label));
                      });
  client->start();

  const auto requireRotation = [&state, &provider](const std::string &newToken, const std::string &newContext) -> void
  {
    provider->setRotationTarget(newToken, newContext);
    const std::scoped_lock lock(state->mutex);
    state->acceptedToken = newToken;
  };

  // 1. tools/list: rotates mid-call on 401 -> second call with new token MUST hit cache.
  requireRotation("tok-tools", "ctx-tools");
  const auto tools1 = client->listTools();
  REQUIRE(tools1.tools.size() == 1U);
  REQUIRE(tools1.tools.front().name == "tool-tok-tools");
  const auto tools2 = client->listTools();
  REQUIRE(tools2.tools.front().name == "tool-tok-tools");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->okCounts["tools/list"] == 1);
  }

  // 2. resources/list
  requireRotation("tok-res", "ctx-res");
  const auto res1 = client->listResources();
  REQUIRE(res1.resources.front().name == "res-tok-res");
  const auto res2 = client->listResources();
  REQUIRE(res2.resources.front().name == "res-tok-res");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->okCounts["resources/list"] == 1);
  }

  // 3. resources/read
  requireRotation("tok-read", "ctx-read");
  const auto read1 = client->readResource("test://doc");
  REQUIRE(read1.contents.front().value == "body-tok-read");
  const auto read2 = client->readResource("test://doc");
  REQUIRE(read2.contents.front().value == "body-tok-read");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->okCounts["resources/read"] == 1);
  }

  // 4. resources/templates/list
  requireRotation("tok-tpl", "ctx-tpl");
  const auto tpl1 = client->listResourceTemplates();
  REQUIRE(tpl1.resourceTemplates.front().name == "tpl-tok-tpl");
  const auto tpl2 = client->listResourceTemplates();
  REQUIRE(tpl2.resourceTemplates.front().name == "tpl-tok-tpl");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->okCounts["resources/templates/list"] == 1);
  }

  // 5. prompts/list
  requireRotation("tok-prompt", "ctx-prompt");
  const auto prompt1 = client->listPrompts();
  REQUIRE(prompt1.prompts.front().name == "prompt-tok-prompt");
  const auto prompt2 = client->listPrompts();
  REQUIRE(prompt2.prompts.front().name == "prompt-tok-prompt");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->okCounts["prompts/list"] == 1);
  }

  REQUIRE(provider->unauthorizedCount() == 5);
  client->stop();
}

TEST_CASE("stateless client: a private response obtained after a 401 rotation is never served to the pre-rotation authorization context", "[client][stateless][caching][F1-N-374]")
{
  struct ServerState
  {
    std::mutex mutex;
    bool rejectTokenA = false;
    int toolsHitsForA = 0;
    int toolsHitsForB = 0;
    int readHitsForA = 0;
    int readHitsForB = 0;
  };
  const auto state = std::make_shared<ServerState>();

  // Starts unbound (nullopt) -> first 401 binds to tok-B / ctx-B.
  auto provider = std::make_shared<RotatableTokenProvider>(std::nullopt, std::nullopt, "tok-B", "ctx-B");

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.accessTokenProvider = provider;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();
                        const std::optional<std::string> auth = http::getHeader(request.headers, http::kHeaderAuthorization);

                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeFullCapabilitiesDiscoverResult());
                        }

                        const std::scoped_lock lock(state->mutex);
                        if (!auth.has_value())
                        {
                          return make401HttpResponse();
                        }
                        if (*auth == "Bearer tok-A")
                        {
                          if (state->rejectTokenA)
                          {
                            return make401HttpResponse();
                          }
                          if (method == "tools/list")
                          {
                            ++state->toolsHitsForA;
                          }
                          else if (method == "resources/read")
                          {
                            ++state->readHitsForA;
                          }
                          return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "A"));
                        }
                        if (*auth == "Bearer tok-B")
                        {
                          if (method == "tools/list")
                          {
                            ++state->toolsHitsForB;
                          }
                          else if (method == "resources/read")
                          {
                            ++state->readHitsForB;
                          }
                          return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "B"));
                        }
                        return make401HttpResponse();
                      });
  client->start();

  // Case 1: unbound (nullopt) -> 401 -> bound to ctx-B. Reverting to nullopt
  // context must NEVER serve ctx-B's private cached result.
  const auto toolsB = client->listTools();
  REQUIRE(toolsB.tools.front().name == "tool-B");

  provider->setCredentials(std::optional<std::string>("tok-A"), std::nullopt);
  const auto toolsUnbound = client->listTools();
  REQUIRE(toolsUnbound.tools.front().name == "tool-A");

  // Case 2: active ctx-A -> 401 -> rotated to ctx-B for resources/read.
  {
    const std::scoped_lock lock(state->mutex);
    state->rejectTokenA = true;
  }
  provider->setCredentials(std::optional<std::string>("tok-A"), std::optional<std::string>("ctx-A"));
  provider->setRotationTarget("tok-B", "ctx-B");
  const auto readB = client->readResource("test://doc");
  REQUIRE(readB.contents.front().value == "body-B");

  // Switch back to ctx-A (now accepted): MUST NOT serve body-B from ctx-A's bucket.
  {
    const std::scoped_lock lock(state->mutex);
    state->rejectTokenA = false;
  }
  provider->setCredentials(std::optional<std::string>("tok-A"), std::optional<std::string>("ctx-A"));
  const auto readA = client->readResource("test://doc");
  REQUIRE(readA.contents.front().value == "body-A");

  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->toolsHitsForB == 1);
    REQUIRE(state->toolsHitsForA == 1);
    REQUIRE(state->readHitsForB == 1);
    REQUIRE(state->readHitsForA == 1);
  }
  client->stop();
}

// ---------------------------------------------------------------------------
// Important 6.4: coalesced concurrent era probe & paginated tool schemas
// ---------------------------------------------------------------------------

TEST_CASE("stateless client: concurrent first requests coalesce on one server/discover probe and observe its negotiated version", "[client][stateless][F1-P-375]")
{
  static constexpr std::size_t kConcurrentCallers = 4U;

  struct ProbeGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool failFirstDiscoverWith403 = true;
    bool probeInFlight = false;
    bool releaseProbe = false;
    bool probeCompleted = false;
    int discoverPostStartCount = 0;
    int toolsListBeforeProbeDone = 0;
    int callersEntered = 0;
    int callersFinishedBeforeRelease = 0;
  };
  const auto gate = std::make_shared<ProbeGate>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  client->connectHttp(std::move(options),
                      [gate](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          {
                            std::unique_lock<std::mutex> lock(gate->mutex);
                            if (gate->failFirstDiscoverWith403)
                            {
                              gate->failFirstDiscoverWith403 = false;
                              http::ServerResponse forbidden;
                              forbidden.statusCode = kStatusForbidden;
                              http::setHeader(forbidden.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope")");
                              return forbidden;
                            }

                            ++gate->discoverPostStartCount;
                            gate->probeInFlight = true;
                            gate->cv.notify_all();
                            gate->cv.wait(lock, [&gate]() -> bool { return gate->releaseProbe; });
                            gate->probeCompleted = true;
                          }

                          mcp::jsonrpc::JsonValue discover = makeDiscoverResult(mcp::jsonrpc::JsonValue::object());
                          discover["capabilities"]["extensions"] = mcp::jsonrpc::JsonValue::object();
                          discover["capabilities"]["extensions"]["com.example/coalesced-probe"] = mcp::jsonrpc::JsonValue::object();
                          return makeJsonHttpResponse(body["id"], std::move(discover));
                        }

                        {
                          const std::scoped_lock lock(gate->mutex);
                          if (!gate->probeCompleted)
                          {
                            ++gate->toolsListBeforeProbeDone;
                          }
                        }

                        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                        result["resultType"] = mcp::sdk::kResultTypeComplete;
                        result["tools"] = mcp::jsonrpc::JsonValue::array();
                        result["ttlMs"] = std::int64_t {0};
                        result["cacheScope"] = "private";
                        return makeJsonHttpResponse(body["id"], std::move(result));
                      });

  // Fail start()'s probe with 403 so probeAttempted_ stays false while the
  // transport is running, allowing concurrent first requests to race on it.
  REQUIRE(captureError<http::HttpStatusError>([&client]() -> void { client->start(); }).has_value());

  std::vector<std::atomic<bool>> sawAdvertisedExtension(kConcurrentCallers);
  for (auto &flag : sawAdvertisedExtension)
  {
    flag.store(false);
  }

  std::vector<std::thread> threads;
  threads.reserve(kConcurrentCallers);

  // Thread 0 starts first and pauses inside server/discover.
  threads.emplace_back(
    [&client, &gate, &sawAdvertisedExtension]() -> void
    {
      const auto response = client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get();
      if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response))
      {
        sawAdvertisedExtension[0].store(client->serverSupportsExtension("com.example/coalesced-probe"));
      }
      {
        const std::scoped_lock lock(gate->mutex);
        if (!gate->releaseProbe)
        {
          ++gate->callersFinishedBeforeRelease;
        }
      }
      gate->cv.notify_all();
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->probeInFlight; }));
  }

  // Launch remaining callers while Thread 0's probe is still in flight.
  for (std::size_t index = 1; index < kConcurrentCallers; ++index)
  {
    threads.emplace_back(
      [&client, &gate, &sawAdvertisedExtension, index]() -> void
      {
        {
          const std::scoped_lock lock(gate->mutex);
          ++gate->callersEntered;
        }
        gate->cv.notify_all();

        const auto response = client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get();
        if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response))
        {
          sawAdvertisedExtension[index].store(client->serverSupportsExtension("com.example/coalesced-probe"));
        }
        {
          const std::scoped_lock lock(gate->mutex);
          if (!gate->releaseProbe)
          {
            ++gate->callersFinishedBeforeRelease;
          }
        }
        gate->cv.notify_all();
      });
  }

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->callersEntered == static_cast<int>(kConcurrentCallers - 1U); }));
    // Give unfixed code a short window to race ahead before releasing the probe.
    static_cast<void>(gate->cv.wait_for(lock, std::chrono::milliseconds(150), [&gate]() -> bool { return gate->callersFinishedBeforeRelease > 0; }));
    gate->releaseProbe = true;
  }
  gate->cv.notify_all();

  for (std::thread &worker : threads)
  {
    worker.join();
  }

  {
    const std::scoped_lock lock(gate->mutex);
    REQUIRE(gate->discoverPostStartCount == 1);
    REQUIRE(gate->toolsListBeforeProbeDone == 0);
    REQUIRE(gate->callersFinishedBeforeRelease == 0);
  }
  for (std::size_t index = 0; index < kConcurrentCallers; ++index)
  {
    REQUIRE(sawAdvertisedExtension[index].load());
  }

  client->stop();
}

TEST_CASE("stateless client: concurrent first requests against a legacy peer wait for probe fallback and send no modern requests", "[client][stateless][F1-N-375]")
{
  static constexpr std::size_t kConcurrentCallers = 4U;

  struct ProbeGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool failFirstDiscoverWith403 = true;
    bool probeInFlight = false;
    bool releaseProbe = false;
    int discoverPostStartCount = 0;
    int toolsListSent = 0;
    int callersEntered = 0;
    int callersFinishedBeforeRelease = 0;
  };
  const auto gate = std::make_shared<ProbeGate>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  client->connectHttp(std::move(options),
                      [gate](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          {
                            std::unique_lock<std::mutex> lock(gate->mutex);
                            if (gate->failFirstDiscoverWith403)
                            {
                              gate->failFirstDiscoverWith403 = false;
                              http::ServerResponse forbidden;
                              forbidden.statusCode = kStatusForbidden;
                              http::setHeader(forbidden.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope")");
                              return forbidden;
                            }

                            ++gate->discoverPostStartCount;
                            gate->probeInFlight = true;
                            gate->cv.notify_all();
                            gate->cv.wait(lock, [&gate]() -> bool { return gate->releaseProbe; });
                          }

                          // Legacy peer: server/discover returns HTTP 404.
                          http::ServerResponse notFound;
                          notFound.statusCode = kStatusNotFound;
                          return notFound;
                        }

                        {
                          const std::scoped_lock lock(gate->mutex);
                          ++gate->toolsListSent;
                        }

                        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                        result["resultType"] = mcp::sdk::kResultTypeComplete;
                        result["tools"] = mcp::jsonrpc::JsonValue::array();
                        result["ttlMs"] = std::int64_t {0};
                        result["cacheScope"] = "private";
                        return makeJsonHttpResponse(body["id"], std::move(result));
                      });

  REQUIRE(captureError<http::HttpStatusError>([&client]() -> void { client->start(); }).has_value());

  std::atomic<int> lifecycleErrors {0};
  std::vector<std::thread> threads;
  threads.reserve(kConcurrentCallers);

  threads.emplace_back(
    [&client, &gate, &lifecycleErrors]() -> void
    {
      try
      {
        static_cast<void>(client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get());
      }
      catch (const mcp::lifecycle::session::LifecycleError &)
      {
        ++lifecycleErrors;
      }
      {
        const std::scoped_lock lock(gate->mutex);
        if (!gate->releaseProbe)
        {
          ++gate->callersFinishedBeforeRelease;
        }
      }
      gate->cv.notify_all();
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->probeInFlight; }));
  }

  for (std::size_t index = 1; index < kConcurrentCallers; ++index)
  {
    threads.emplace_back(
      [&client, &gate, &lifecycleErrors]() -> void
      {
        {
          const std::scoped_lock lock(gate->mutex);
          ++gate->callersEntered;
        }
        gate->cv.notify_all();

        try
        {
          static_cast<void>(client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get());
        }
        catch (const mcp::lifecycle::session::LifecycleError &)
        {
          ++lifecycleErrors;
        }
        {
          const std::scoped_lock lock(gate->mutex);
          if (!gate->releaseProbe)
          {
            ++gate->callersFinishedBeforeRelease;
          }
        }
        gate->cv.notify_all();
      });
  }

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->callersEntered == static_cast<int>(kConcurrentCallers - 1U); }));
    static_cast<void>(gate->cv.wait_for(lock, std::chrono::milliseconds(150), [&gate]() -> bool { return gate->callersFinishedBeforeRelease > 0; }));
    gate->releaseProbe = true;
  }
  gate->cv.notify_all();

  for (std::thread &worker : threads)
  {
    worker.join();
  }

  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);
  REQUIRE(lifecycleErrors.load() == static_cast<int>(kConcurrentCallers));
  {
    const std::scoped_lock lock(gate->mutex);
    REQUIRE(gate->discoverPostStartCount == 1);
    REQUIRE(gate->toolsListSent == 0);
    REQUIRE(gate->callersFinishedBeforeRelease == 0);
  }
  client->stop();
}

namespace
{

auto makeHeaderToolJson(const std::string &toolName, const std::string &argName, const std::string &headerName) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue tool = mcp::jsonrpc::JsonValue::object();
  tool["name"] = toolName;
  mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
  schema["type"] = "object";
  mcp::jsonrpc::JsonValue properties = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue param = mcp::jsonrpc::JsonValue::object();
  param["type"] = "string";
  param["x-mcp-header"] = headerName;
  properties[argName] = std::move(param);
  schema["properties"] = std::move(properties);
  tool["inputSchema"] = std::move(schema);
  return tool;
}

}  // namespace

TEST_CASE("stateless client: paginated tools/list preserves x-mcp-header schemas from earlier pages", "[client][stateless][headers][F1-P-376]")
{
  struct RecordedCall
  {
    std::string toolName;
    http::HeaderList headers;
  };
  struct ServerState
  {
    std::mutex mutex;
    std::vector<RecordedCall> toolCalls;
  };
  const auto state = std::make_shared<ServerState>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeDiscoverResult(mcp::jsonrpc::JsonValue::object()));
                        }

                        if (method == "tools/list")
                        {
                          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                          result["resultType"] = mcp::sdk::kResultTypeComplete;
                          result["ttlMs"] = std::int64_t {60000};
                          result["cacheScope"] = "private";
                          const bool hasCursor = body.contains("params") && body["params"].is_object() && body["params"].contains("cursor");
                          if (!hasCursor)
                          {
                            result["tools"] = mcp::jsonrpc::JsonValue::array({makeHeaderToolJson("alpha", "alpha_arg", "alpha_hdr")});
                            result["nextCursor"] = "page-2";
                          }
                          else
                          {
                            result["tools"] = mcp::jsonrpc::JsonValue::array({makeHeaderToolJson("beta", "beta_arg", "beta_hdr")});
                          }
                          return makeJsonHttpResponse(body["id"], std::move(result));
                        }

                        if (method == "tools/call")
                        {
                          {
                            const std::scoped_lock lock(state->mutex);
                            state->toolCalls.push_back(RecordedCall {body["params"]["name"].as<std::string>(), request.headers});
                          }
                          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                          result["resultType"] = mcp::sdk::kResultTypeComplete;
                          mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::array();
                          mcp::jsonrpc::JsonValue block = mcp::jsonrpc::JsonValue::object();
                          block["type"] = "text";
                          block["text"] = "ok";
                          content.push_back(std::move(block));
                          result["content"] = std::move(content);
                          return makeJsonHttpResponse(body["id"], std::move(result));
                        }

                        return make401HttpResponse();
                      });
  client->start();

  // Fetch page 1 and page 2 (cache miss path).
  const auto page1 = client->listTools();
  REQUIRE(page1.tools.size() == 1U);
  REQUIRE(page1.nextCursor == std::optional<std::string>("page-2"));
  const auto page2 = client->listTools(page1.nextCursor);
  REQUIRE(page2.tools.size() == 1U);
  REQUIRE_FALSE(page2.nextCursor.has_value());

  mcp::jsonrpc::JsonValue alphaArgs = mcp::jsonrpc::JsonValue::object();
  alphaArgs["alpha_arg"] = "one";
  static_cast<void>(client->callTool("alpha", std::move(alphaArgs)));

  mcp::jsonrpc::JsonValue betaArgs = mcp::jsonrpc::JsonValue::object();
  betaArgs["beta_arg"] = "two";
  static_cast<void>(client->callTool("beta", std::move(betaArgs)));

  // Re-fetch page 1 and page 2 from cache (cache hit path) and call both again.
  static_cast<void>(client->listTools());
  static_cast<void>(client->listTools(std::optional<std::string>("page-2")));

  mcp::jsonrpc::JsonValue alphaArgs2 = mcp::jsonrpc::JsonValue::object();
  alphaArgs2["alpha_arg"] = "three";
  static_cast<void>(client->callTool("alpha", std::move(alphaArgs2)));

  mcp::jsonrpc::JsonValue betaArgs2 = mcp::jsonrpc::JsonValue::object();
  betaArgs2["beta_arg"] = "four";
  static_cast<void>(client->callTool("beta", std::move(betaArgs2)));

  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->toolCalls.size() == 4U);
    REQUIRE(http::getHeader(state->toolCalls[0].headers, "Mcp-Param-alpha_hdr") == std::optional<std::string>("one"));
    REQUIRE(http::getHeader(state->toolCalls[1].headers, "Mcp-Param-beta_hdr") == std::optional<std::string>("two"));
    REQUIRE(http::getHeader(state->toolCalls[2].headers, "Mcp-Param-alpha_hdr") == std::optional<std::string>("three"));
    REQUIRE(http::getHeader(state->toolCalls[3].headers, "Mcp-Param-beta_hdr") == std::optional<std::string>("four"));
  }
  client->stop();
}

TEST_CASE("stateless client: a fresh first-page tools/list drops schemas of tools that disappeared", "[client][stateless][headers][F1-N-376]")
{
  struct RecordedCall
  {
    std::string toolName;
    http::HeaderList headers;
  };
  struct ServerState
  {
    std::mutex mutex;
    bool updatedListing = false;
    std::vector<RecordedCall> toolCalls;
  };
  const auto state = std::make_shared<ServerState>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeDiscoverResult(mcp::jsonrpc::JsonValue::object()));
                        }

                        if (method == "tools/list")
                        {
                          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                          result["resultType"] = mcp::sdk::kResultTypeComplete;
                          result["ttlMs"] = std::int64_t {0};
                          result["cacheScope"] = "private";
                          bool updated = false;
                          {
                            const std::scoped_lock lock(state->mutex);
                            updated = state->updatedListing;
                          }

                          const bool hasCursor = body.contains("params") && body["params"].is_object() && body["params"].contains("cursor");
                          if (updated)
                          {
                            result["tools"] = mcp::jsonrpc::JsonValue::array({makeHeaderToolJson("gamma", "gamma_arg", "gamma_hdr")});
                          }
                          else if (!hasCursor)
                          {
                            result["tools"] = mcp::jsonrpc::JsonValue::array({makeHeaderToolJson("alpha", "alpha_arg", "alpha_hdr")});
                            result["nextCursor"] = "page-2";
                          }
                          else
                          {
                            result["tools"] = mcp::jsonrpc::JsonValue::array({makeHeaderToolJson("beta", "beta_arg", "beta_hdr")});
                          }
                          return makeJsonHttpResponse(body["id"], std::move(result));
                        }

                        if (method == "tools/call")
                        {
                          {
                            const std::scoped_lock lock(state->mutex);
                            state->toolCalls.push_back(RecordedCall {body["params"]["name"].as<std::string>(), request.headers});
                          }
                          mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                          result["resultType"] = mcp::sdk::kResultTypeComplete;
                          mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::array();
                          mcp::jsonrpc::JsonValue block = mcp::jsonrpc::JsonValue::object();
                          block["type"] = "text";
                          block["text"] = "ok";
                          content.push_back(std::move(block));
                          result["content"] = std::move(content);
                          return makeJsonHttpResponse(body["id"], std::move(result));
                        }

                        return make401HttpResponse();
                      });
  client->start();

  // Initial paginated listing records both alpha and beta.
  const auto page1 = client->listTools();
  static_cast<void>(client->listTools(page1.nextCursor));

  // Server drops alpha and beta and now exposes only gamma.
  {
    const std::scoped_lock lock(state->mutex);
    state->updatedListing = true;
  }

  // Fresh first-page listing replaces recorded tool schemas.
  const auto fresh = client->listTools();
  REQUIRE(fresh.tools.size() == 1U);
  REQUIRE(fresh.tools.front().name == "gamma");

  mcp::jsonrpc::JsonValue alphaArgs = mcp::jsonrpc::JsonValue::object();
  alphaArgs["alpha_arg"] = "stale";
  static_cast<void>(client->callTool("alpha", std::move(alphaArgs)));

  mcp::jsonrpc::JsonValue betaArgs = mcp::jsonrpc::JsonValue::object();
  betaArgs["beta_arg"] = "stale";
  static_cast<void>(client->callTool("beta", std::move(betaArgs)));

  mcp::jsonrpc::JsonValue gammaArgs = mcp::jsonrpc::JsonValue::object();
  gammaArgs["gamma_arg"] = "fresh";
  static_cast<void>(client->callTool("gamma", std::move(gammaArgs)));

  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->toolCalls.size() == 3U);
    REQUIRE_FALSE(http::getHeader(state->toolCalls[0].headers, "Mcp-Param-alpha_hdr").has_value());
    REQUIRE_FALSE(http::getHeader(state->toolCalls[1].headers, "Mcp-Param-beta_hdr").has_value());
    REQUIRE(http::getHeader(state->toolCalls[2].headers, "Mcp-Param-gamma_hdr") == std::optional<std::string>("fresh"));
  }
  client->stop();
}

namespace
{

class ScopedStatelessThreadJoin
{
public:
  explicit ScopedStatelessThreadJoin(std::vector<std::thread> &workers) noexcept
    : workers_(workers)
  {
  }

  ~ScopedStatelessThreadJoin() noexcept
  {
    for (std::thread &worker : workers_)
    {
      if (worker.joinable())
      {
        worker.join();
      }
    }
  }

  ScopedStatelessThreadJoin(const ScopedStatelessThreadJoin &) = delete;
  auto operator=(const ScopedStatelessThreadJoin &) -> ScopedStatelessThreadJoin & = delete;
  ScopedStatelessThreadJoin(ScopedStatelessThreadJoin &&) = delete;
  auto operator=(ScopedStatelessThreadJoin &&) -> ScopedStatelessThreadJoin & = delete;

private:
  std::vector<std::thread> &workers_;
};

}  // namespace

TEST_CASE("stateless client: callTool, getPrompt, listTools, readResource, and listen all wait for the single era probe", "[client][stateless][F1-P-618]")
{
  struct ProbeGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool failFirstDiscoverWith403 = true;
    bool probeInFlight = false;
    bool releaseProbe = false;
    bool probeDone = false;
    int discoverPostStartCount = 0;
    int methodCallsBeforeProbeDone = 0;
    int callersEntered = 0;
    int callersFinishedBeforeRelease = 0;
  };
  const auto gate = std::make_shared<ProbeGate>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  client->connectHttp(std::move(options),
                      [gate](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          {
                            std::unique_lock<std::mutex> lock(gate->mutex);
                            if (gate->failFirstDiscoverWith403)
                            {
                              gate->failFirstDiscoverWith403 = false;
                              http::ServerResponse forbidden;
                              forbidden.statusCode = kStatusForbidden;
                              http::setHeader(forbidden.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope")");
                              return forbidden;
                            }
                            ++gate->discoverPostStartCount;
                            gate->probeInFlight = true;
                            gate->cv.notify_all();
                            static_cast<void>(gate->cv.wait_for(lock, std::chrono::seconds(10), [&gate]() -> bool { return gate->releaseProbe; }));
                            gate->probeDone = true;
                          }
                          mcp::jsonrpc::JsonValue result = makeFullCapabilitiesDiscoverResult();
                          result["capabilities"]["tools"]["listChanged"] = true;
                          return makeJsonHttpResponse(body["id"], std::move(result));
                        }

                        {
                          const std::scoped_lock lock(gate->mutex);
                          if (!gate->probeDone)
                          {
                            ++gate->methodCallsBeforeProbeDone;
                          }
                        }

                        if (method == "tools/call")
                        {
                          mcp::jsonrpc::JsonValue res = mcp::jsonrpc::JsonValue::object();
                          res["resultType"] = mcp::sdk::kResultTypeComplete;
                          mcp::jsonrpc::JsonValue block = mcp::jsonrpc::JsonValue::object();
                          block["type"] = "text";
                          block["text"] = "called";
                          res["content"] = mcp::jsonrpc::JsonValue::array({std::move(block)});
                          return makeJsonHttpResponse(body["id"], std::move(res));
                        }
                        if (method == "prompts/get")
                        {
                          mcp::jsonrpc::JsonValue res = mcp::jsonrpc::JsonValue::object();
                          res["resultType"] = mcp::sdk::kResultTypeComplete;
                          res["messages"] = mcp::jsonrpc::JsonValue::array();
                          return makeJsonHttpResponse(body["id"], std::move(res));
                        }
                        if (method == "tools/list" || method == "resources/read")
                        {
                          return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "ok"));
                        }
                        if (method == "subscriptions/listen")
                        {
                          mcp::jsonrpc::JsonValue ack = mcp::jsonrpc::JsonValue::object();
                          ack["jsonrpc"] = "2.0";
                          ack["method"] = std::string(mcp::server::kSubscriptionsAcknowledgedNotificationMethod);
                          ack["params"] = mcp::jsonrpc::JsonValue::object();
                          ack["params"]["_meta"] = mcp::jsonrpc::JsonValue::object();
                          ack["params"]["_meta"][std::string(mcp::sdk::kMetaSubscriptionIdKey)] = body["id"];
                          ack["params"]["notifications"] = mcp::jsonrpc::JsonValue::object();
                          ack["params"]["notifications"]["toolsListChanged"] = true;

                          mcp::jsonrpc::JsonValue finalRes = mcp::jsonrpc::JsonValue::object();
                          finalRes["jsonrpc"] = "2.0";
                          finalRes["id"] = body["id"];
                          finalRes["result"] = mcp::jsonrpc::JsonValue::object();
                          finalRes["result"]["resultType"] = mcp::sdk::kResultTypeComplete;

                          http::ServerResponse sse;
                          sse.statusCode = kStatusOk;
                          http::setHeader(sse.headers, http::kHeaderContentType, "text/event-stream");
                          sse.body = "data: " + ack.to_string() + "\n\ndata: " + finalRes.to_string() + "\n\n";
                          return sse;
                        }
                        return make401HttpResponse();
                      });

  REQUIRE_THROWS_AS(client->start(), http::HttpStatusError);

  std::atomic<int> successes {0};
  std::vector<std::thread> threads;
  ScopedStatelessThreadJoin joinGuard(threads);

  // Thread 0 starts the single probe via listTools().
  threads.emplace_back(
    [&client, &gate, &successes]() -> void
    {
      try
      {
        const auto listed = client->listTools();
        if (!listed.tools.empty())
        {
          ++successes;
        }
      }
      catch (...)
      {
      }
      {
        const std::scoped_lock lock(gate->mutex);
        if (!gate->releaseProbe)
        {
          ++gate->callersFinishedBeforeRelease;
        }
      }
      gate->cv.notify_all();
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->probeInFlight; }));
  }

  auto launchCaller = [&threads, &gate](std::function<void()> fn) -> void
  {
    threads.emplace_back(
      [&gate, fn = std::move(fn)]() -> void
      {
        {
          const std::scoped_lock lock(gate->mutex);
          ++gate->callersEntered;
        }
        gate->cv.notify_all();
        fn();
        {
          const std::scoped_lock lock(gate->mutex);
          if (!gate->releaseProbe)
          {
            ++gate->callersFinishedBeforeRelease;
          }
        }
        gate->cv.notify_all();
      });
  };

  launchCaller(
    [&client, &successes]() -> void
    {
      try
      {
        const auto called = client->callTool("echo");
        if (!called.content.empty())
        {
          ++successes;
        }
      }
      catch (...)
      {
      }
    });
  launchCaller(
    [&client, &successes]() -> void
    {
      try
      {
        static_cast<void>(client->getPrompt("hello"));
        ++successes;
      }
      catch (...)
      {
      }
    });
  launchCaller(
    [&client, &successes]() -> void
    {
      try
      {
        const auto read = client->readResource("test://doc");
        if (!read.contents.empty())
        {
          ++successes;
        }
      }
      catch (...)
      {
      }
    });
  launchCaller(
    [&client, &successes]() -> void
    {
      try
      {
        mcp::server::SubscriptionFilter filter;
        filter.toolsListChanged = true;
        const auto sub = client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {});
        if (sub != nullptr)
        {
          ++successes;
        }
      }
      catch (...)
      {
      }
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->callersEntered == 4; }));
    static_cast<void>(gate->cv.wait_for(lock, std::chrono::milliseconds(150), [&gate]() -> bool { return gate->callersFinishedBeforeRelease > 0; }));
    gate->releaseProbe = true;
  }
  gate->cv.notify_all();

  for (std::thread &worker : threads)
  {
    worker.join();
  }

  {
    const std::scoped_lock lock(gate->mutex);
    REQUIRE(gate->discoverPostStartCount == 1);
    REQUIRE(gate->methodCallsBeforeProbeDone == 0);
    REQUIRE(gate->callersFinishedBeforeRelease == 0);
  }
  REQUIRE(successes.load() == 5);
  client->stop();
}

TEST_CASE("stateless client: callTool, getPrompt, readResource, and listen send no modern requests when probe falls back to legacy", "[client][stateless][F1-N-619]")
{
  struct LegacyProbeGate
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool failFirstDiscoverWith403 = true;
    bool probeInFlight = false;
    bool releaseProbe = false;
    int discoverPostStartCount = 0;
    int nonDiscoverRequestsSent = 0;
    int callersEntered = 0;
  };
  const auto gate = std::make_shared<LegacyProbeGate>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  client->connectHttp(std::move(options),
                      [gate](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();

                        if (method == "server/discover")
                        {
                          {
                            std::unique_lock<std::mutex> lock(gate->mutex);
                            if (gate->failFirstDiscoverWith403)
                            {
                              gate->failFirstDiscoverWith403 = false;
                              http::ServerResponse forbidden;
                              forbidden.statusCode = kStatusForbidden;
                              http::setHeader(forbidden.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope")");
                              return forbidden;
                            }
                            ++gate->discoverPostStartCount;
                            gate->probeInFlight = true;
                            gate->cv.notify_all();
                            static_cast<void>(gate->cv.wait_for(lock, std::chrono::seconds(10), [&gate]() -> bool { return gate->releaseProbe; }));
                          }
                          mcp::jsonrpc::JsonValue err = mcp::jsonrpc::JsonValue::object();
                          err["jsonrpc"] = "2.0";
                          err["id"] = body["id"];
                          err["error"] = mcp::jsonrpc::JsonValue::object();
                          err["error"]["code"] = -32601;
                          err["error"]["message"] = "Method not found";
                          http::ServerResponse response;
                          response.statusCode = kStatusOk;
                          http::setHeader(response.headers, http::kHeaderContentType, "application/json");
                          response.body = err.to_string();
                          return response;
                        }

                        {
                          const std::scoped_lock lock(gate->mutex);
                          ++gate->nonDiscoverRequestsSent;
                        }
                        return make401HttpResponse();
                      });

  REQUIRE_THROWS_AS(client->start(), http::HttpStatusError);

  std::atomic<int> failures {0};
  std::vector<std::thread> threads;
  ScopedStatelessThreadJoin joinGuard(threads);

  // Thread 0 starts the single probe via callTool().
  threads.emplace_back(
    [&client, &failures]() -> void
    {
      try
      {
        static_cast<void>(client->callTool("echo"));
      }
      catch (const std::exception &)
      {
        ++failures;
      }
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->probeInFlight; }));
  }

  auto launchCaller = [&threads, &gate, &failures](std::function<void()> fn) -> void
  {
    threads.emplace_back(
      [&gate, &failures, fn = std::move(fn)]() -> void
      {
        {
          const std::scoped_lock lock(gate->mutex);
          ++gate->callersEntered;
        }
        gate->cv.notify_all();
        try
        {
          fn();
        }
        catch (const std::exception &)
        {
          ++failures;
        }
      });
  };

  launchCaller([&client]() -> void { static_cast<void>(client->getPrompt("hello")); });
  launchCaller([&client]() -> void { static_cast<void>(client->readResource("test://doc")); });
  launchCaller(
    [&client]() -> void
    {
      mcp::server::SubscriptionFilter filter;
      filter.toolsListChanged = true;
      static_cast<void>(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}));
    });

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    REQUIRE(gate->cv.wait_for(lock, std::chrono::seconds(5), [&gate]() -> bool { return gate->callersEntered == 3; }));
    gate->releaseProbe = true;
  }
  gate->cv.notify_all();

  for (std::thread &worker : threads)
  {
    worker.join();
  }

  REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kLegacy);
  {
    const std::scoped_lock lock(gate->mutex);
    REQUIRE(gate->discoverPostStartCount == 1);
    REQUIRE(gate->nonDiscoverRequestsSent == 0);
  }
  REQUIRE(failures.load() == 4);
  client->stop();
}

TEST_CASE("stateless client: concurrent 401 rotation never pairs an old token with the post-rotation context key", "[client][stateless][caching][F1-N-621]")
{
  // Simulates a concurrent 401 rotation happening between provider->accessToken()
  // returning tok-A on Thread A and provider->authorizationContext() being queried.
  struct TornRotationProvider final : public mcp::auth::AccessTokenProvider
  {
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::string token = "tok-A";
    std::string context = "ctx-A";
    bool armRaceOnNextAccessToken = false;
    bool threadAGotToken = false;
    bool rotated = false;

    [[nodiscard]] auto accessToken() -> std::optional<std::string> override
    {
      std::unique_lock<std::mutex> lock(mutex);
      std::string current = token;
      if (armRaceOnNextAccessToken)
      {
        armRaceOnNextAccessToken = false;
        threadAGotToken = true;
        cv.notify_all();
        // Pause BEFORE returning from accessToken() — wait until Thread B's
        // handleUnauthorized() rotates the provider to tok-B / ctx-B!
        static_cast<void>(cv.wait_for(lock, std::chrono::seconds(10), [this]() -> bool { return rotated; }));
      }
      return current;
    }

    auto handleUnauthorized(const mcp::auth::AccessTokenRejection &) -> void override
    {
      {
        const std::scoped_lock lock(mutex);
        token = "tok-B";
        context = "ctx-B";
        rotated = true;
      }
      cv.notify_all();
    }

    [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
    {
      const std::scoped_lock lock(mutex);
      return context;
    }
  };

  auto provider = std::make_shared<TornRotationProvider>();
  struct ServerState
  {
    std::mutex mutex;
    int toolsHitsForA = 0;
    int toolsHitsForB = 0;
  };
  const auto state = std::make_shared<ServerState>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  options.accessTokenProvider = provider;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();
                        const std::optional<std::string> auth = http::getHeader(request.headers, http::kHeaderAuthorization);
                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeFullCapabilitiesDiscoverResult());
                        }
                        if (method == "resources/list")
                        {
                          // Trigger 401 on tok-A so Thread B calls handleUnauthorized() and rotates to tok-B.
                          if (!auth.has_value() || *auth == "Bearer tok-A")
                          {
                            return make401HttpResponse();
                          }
                          return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "B"));
                        }
                        if (method == "tools/list")
                        {
                          const std::scoped_lock lock(state->mutex);
                          if (auth.has_value() && *auth == "Bearer tok-A")
                          {
                            ++state->toolsHitsForA;
                            return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "A"));
                          }
                          if (auth.has_value() && *auth == "Bearer tok-B")
                          {
                            ++state->toolsHitsForB;
                            return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "B"));
                          }
                        }
                        return make401HttpResponse();
                      });
  client->start();

  {
    const std::scoped_lock lock(provider->mutex);
    provider->armRaceOnNextAccessToken = true;
  }

  std::string threadATool;
  std::vector<std::thread> workers;
  ScopedStatelessThreadJoin joinGuard(workers);
  workers.emplace_back(
    [&client, &threadATool]() -> void
    {
      const auto listed = client->listTools();
      if (!listed.tools.empty())
      {
        threadATool = listed.tools.front().name;
      }
    });

  {
    std::unique_lock<std::mutex> lock(provider->mutex);
    REQUIRE(provider->cv.wait_for(lock, std::chrono::seconds(5), [&provider]() -> bool { return provider->threadAGotToken; }));
  }

  // Thread B gets 401 on resources/list and rotates provider to tok-B / ctx-B
  // while Thread A holds tok-A and has not yet queried authorizationContext().
  const auto resourcesB = client->listResources();
  REQUIRE(resourcesB.resources.front().name == "res-B");

  for (std::thread &worker : workers)
  {
    worker.join();
  }
  REQUIRE(threadATool == "tool-A");

  // Now authenticated as tok-B / ctx-B: listTools() MUST NOT serve tool-A from ctx-B's cache!
  const auto toolsB = client->listTools();
  REQUIRE(toolsB.tools.front().name == "tool-B");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->toolsHitsForA == 1);
    REQUIRE(state->toolsHitsForB == 1);
  }
  client->stop();
}

TEST_CASE("stateless client: accessTokenWithContext pairs token and context atomically across concurrent 401 rotation", "[client][stateless][caching][F1-P-620]")
{
  struct AtomicRotationProvider final : public mcp::auth::AccessTokenProvider
  {
    mutable std::mutex mutex;
    std::string token = "tok-A";
    std::string context = "ctx-A";
    int atomicReads = 0;

    [[nodiscard]] auto accessToken() -> std::optional<std::string> override
    {
      const std::scoped_lock lock(mutex);
      return token;
    }

    [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
    {
      const std::scoped_lock lock(mutex);
      ++atomicReads;
      return TokenWithContext {token, context};
    }

    auto handleUnauthorized(const mcp::auth::AccessTokenRejection &) -> void override
    {
      const std::scoped_lock lock(mutex);
      token = "tok-B";
      context = "ctx-B";
    }

    [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
    {
      const std::scoped_lock lock(mutex);
      return context;
    }

    auto setCredentials(std::string newToken, std::string newContext) -> void
    {
      const std::scoped_lock lock(mutex);
      token = std::move(newToken);
      context = std::move(newContext);
    }
  };

  struct ServerState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool gateToolsA = true;
    bool toolsAInFlight = false;
    bool releaseToolsA = false;
    int toolsHitsForA = 0;
    int toolsHitsForB = 0;
  };
  const auto provider = std::make_shared<AtomicRotationProvider>();
  const auto state = std::make_shared<ServerState>();

  auto client = Client::create();
  client->setProtocolMode(ClientProtocolMode::kStateless);
  http::StreamableHttpClientOptions options;
  options.endpointUrl = "https://mcp.example.com/mcp";
  options.enableGetListen = false;
  options.serializeExecutorCalls = false;
  options.accessTokenProvider = provider;
  client->connectHttp(std::move(options),
                      [state](const http::ServerRequest &request) -> http::ServerResponse
                      {
                        const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                        const std::string method = body["method"].as<std::string>();
                        const std::optional<std::string> auth = http::getHeader(request.headers, http::kHeaderAuthorization);
                        if (method == "server/discover")
                        {
                          return makeJsonHttpResponse(body["id"], makeFullCapabilitiesDiscoverResult());
                        }
                        if (method == "resources/list")
                        {
                          if (!auth.has_value() || *auth == "Bearer tok-A")
                          {
                            return make401HttpResponse();
                          }
                          return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "B"));
                        }
                        if (method == "tools/list")
                        {
                          if (auth.has_value() && *auth == "Bearer tok-A")
                          {
                            std::unique_lock<std::mutex> lock(state->mutex);
                            ++state->toolsHitsForA;
                            if (state->gateToolsA)
                            {
                              state->gateToolsA = false;
                              state->toolsAInFlight = true;
                              state->cv.notify_all();
                              static_cast<void>(state->cv.wait_for(lock, std::chrono::seconds(10), [&state]() -> bool { return state->releaseToolsA; }));
                            }
                            return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "A"));
                          }
                          if (auth.has_value() && *auth == "Bearer tok-B")
                          {
                            const std::scoped_lock lock(state->mutex);
                            ++state->toolsHitsForB;
                            return makeJsonHttpResponse(body["id"], makePrivateCachedPayload(method, "B"));
                          }
                        }
                        return make401HttpResponse();
                      });
  client->start();

  std::string threadATool;
  std::vector<std::thread> workers;
  ScopedStatelessThreadJoin joinGuard(workers);
  workers.emplace_back(
    [&client, &threadATool]() -> void
    {
      const auto listed = client->listTools();
      if (!listed.tools.empty())
      {
        threadATool = listed.tools.front().name;
      }
    });

  {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->cv.wait_for(lock, std::chrono::seconds(5), [&state]() -> bool { return state->toolsAInFlight; }));
  }

  // Rotate to tok-B / ctx-B via a concurrent 401 while Request A is in flight at the server.
  const auto resourcesB = client->listResources();
  REQUIRE(resourcesB.resources.front().name == "res-B");

  {
    const std::scoped_lock lock(state->mutex);
    state->releaseToolsA = true;
  }
  state->cv.notify_all();

  for (std::thread &worker : workers)
  {
    worker.join();
  }
  REQUIRE(threadATool == "tool-A");

  // Under ctx-B: must fetch fresh tool-B (never served tool-A).
  const auto toolsB = client->listTools();
  REQUIRE(toolsB.tools.front().name == "tool-B");

  // Switch back to tok-A / ctx-A: Request A's atomic capture cached tool-A under ctx-A (cache hit!).
  provider->setCredentials("tok-A", "ctx-A");
  const auto cachedToolsA = client->listTools();
  REQUIRE(cachedToolsA.tools.front().name == "tool-A");
  {
    const std::scoped_lock lock(state->mutex);
    REQUIRE(state->toolsHitsForA == 1);
    REQUIRE(state->toolsHitsForB == 1);
  }
  {
    const std::scoped_lock lock(provider->mutex);
    REQUIRE(provider->atomicReads >= 3);
  }
  client->stop();
}

TEST_CASE("stateless client: gated calls before start or after stop fail without latching legacy mode", "[client][stateless][F1-N-894]")
{
  SECTION("1. Gated calls before start() fail with transport error, send no HTTP requests, and allow start() to probe stateless")
  {
    const auto discoverCalls = std::make_shared<std::atomic<int>>(0);
    const auto totalCalls = std::make_shared<std::atomic<int>>(0);

    auto client = Client::create();
    client->setProtocolMode(ClientProtocolMode::kStateless);
    http::StreamableHttpClientOptions options;
    options.endpointUrl = "https://mcp.example.com/mcp";
    options.enableGetListen = false;
    client->connectHttp(std::move(options),
                        [discoverCalls, totalCalls](const http::ServerRequest &request) -> http::ServerResponse
                        {
                          totalCalls->fetch_add(1);
                          const mcp::jsonrpc::JsonValue body = mcp::jsonrpc::JsonValue::parse(request.body);
                          const std::string method = body["method"].as<std::string>();
                          if (method == "server/discover")
                          {
                            discoverCalls->fetch_add(1);
                            return makeJsonHttpResponse(body["id"], makeFullCapabilitiesDiscoverResult());
                          }
                          if (method == "tools/list")
                          {
                            mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                            result["resultType"] = mcp::sdk::kResultTypeComplete;
                            result["tools"] = mcp::jsonrpc::JsonValue::array();
                            result["ttlMs"] = std::int64_t {0};
                            result["cacheScope"] = "private";
                            return makeJsonHttpResponse(body["id"], std::move(result));
                          }
                          return make401HttpResponse();
                        });

    // Not started yet: gated calls must fail with transport error (not
    // LifecycleError and not "requires stateless protocol mode"), send nothing,
    // and NOT latch activeProtocolMode() to kLegacy.
    auto requireNotRunningRuntimeError = [](const std::function<void()> &fn) -> void
    {
      bool threwRuntime = false;
      bool threwLifecycle = false;
      std::string message;
      try
      {
        fn();
      }
      catch (const mcp::lifecycle::session::LifecycleError &err)
      {
        threwLifecycle = true;
        message = err.what();
      }
      catch (const std::runtime_error &err)
      {
        threwRuntime = true;
        message = err.what();
      }
      REQUIRE_FALSE(threwLifecycle);
      REQUIRE(threwRuntime);
      REQUIRE(message.find("requires stateless protocol mode") == std::string::npos);
    };

    requireNotRunningRuntimeError([&client]() -> void { static_cast<void>(client->listTools()); });
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

    requireNotRunningRuntimeError([&client]() -> void { static_cast<void>(client->callTool("echo")); });
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

    requireNotRunningRuntimeError([&client]() -> void { client->sendNotification("notifications/ping", mcp::jsonrpc::JsonValue::object()); });
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

    requireNotRunningRuntimeError(
      [&client]() -> void
      {
        mcp::server::SubscriptionFilter filter;
        filter.toolsListChanged = true;
        static_cast<void>(client->listen(filter, [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void {}));
      });
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
    REQUIRE(totalCalls->load() == 0);

    // Now start() must still probe and succeed in stateless mode!
    client->start();
    REQUIRE(discoverCalls->load() == 1);
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
    const auto listed = client->listTools();
    REQUIRE(listed.tools.empty());
    client->stop();
  }

  SECTION("2. Gated calls after stop() (with unresolved probe) fail with pre-round-2 errors without latching legacy")
  {
    auto client = Client::create();
    client->setProtocolMode(ClientProtocolMode::kStateless);
    http::StreamableHttpClientOptions options;
    options.endpointUrl = "https://mcp.example.com/mcp";
    options.enableGetListen = false;
    client->connectHttp(std::move(options),
                        [](const http::ServerRequest &) -> http::ServerResponse
                        {
                          http::ServerResponse forbidden;
                          forbidden.statusCode = kStatusForbidden;
                          http::setHeader(forbidden.headers, http::kHeaderWwwAuthenticate, R"(Bearer error="insufficient_scope")");
                          return forbidden;
                        });

    // 403 leaves the era probe unresolved (probeAttempted_ == false, activeMode_ == kStateless).
    REQUIRE_THROWS_AS(client->start(), http::HttpStatusError);
    client->stop();

    const auto sendResp = client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get();
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(sendResp));
    REQUIRE_THAT(std::get<mcp::jsonrpc::ErrorResponse>(sendResp).error.message, Catch::Matchers::ContainsSubstring("Failed to send outbound request"));
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

    bool threwLifecycle = false;
    bool threwRuntime = false;
    try
    {
      static_cast<void>(client->callTool("echo"));
    }
    catch (const mcp::lifecycle::session::LifecycleError &)
    {
      threwLifecycle = true;
    }
    catch (const std::runtime_error &)
    {
      threwRuntime = true;
    }
    REQUIRE_FALSE(threwLifecycle);
    REQUIRE(threwRuntime);
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);

    REQUIRE_THROWS_AS(client->sendNotification("notifications/ping", mcp::jsonrpc::JsonValue::object()), std::runtime_error);
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  }
}

TEST_CASE("stateless client: pre-start request concurrent with start probes once and fails as not started", "[client][stateless][F1-P-970]")
{
  static constexpr std::chrono::seconds kBoundWait {5};

  struct GateState
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool running = false;
    bool gateNotRunningIsRunning = false;
    bool flipSequenceMode = false;
    bool threadAGated = false;
    bool releaseThreadA = false;
    bool startCompleted = false;
    std::optional<std::thread::id> threadAId;
    int threadAIsRunningCalls = 0;
    int otherThreadIsRunningCalls = 0;
    int discoverCalls = 0;
    int toolsListCalls = 0;
  };

  class GatedPreStartTransport final : public mcp::transport::Transport
  {
  public:
    GatedPreStartTransport(std::weak_ptr<Client> client, std::shared_ptr<GateState> state)
      : client_(std::move(client))
      , state_(std::move(state))
    {
    }

    auto attach(std::weak_ptr<mcp::Session> session) -> void override { static_cast<void>(session); }

    auto start() -> void override
    {
      {
        const std::scoped_lock lock(state_->mutex);
        state_->running = true;
      }
      state_->cv.notify_all();
    }

    auto stop() noexcept -> void override
    {
      try
      {
        {
          const std::scoped_lock lock(state_->mutex);
          state_->running = false;
          state_->releaseThreadA = true;
        }
        state_->cv.notify_all();
      }
      catch (...)
      {
        // noexcept guarantee
      }
    }

    auto isRunning() const noexcept -> bool override
    {
      try
      {
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (state_->gateNotRunningIsRunning && !state_->running)
        {
          const bool snapshot = state_->running;
          state_->gateNotRunningIsRunning = false;
          state_->threadAGated = true;
          state_->cv.notify_all();
          static_cast<void>(state_->cv.wait_for(lock, kBoundWait, [this]() -> bool { return state_->releaseThreadA; }));
          return snapshot;
        }
        if (state_->flipSequenceMode && state_->threadAId.has_value())
        {
          if (std::this_thread::get_id() == *state_->threadAId)
          {
            ++state_->threadAIsRunningCalls;
            if (state_->threadAIsRunningCalls == 1)
            {
              return true;
            }
            if (state_->threadAIsRunningCalls == 2)
            {
              state_->threadAGated = true;
              state_->cv.notify_all();
              static_cast<void>(state_->cv.wait_for(lock, kBoundWait, [this]() -> bool { return state_->releaseThreadA; }));
              return false;
            }
            return false;
          }
          ++state_->otherThreadIsRunningCalls;
          state_->cv.notify_all();
        }
        return state_->running;
      }
      catch (...)
      {
        return false;
      }
    }

    auto send(mcp::jsonrpc::Message message) -> void override
    {
      {
        const std::scoped_lock lock(state_->mutex);
        if (!state_->running)
        {
          throw std::runtime_error("GatedPreStartTransport is not running");
        }
      }

      if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
      {
        return;
      }

      const auto &request = std::get<mcp::jsonrpc::Request>(message);
      const std::shared_ptr<Client> client = client_.lock();
      if (!client)
      {
        return;
      }

      if (request.method == "server/discover")
      {
        {
          const std::scoped_lock lock(state_->mutex);
          ++state_->discoverCalls;
        }
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = makeFullCapabilitiesDiscoverResult();
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Response {std::move(response)}));
        return;
      }

      if (request.method == "tools/list")
      {
        {
          const std::scoped_lock lock(state_->mutex);
          ++state_->toolsListCalls;
        }
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        result["tools"] = mcp::jsonrpc::JsonValue::array();
        result["ttlMs"] = std::int64_t {0};
        result["cacheScope"] = "private";
        mcp::jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = std::move(result);
        static_cast<void>(client->handleResponse(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Response {std::move(response)}));
      }
    }

  private:
    std::weak_ptr<Client> client_;
    std::shared_ptr<GateState> state_;
  };

  struct ReleaseGuard
  {
    std::shared_ptr<GateState> state;
    ~ReleaseGuard() noexcept
    {
      try
      {
        if (state)
        {
          {
            const std::scoped_lock lock(state->mutex);
            state->releaseThreadA = true;
          }
          state->cv.notify_all();
        }
      }
      catch (...)
      {
        // noexcept
      }
    }
  };

  SECTION("1. Pre-start request never publishes probe placeholder and fails with not-started error while concurrent start probes once")
  {
    const auto state = std::make_shared<GateState>();
    state->gateNotRunningIsRunning = true;

    auto client = Client::create();
    client->setProtocolMode(ClientProtocolMode::kStateless);
    auto transport = std::make_shared<GatedPreStartTransport>(client, state);
    client->attachTransport(transport);

    std::mutex resultMutex;
    std::optional<mcp::jsonrpc::Response> threadAResponse;
    std::exception_ptr threadAException;
    std::exception_ptr threadBException;

    std::vector<std::thread> workers;
    ScopedStatelessThreadJoin joinGuard(workers);
    const ReleaseGuard releaseGuard {state};

    workers.emplace_back(
      [&client, &resultMutex, &threadAResponse, &threadAException]() -> void
      {
        try
        {
          mcp::jsonrpc::Response response = client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get();
          const std::scoped_lock lock(resultMutex);
          threadAResponse = std::move(response);
        }
        catch (...)
        {
          const std::scoped_lock lock(resultMutex);
          threadAException = std::current_exception();
        }
      });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kBoundWait, [&state]() -> bool { return state->threadAGated; }));
    }

    workers.emplace_back(
      [&client, state, &resultMutex, &threadBException]() -> void
      {
        try
        {
          client->start();
        }
        catch (...)
        {
          const std::scoped_lock lock(resultMutex);
          threadBException = std::current_exception();
        }
        {
          const std::scoped_lock lock(state->mutex);
          state->startCompleted = true;
        }
        state->cv.notify_all();
      });

    bool startFinishedWhileThreadAGated = false;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      startFinishedWhileThreadAGated = state->cv.wait_for(lock, kBoundWait, [&state]() -> bool { return state->startCompleted; });
      state->releaseThreadA = true;
    }
    state->cv.notify_all();

    for (std::thread &worker : workers)
    {
      worker.join();
    }

    REQUIRE(threadAException == nullptr);
    REQUIRE(threadBException == nullptr);
    REQUIRE(startFinishedWhileThreadAGated);
    {
      const std::scoped_lock lock(state->mutex);
      REQUIRE(state->discoverCalls == 1);
      REQUIRE(state->toolsListCalls == 0);
    }
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
    REQUIRE(threadAResponse.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*threadAResponse));
    const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(*threadAResponse).error;
    REQUIRE_THAT(error.message, Catch::Matchers::ContainsSubstring("Failed to send outbound request"));
    REQUIRE(error.data.has_value());
    REQUIRE(error.data->is_string());
    REQUIRE_THAT(error.data->as_string(), Catch::Matchers::ContainsSubstring("must be running"));

    // Subsequent request after start() succeeds without re-probing.
    const auto listed = client->listTools();
    REQUIRE(listed.tools.empty());
    {
      const std::scoped_lock lock(state->mutex);
      REQUIRE(state->discoverCalls == 1);
      REQUIRE(state->toolsListCalls == 1);
    }
    client->stop();
  }

  SECTION("2. Waiter re-checks and runs probe when an in-flight probe attempt settles unresolved")
  {
    const auto state = std::make_shared<GateState>();
    state->running = true;
    state->flipSequenceMode = true;

    auto client = Client::create();
    client->setProtocolMode(ClientProtocolMode::kStateless);
    auto transport = std::make_shared<GatedPreStartTransport>(client, state);
    client->attachTransport(transport);

    std::mutex resultMutex;
    std::optional<mcp::jsonrpc::Response> threadAResponse;
    std::exception_ptr threadAException;
    std::exception_ptr threadBException;

    std::vector<std::thread> workers;
    ScopedStatelessThreadJoin joinGuard(workers);
    const ReleaseGuard releaseGuard {state};

    workers.emplace_back(
      [&client, state, &resultMutex, &threadAResponse, &threadAException]() -> void
      {
        {
          const std::scoped_lock lock(state->mutex);
          state->threadAId = std::this_thread::get_id();
        }
        try
        {
          mcp::jsonrpc::Response response = client->sendRequest("tools/list", mcp::jsonrpc::JsonValue::object()).get();
          const std::scoped_lock lock(resultMutex);
          threadAResponse = std::move(response);
        }
        catch (...)
        {
          const std::scoped_lock lock(resultMutex);
          threadAException = std::current_exception();
        }
      });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kBoundWait, [&state]() -> bool { return state->threadAGated; }));
    }

    workers.emplace_back(
      [&client, &resultMutex, &threadBException]() -> void
      {
        try
        {
          client->start();
        }
        catch (...)
        {
          const std::scoped_lock lock(resultMutex);
          threadBException = std::current_exception();
        }
      });

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      REQUIRE(state->cv.wait_for(lock, kBoundWait, [&state]() -> bool { return state->otherThreadIsRunningCalls >= 1; }));
      state->releaseThreadA = true;
    }
    state->cv.notify_all();

    for (std::thread &worker : workers)
    {
      worker.join();
    }

    REQUIRE(threadAException == nullptr);
    REQUIRE(threadBException == nullptr);
    {
      const std::scoped_lock lock(state->mutex);
      REQUIRE(state->discoverCalls == 1);
      REQUIRE(state->toolsListCalls == 0);
    }
    REQUIRE(client->activeProtocolMode() == ClientProtocolMode::kStateless);
    REQUIRE(threadAResponse.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*threadAResponse));
    client->stop();
  }
}

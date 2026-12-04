// Tasks extension (io.modelcontextprotocol/tasks) on the wire: every modern
// task message parses through the real message parser and the Streamable
// HTTP path, validated against the vendored ext-tasks schema.json (TSK-26,
// defect D1).

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/task_status.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;

auto modernMeta(bool declareTasks) -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  if (declareTasks)
  {
    capabilities["extensions"] = JsonValue::object();
    capabilities["extensions"][std::string(mcp::util::kTasksExtensionId)] = JsonValue::object();
  }

  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(kModernVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilities);
  return meta;
}

auto modernRequestText(std::int64_t id, std::string_view method, JsonValue params, bool declareTasks = true) -> std::string
{
  params["_meta"] = modernMeta(declareTasks);
  JsonValue request = JsonValue::object();
  request["jsonrpc"] = "2.0";
  request["id"] = id;
  request["method"] = std::string(method);
  request["params"] = std::move(params);
  std::string text;
  request.dump(text);
  return text;
}

auto taskIdParams(std::string taskId) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["taskId"] = std::move(taskId);
  return params;
}

auto acceptedElicitation() -> JsonValue
{
  JsonValue response = JsonValue::object();
  response["action"] = "accept";
  response["content"] = JsonValue::object();
  response["content"]["name"] = "Luca";
  return response;
}

auto makePost(std::string body, std::string_view method, const std::optional<std::string> &mcpName) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAccept, "application/json, text/event-stream");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(kModernVersion));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(method));
  if (mcpName.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, *mcpName);
  }
  return request;
}

auto runnerOptions() -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.endpoint.port = 0;
  return options;
}

auto httpClient(std::uint16_t port) -> mcp_http::HttpClientRuntime
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
  return mcp_http::HttpClientRuntime(std::move(options));
}

/// Server with the tasks extension and one tool that always runs as a task.
auto taskServerFactory() -> mcp::server::ServerFactory
{
  return []() -> std::shared_ptr<mcp::server::Server>
  {
    mcp::server::ServerConfiguration configuration;
    configuration.capabilities =
      mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
    configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
    auto server = mcp::server::Server::create(std::move(configuration));

    mcp::server::ToolDefinition definition;
    definition.name = "slow_compute";
    definition.inputSchema = JsonValue::object();
    definition.inputSchema["type"] = "object";
    definition.execution = JsonValue::object();
    (*definition.execution)["taskSupport"] = "required";
    server->registerTool(std::move(definition), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("done"); });
    return server;
  };
}

auto successResult(const mcp_http::ServerResponse &response) -> std::optional<JsonValue>
{
  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
  if (!std::holds_alternative<mcp::jsonrpc::SuccessResponse>(message))
  {
    return std::nullopt;
  }
  return std::get<mcp::jsonrpc::SuccessResponse>(message).result;
}

}  // namespace

TEST_CASE("TSK-26: modern tasks/get, tasks/update and tasks/cancel parse through the message parser", "[ext][ext_tasks][TSK-P-260]")
{
  const mcp::jsonrpc::Message get = mcp::jsonrpc::parseMessage(modernRequestText(1, "tasks/get", taskIdParams("task-1")));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Request>(get));
  REQUIRE(std::get<mcp::jsonrpc::Request>(get).method == "tasks/get");
  REQUIRE(std::get<mcp::jsonrpc::Request>(get).params.value()["taskId"].as<std::string>() == "task-1");

  JsonValue updateParams = taskIdParams("task-1");
  updateParams["inputResponses"] = JsonValue::object();
  updateParams["inputResponses"]["name"] = acceptedElicitation();
  const mcp::jsonrpc::Message update = mcp::jsonrpc::parseMessage(modernRequestText(2, "tasks/update", updateParams));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Request>(update));
  REQUIRE(std::get<mcp::jsonrpc::Request>(update).params.value()["inputResponses"]["name"]["action"].as<std::string>() == "accept");

  const mcp::jsonrpc::Message cancel = mcp::jsonrpc::parseMessage(modernRequestText(3, "tasks/cancel", taskIdParams("task-1")));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Request>(cancel));
  REQUIRE(std::get<mcp::jsonrpc::Request>(cancel).method == "tasks/cancel");

  // notifications/tasks carries a complete DetailedTask.
  JsonValue notification = JsonValue::object();
  notification["jsonrpc"] = "2.0";
  notification["method"] = "notifications/tasks";
  notification["params"] = taskIdParams("task-1");
  notification["params"]["status"] = "completed";
  notification["params"]["createdAt"] = "2026-07-28T10:00:00Z";
  notification["params"]["lastUpdatedAt"] = "2026-07-28T10:00:01Z";
  notification["params"]["ttlMs"] = JsonValue::null();
  notification["params"]["result"] = JsonValue::object();
  notification["params"]["result"]["content"] = JsonValue::array();
  std::string notificationText;
  notification.dump(notificationText);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(mcp::jsonrpc::parseMessage(notificationText)));
}

TEST_CASE("TSK-26: task messages that violate the vendored ext-tasks schema are rejected", "[ext][ext_tasks][TSK-N-260]")
{
  // tasks/get without taskId.
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(modernRequestText(1, "tasks/get", JsonValue::object())), mcp::jsonrpc::MessageValidationError);

  // tasks/cancel with a non-string taskId.
  JsonValue numericId = JsonValue::object();
  numericId["taskId"] = 7;
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(modernRequestText(2, "tasks/cancel", numericId)), mcp::jsonrpc::MessageValidationError);

  // tasks/update whose inputResponses is not an object. (The values of
  // individual keys are judged by the handler, for outstanding keys only:
  // tasks.md ignores keys that were never issued, whatever they carry.)
  JsonValue updateParams = taskIdParams("task-1");
  updateParams["inputResponses"] = JsonValue::array();
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(modernRequestText(3, "tasks/update", updateParams)), mcp::jsonrpc::MessageValidationError);
  JsonValue missingResponses = taskIdParams("task-1");
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(modernRequestText(4, "tasks/update", missingResponses)), mcp::jsonrpc::MessageValidationError);

  // notifications/tasks for a failed task without the error member.
  JsonValue notification = JsonValue::object();
  notification["jsonrpc"] = "2.0";
  notification["method"] = "notifications/tasks";
  notification["params"] = taskIdParams("task-1");
  notification["params"]["status"] = "failed";
  notification["params"]["createdAt"] = "2026-07-28T10:00:00Z";
  notification["params"]["lastUpdatedAt"] = "2026-07-28T10:00:01Z";
  notification["params"]["ttlMs"] = JsonValue::null();
  std::string notificationText;
  notification.dump(notificationText);
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(notificationText), mcp::jsonrpc::MessageValidationError);
}

TEST_CASE("TSK-26: a modern tasks/get is served over Streamable HTTP", "[ext][ext_tasks][TSK-P-261]")
{
  mcp::server::StreamableHttpServerRunner runner(taskServerFactory(), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  JsonValue callParams = JsonValue::object();
  callParams["name"] = "slow_compute";
  callParams["arguments"] = JsonValue::object();
  const mcp_http::ServerResponse created = client.execute(makePost(modernRequestText(1, "tools/call", callParams), "tools/call", std::string("slow_compute")));
  REQUIRE(created.statusCode == 200);
  const std::optional<JsonValue> createdResult = successResult(created);
  REQUIRE(createdResult.has_value());
  REQUIRE((*createdResult)["resultType"].as<std::string>() == "task");
  const std::string taskId = (*createdResult)["taskId"].as<std::string>();

  const mcp_http::ServerResponse polled = client.execute(makePost(modernRequestText(2, "tasks/get", taskIdParams(taskId)), "tasks/get", taskId));
  REQUIRE(polled.statusCode == 200);
  const std::optional<JsonValue> polledResult = successResult(polled);
  REQUIRE(polledResult.has_value());
  REQUIRE((*polledResult)["resultType"].as<std::string>() == "complete");
  REQUIRE((*polledResult)["taskId"].as<std::string>() == taskId);

  const mcp_http::ServerResponse cancelled = client.execute(makePost(modernRequestText(3, "tasks/cancel", taskIdParams(taskId)), "tasks/cancel", taskId));
  REQUIRE(cancelled.statusCode == 200);
  REQUIRE(successResult(cancelled).has_value());

  runner.stop();
}

namespace
{

auto errorCode(const mcp_http::ServerResponse &response) -> std::optional<std::int32_t>
{
  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(response.body);
  if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message))
  {
    return std::nullopt;
  }
  return std::get<mcp::jsonrpc::ErrorResponse>(message).error.code;
}

}  // namespace

TEST_CASE("TSK-21: task requests with a missing or mismatched Mcp-Name are refused with HTTP 400 and -32020", "[ext][ext_tasks][TSK-N-210]")
{
  mcp::server::StreamableHttpServerRunner runner(taskServerFactory(), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  JsonValue callParams = JsonValue::object();
  callParams["name"] = "slow_compute";
  callParams["arguments"] = JsonValue::object();
  const std::optional<JsonValue> created = successResult(client.execute(makePost(modernRequestText(1, "tools/call", callParams), "tools/call", std::string("slow_compute"))));
  REQUIRE(created.has_value());
  const std::string taskId = (*created)["taskId"].as<std::string>();

  JsonValue updateParams = taskIdParams(taskId);
  updateParams["inputResponses"] = JsonValue::object();
  std::int64_t id = 10;
  for (const auto &[method, params] : {std::pair<std::string, JsonValue> {"tasks/get", taskIdParams(taskId)},
                                       std::pair<std::string, JsonValue> {"tasks/update", updateParams},
                                       std::pair<std::string, JsonValue> {"tasks/cancel", taskIdParams(taskId)}})
  {
    const mcp_http::ServerResponse missing = client.execute(makePost(modernRequestText(id++, method, params), method, std::nullopt));
    REQUIRE(missing.statusCode == 400);
    REQUIRE(errorCode(missing) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));

    const mcp_http::ServerResponse mismatched = client.execute(makePost(modernRequestText(id++, method, params), method, std::string("another-task")));
    REQUIRE(mismatched.statusCode == 400);
    REQUIRE(errorCode(mismatched) == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kHeaderMismatch));
  }

  // The refused tasks/cancel did not reach the task.
  const std::optional<JsonValue> polled = successResult(client.execute(makePost(modernRequestText(id, "tasks/get", taskIdParams(taskId)), "tasks/get", taskId)));
  REQUIRE(polled.has_value());
  REQUIRE((*polled)["status"].as<std::string>() != "cancelled");
  runner.stop();
}

TEST_CASE("TSK-15: a tasks/update naming a never-issued key with any value is acknowledged over Streamable HTTP", "[ext][ext_tasks][TSK-P-153]")
{
  mcp::server::StreamableHttpServerRunner runner(taskServerFactory(), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  JsonValue callParams = JsonValue::object();
  callParams["name"] = "slow_compute";
  callParams["arguments"] = JsonValue::object();
  const std::optional<JsonValue> created = successResult(client.execute(makePost(modernRequestText(1, "tools/call", callParams), "tools/call", std::string("slow_compute"))));
  REQUIRE(created.has_value());
  const std::string taskId = (*created)["taskId"].as<std::string>();

  // tasks-dispatch-and-envelope: an unknown key whose value is no
  // InputResponse is ignored, and the update is acknowledged.
  JsonValue updateParams = taskIdParams(taskId);
  updateParams["inputResponses"] = JsonValue::object();
  updateParams["inputResponses"]["unknown-key"] = JsonValue::parse(R"({"ignored":true})");
  const mcp_http::ServerResponse updated = client.execute(makePost(modernRequestText(2, "tasks/update", updateParams), "tasks/update", taskId));
  REQUIRE(updated.statusCode == 200);
  const std::optional<JsonValue> ack = successResult(updated);
  REQUIRE(ack.has_value());
  REQUIRE((*ack)["resultType"].as<std::string>() == "complete");

  runner.stop();
}

TEST_CASE("2026-07-28: a request refused by schema validation is answered with its own id", "[ext][ext_tasks][TSK-N-262]")
{
  mcp::server::StreamableHttpServerRunner runner(taskServerFactory(), runnerOptions());
  runner.start();
  const mcp_http::HttpClientRuntime client = httpClient(runner.localPort());

  // tasks/get without taskId fails the schema before any handler runs.
  const mcp_http::ServerResponse refused = client.execute(makePost(modernRequestText(77, "tasks/get", JsonValue::object()), "tasks/get", std::nullopt));
  REQUIRE(refused.statusCode == 400);
  const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(refused.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(message));
  const auto &error = std::get<mcp::jsonrpc::ErrorResponse>(message);
  REQUIRE(error.error.code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInvalidRequest));
  REQUIRE(error.id == std::optional<mcp::jsonrpc::RequestId>(mcp::jsonrpc::RequestId {std::int64_t {77}}));

  // Legacy revisions keep their answer without an id.
  mcp_http::ServerRequest legacy;
  legacy.method = mcp_http::ServerRequestMethod::kPost;
  legacy.path = "/mcp";
  legacy.body = R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":7}})";
  mcp_http::setHeader(legacy.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(legacy.headers, mcp_http::kHeaderAccept, "application/json, text/event-stream");
  const mcp_http::ServerResponse legacyRefused = client.execute(legacy);
  REQUIRE(legacyRefused.statusCode == 400);
  const mcp::jsonrpc::Message legacyMessage = mcp::jsonrpc::parseMessage(legacyRefused.body);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(legacyMessage));
  REQUIRE_FALSE(std::get<mcp::jsonrpc::ErrorResponse>(legacyMessage).id.has_value());

  runner.stop();
}

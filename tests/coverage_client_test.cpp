// Coverage-focused client tests: never-executed windows in src/client/client.cpp
// (brief: tmp/cov-briefs/client.md).
//
// Windows targeted:
//   - getTask/updateTask/cancelTask bodies (~3586-3612): success, server-error
//     mapping, and graceful failure after stop() (dead transport -> router
//     maps the send throw to an internal error, no hang)
//   - registerRequestHandler / registerNotificationHandler (~3794-3802) driven
//     by server-initiated requests/notifications, incl. the built-in ping
//     handler (~1725-1732) and router method-not-found
//   - sampling/createMessage task worker: handler-rejected (~1871-1875),
//     handler-throwing (~1885-1888), non-std throw escaping into the
//     asyncWorkPool catch(...) (~4145-4148), and managed-post refusal after
//     stop() (~1893-1895 + postManagedTask false path)
//   - elicitation/create task augmentation: malformed task params (~1959-1964),
//     createTask rejection via over-long ttl (~1973-1976), bad_weak_ptr
//     recovery on an unowned client (~1995-1998) and the worker's
//     client-gone branch (~2009-2013)
//   - sampling semantic validation: unbalanced tool_use/tool_result ids
//     (~1325-1331)
//   - task status observer notification failure reporting (~1715-1722)
//   - dispatchModernRequest transparent -32022 downgrade retry (~2896-2917)
//   - cached pages for listTools/listPrompts/readResource (~2949-2955,
//     ~3187-3191, ~3105-3109) and base64 blob content parsing (~699-703)
//   - makeAuthContextFingerprint execution via connectHttp bearer token
//     (~180-186) + private cache partitioning by auth context
//   - postCallbackTask catch(...) (~4187-4190) and the sendRequestAsync
//     callback std::exception catch (~3560-3563)
//
// Peers are scripted in-memory transports that reply synchronously inside
// send() or via explicit handleResponse injection (client_test.cpp pattern).
// The session auto-sends 'notifications/initialized' during the handshake, so
// no test sends it manually. No sockets, and no wait exceeds a 2 ms poll.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_initialize_configuration.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/elicitation_action.hpp>
#include <mcp/client/elicitation_context.hpp>
#include <mcp/client/form_elicitation_handler.hpp>
#include <mcp/client/form_elicitation_request.hpp>
#include <mcp/client/form_elicitation_result.hpp>
#include <mcp/client/sampling.hpp>
#include <mcp/client/sampling_create_message_context.hpp>
#include <mcp/jsonrpc/handler_types.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/success_response.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/mrtr/core_types.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/resource_content_kind.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/transport.hpp>

using namespace std::chrono_literals;

namespace
{

auto makeSession() -> std::shared_ptr<mcp::lifecycle::Session>
{
  mcp::lifecycle::session::SessionOptions options;
  options.supportedProtocolVersions = {
    std::string(mcp::sdk::kProtocolVersion20251125),
    std::string(mcp::sdk::kProtocolVersion20250618),
    std::string(mcp::sdk::kProtocolVersion20241105),
  };
  return std::make_shared<mcp::lifecycle::Session>(std::move(options));
}

auto makeInitializeResponse(const mcp::jsonrpc::RequestId &id, mcp::jsonrpc::JsonValue serverCapabilities) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
  result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  result["capabilities"] = std::move(serverCapabilities);
  mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
  serverInfo["name"] = "coverage-server";
  serverInfo["version"] = "1";
  result["serverInfo"] = std::move(serverInfo);
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return mcp::jsonrpc::Response {std::move(response)};
}

auto fullServerCapabilities() -> mcp::jsonrpc::JsonValue
{
  return mcp::jsonrpc::JsonValue::parse(R"({"tools":{},"resources":{},"prompts":{},"logging":{},"tasks":{}})");
}

/// Records outbound messages; optionally replies to requests by injecting the
/// scripted response straight back through Client::handleMessage. The session
/// completes the legacy handshake itself (it auto-sends
/// 'notifications/initialized' inside handleInitializeResponse), so tests only
/// need to send 'initialize'.
class ScriptedTransport final : public mcp::transport::Transport
{
public:
  using Responder = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;

  explicit ScriptedTransport(std::weak_ptr<mcp::client::Client> client, Responder responder = {})
    : client_(std::move(client))
    , responder_(std::move(responder))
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

  auto stop() noexcept -> void override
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
    std::shared_ptr<mcp::client::Client> client;
    {
      const std::scoped_lock lock(mutex_);
      if (!running_)
      {
        throw std::runtime_error("ScriptedTransport must be running before send().");
      }

      messages_.push_back(message);
      responder = responder_;
    }

    const auto *request = std::get_if<mcp::jsonrpc::Request>(&message);
    if (request == nullptr || !responder)
    {
      return;
    }

    if (auto resolved = client_.lock())
    {
      client = std::move(resolved);
    }
    else
    {
      return;
    }

    if (auto response = responder(*request); response.has_value())
    {
      std::visit([&client](const auto &typedResponse) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typedResponse}); }, *response);
    }
  }

  [[nodiscard]] auto messages() const -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

  [[nodiscard]] auto requestCount(std::string_view method) const -> std::size_t
  {
    std::size_t count = 0;
    for (const auto &message : messages())
    {
      if (const auto *request = std::get_if<mcp::jsonrpc::Request>(&message); request != nullptr && request->method == method)
      {
        ++count;
      }
    }

    return count;
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<mcp::client::Client> client_;
  std::weak_ptr<mcp::lifecycle::Session> attachedSession_;
  bool running_ = false;
  std::vector<mcp::jsonrpc::Message> messages_;
  Responder responder_;
};

/// Records outbound messages without replying; pairs with the explicit
/// handleResponse handshake pattern from client_test.cpp (and works for
/// clients not owned by a shared_ptr).
class RecordingTransport final : public mcp::transport::Transport
{
public:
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

  auto stop() noexcept -> void override
  {
    const std::scoped_lock lock(mutex_);
    running_ = false;
  }

  auto isRunning() const noexcept -> bool override
  {
    const std::scoped_lock lock(mutex_);
    return running_;
  }

  /// Makes send() throw: simulates a dead transport for notification failures.
  auto setFailSends(bool value) -> void
  {
    const std::scoped_lock lock(mutex_);
    failSends_ = value;
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (!running_)
    {
      throw std::runtime_error("RecordingTransport must be running before send().");
    }
    if (failSends_)
    {
      throw std::runtime_error("RecordingTransport send failed (forced)");
    }

    messages_.push_back(std::move(message));
  }

  [[nodiscard]] auto messages() const -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

  /// The first outbound request (the initialize handshake).
  [[nodiscard]] auto firstRequest() const -> mcp::jsonrpc::Request
  {
    const std::scoped_lock lock(mutex_);
    for (const auto &message : messages_)
    {
      if (const auto *request = std::get_if<mcp::jsonrpc::Request>(&message); request != nullptr)
      {
        return *request;
      }
    }

    throw std::runtime_error("RecordingTransport: no request recorded");
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<mcp::lifecycle::Session> attachedSession_;
  bool running_ = false;
  bool failSends_ = false;
  std::vector<mcp::jsonrpc::Message> messages_;
};

/// Legacy handshake over a scripted transport that answers 'initialize'
/// in-line. The session's automatic 'notifications/initialized' send is part
/// of the handshake completion.
auto legacyHandshake(const std::shared_ptr<mcp::client::Client> &client) -> bool
{
  auto response = client->sendRequest("initialize", mcp::jsonrpc::JsonValue::object()).get();
  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response);
}

/// Handshake for RecordingTransport clients: send initialize, inject the
/// response through handleResponse (client_test.cpp pattern).
auto recordedHandshake(const std::shared_ptr<mcp::client::Client> &client, const std::shared_ptr<RecordingTransport> &transport) -> bool
{
  auto initializeFuture = client->sendRequest("initialize", mcp::jsonrpc::JsonValue::object());
  const bool dispatched = client->handleResponse(mcp::jsonrpc::RequestContext {}, makeInitializeResponse(transport->firstRequest().id, fullServerCapabilities()));
  if (!dispatched)
  {
    return false;
  }

  return std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeFuture.get());
}

auto scriptedInitializeResponder() -> ScriptedTransport::Responder
{
  return [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
  {
    if (request.method != "initialize")
    {
      return std::nullopt;
    }

    return makeInitializeResponse(request.id, fullServerCapabilities());
  };
}

/// Polls a predicate with a hard deadline; 2 ms sleeps, total <= 200 ms.
template<typename Predicate>
auto pollUntil(Predicate &&predicate, std::chrono::milliseconds deadline = 200ms) -> bool
{
  const auto until = std::chrono::steady_clock::now() + deadline;
  while (std::chrono::steady_clock::now() < until)
  {
    if (predicate())
    {
      return true;
    }

    std::this_thread::sleep_for(2ms);
  }

  return predicate();
}

auto makeCapturingReporter(std::vector<std::pair<std::string, std::string>> &events, std::mutex &mutex) -> mcp::sdk::ErrorReporter
{
  return [&events, &mutex](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(mutex);
    events.emplace_back(std::string(event.component()), std::string(event.message()));
  };
}

auto findComponent(const std::vector<std::pair<std::string, std::string>> &events, std::string_view component) -> std::optional<std::string>
{
  for (const auto &[name, message] : events)
  {
    if (name == component)
    {
      return message;
    }
  }

  return std::nullopt;
}

auto statusOf(const mcp::jsonrpc::JsonValue &entry) -> std::string
{
  return entry.contains("status") && entry["status"].is_string() ? entry["status"].as<std::string>() : std::string();
}

auto basicSamplingParams() -> mcp::jsonrpc::JsonValue
{
  return mcp::jsonrpc::JsonValue::parse(R"({"messages":[{"role":"user","content":[{"type":"text","text":"hi"}]}],"maxTokens":16})");
}

auto withTask(mcp::jsonrpc::JsonValue params, mcp::jsonrpc::JsonValue task) -> mcp::jsonrpc::JsonValue
{
  params["task"] = std::move(task);
  return params;
}

/// Configures the given client (or its shared_ptr) with sampling+tasks caps.
auto applySamplingTasksCaps(mcp::client::Client &client, bool samplingCreateMessageTask = true) -> void
{
  mcp::lifecycle::session::SamplingCapability samplingCapability;
  samplingCapability.tools = true;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = true;
  tasksCapability.cancel = true;
  tasksCapability.samplingCreateMessage = samplingCreateMessageTask;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, samplingCapability, std::nullopt, tasksCapability, std::nullopt);
  client.setInitializeConfiguration(std::move(configuration));
}

}  // namespace

TEST_CASE("Coverage client: getTask/updateTask/cancelTask map server replies", "[coverage][client][tasks-api]")
{
  auto responder = [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
  {
    mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
    if (request.method == "tasks/get")
    {
      result["taskId"] = "task-get";
      result["status"] = "working";
    }
    else if (request.method == "tasks/update")
    {
      result["taskId"] = "task-up";
      result["status"] = "working";
    }
    else if (request.method == "tasks/cancel")
    {
      result["taskId"] = "task-cancel";
      result["status"] = "cancelled";
    }
    else if (request.method == "initialize")
    {
      return makeInitializeResponse(request.id, fullServerCapabilities());
    }
    else
    {
      return std::nullopt;
    }

    if (request.params.has_value())
    {
      result["echo"] = *request.params;
    }

    mcp::jsonrpc::SuccessResponse success;
    success.id = request.id;
    success.result = std::move(result);
    return mcp::jsonrpc::Response {std::move(success)};
  };

  auto client = std::make_shared<mcp::client::Client>(makeSession());
  auto transport = std::make_shared<ScriptedTransport>(std::weak_ptr<mcp::client::Client> {client}, responder);
  client->attachTransport(transport);
  client->start();
  REQUIRE(legacyHandshake(client));

  SECTION("Success responses are surfaced verbatim with the wire params echoed")
  {
    const auto response = client->getTask("task-get");
    const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&response);
    REQUIRE(success != nullptr);
    REQUIRE(success->result["taskId"].as<std::string>() == "task-get");
    REQUIRE(success->result["status"].as<std::string>() == "working");
    REQUIRE(success->result["echo"]["taskId"].as<std::string>() == "task-get");

    mcp::mrtr::InputResponses inputs;
    mcp::jsonrpc::JsonValue accept = mcp::jsonrpc::JsonValue::object();
    accept["action"] = "accept";
    inputs.insert_or_assign("approve", std::move(accept));
    const auto update = client->updateTask("task-up", std::move(inputs));
    const auto *updateSuccess = std::get_if<mcp::jsonrpc::SuccessResponse>(&update);
    REQUIRE(updateSuccess != nullptr);
    REQUIRE(updateSuccess->result["taskId"].as<std::string>() == "task-up");
    REQUIRE(updateSuccess->result["echo"]["taskId"].as<std::string>() == "task-up");
    REQUIRE(updateSuccess->result["echo"]["inputResponses"]["approve"]["action"].as<std::string>() == "accept");

    const auto cancel = client->cancelTask("task-cancel");
    const auto *cancelSuccess = std::get_if<mcp::jsonrpc::SuccessResponse>(&cancel);
    REQUIRE(cancelSuccess != nullptr);
    REQUIRE(cancelSuccess->result["status"].as<std::string>() == "cancelled");

    REQUIRE(transport->requestCount("tasks/get") == 1);
    REQUIRE(transport->requestCount("tasks/update") == 1);
    REQUIRE(transport->requestCount("tasks/cancel") == 1);
  }

  SECTION("Server error responses are returned, not thrown")
  {
    transport->setResponder(
      [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
      {
        if (request.method != "tasks/get")
        {
          return std::nullopt;
        }

        mcp::jsonrpc::ErrorResponse error;
        error.id = request.id;
        error.error.code = static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kMethodNotFound);
        error.error.message = "tasks not supported";
        return mcp::jsonrpc::Response {std::move(error)};
      });

    const auto response = client->getTask("task-missing");
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kMethodNotFound));
    REQUIRE(error->error.message == "tasks not supported");
  }

  SECTION("After stop() the call resolves to a send-failure error, never a hang")
  {
    client->stop();

    // The session no longer gates legacy sends once stopped; the dead
    // transport rejects the send and the router maps that to an internal
    // error response rather than leaving the future unresolved.
    const auto response = client->getTask("task-after-stop");
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kInternalError));
    REQUIRE_THAT(error->error.message, Catch::Matchers::ContainsSubstring("Failed to send outbound request"));

    const auto cancel = client->cancelTask("task-after-stop");
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(cancel));
  }
}

TEST_CASE("Coverage client: registered handlers answer server-initiated traffic", "[coverage][client][handlers]")
{
  auto client = std::make_shared<mcp::client::Client>(makeSession());
  auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();
  REQUIRE(recordedHandshake(client, transport));

  client->registerRequestHandler("coverage/echo",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                                   result["echo"] = request.params.value_or(mcp::jsonrpc::JsonValue::object());
                                   mcp::jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = std::move(result);
                                   std::promise<mcp::jsonrpc::Response> promise;
                                   promise.set_value(mcp::jsonrpc::Response {std::move(response)});
                                   return promise.get_future();
                                 });

  auto notified = std::make_shared<std::atomic<int>>(0);
  client->registerNotificationHandler("coverage/ping", [notified](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { notified->fetch_add(1); });

  const std::size_t before = transport->messages().size();

  SECTION("Registered request handler responds through the outbound sender")
  {
    mcp::jsonrpc::Request echoRequest;
    echoRequest.id = std::int64_t {9101};
    echoRequest.method = "coverage/echo";
    echoRequest.params = mcp::jsonrpc::JsonValue::parse(R"({"hello":"world"})");
    client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {echoRequest});

    // The router completes inbound requests on its completion pool: poll for
    // the outbound response instead of sleeping a fixed amount.
    REQUIRE(pollUntil([&] { return transport->messages().size() == before + 1; }));
    const auto messages = transport->messages();
    const auto *response = std::get_if<mcp::jsonrpc::SuccessResponse>(&messages.back());
    REQUIRE(response != nullptr);
    REQUIRE(response->id == mcp::jsonrpc::RequestId {std::int64_t {9101}});
    REQUIRE(response->result["echo"]["hello"].as<std::string>() == "world");
  }

  SECTION("Built-in ping answers with an empty object result")
  {
    mcp::jsonrpc::Request pingRequest;
    pingRequest.id = std::int64_t {9102};
    pingRequest.method = "ping";
    client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {pingRequest});

    REQUIRE(pollUntil([&] { return transport->messages().size() == before + 1; }));
    const auto messages = transport->messages();
    const auto *response = std::get_if<mcp::jsonrpc::SuccessResponse>(&messages.back());
    REQUIRE(response != nullptr);
    REQUIRE(response->result.is_object());
    REQUIRE(response->result.empty());
  }

  SECTION("Unknown server-initiated method is rejected with method-not-found")
  {
    mcp::jsonrpc::Request unknownRequest;
    unknownRequest.id = std::int64_t {9103};
    unknownRequest.method = "coverage/nope";
    client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {unknownRequest});

    REQUIRE(pollUntil([&] { return transport->messages().size() == before + 1; }));
    const auto messages = transport->messages();
    const auto *response = std::get_if<mcp::jsonrpc::ErrorResponse>(&messages.back());
    REQUIRE(response != nullptr);
    REQUIRE(response->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kMethodNotFound));
  }

  SECTION("Registered notification handler fires exactly once per notification")
  {
    mcp::jsonrpc::Notification notification;
    notification.method = "coverage/ping";
    client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {notification});
    client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {notification});
    REQUIRE(pollUntil([&] { return notified->load() == 2; }));
    REQUIRE(transport->messages().size() == before);
  }
}

TEST_CASE("Coverage client: sampling task workers report rejections and failures", "[coverage][client][tasks-sampling]")
{
  std::vector<std::pair<std::string, std::string>> reported;
  std::mutex reportedMutex;

  auto client = std::make_shared<mcp::client::Client>(makeSession(), makeCapturingReporter(reported, reportedMutex));
  auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();
  applySamplingTasksCaps(*client);
  REQUIRE(recordedHandshake(client, transport));

  auto makeCreate = [](std::int64_t id, mcp::jsonrpc::JsonValue params) -> mcp::jsonrpc::Request
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "sampling/createMessage";
    request.params = std::move(params);
    return request;
  };

  // Unique inbound request ids per poll iteration: the router rejects
  // duplicate ids from the same sender.
  auto taskStatusOf = [counter = std::make_shared<std::int64_t>(9800)](const std::shared_ptr<mcp::client::Client> &target, const std::string &taskId) -> std::string
  {
    mcp::jsonrpc::Request listRequest;
    listRequest.id = ++*counter;
    listRequest.method = "tasks/list";
    listRequest.params = mcp::jsonrpc::JsonValue::object();
    const auto page = target->handleRequest(mcp::jsonrpc::RequestContext {}, listRequest).get();
    const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&page);
    if (success == nullptr || !success->result.contains("tasks"))
    {
      return {};
    }

    for (const auto &entry : success->result["tasks"].array_range())
    {
      if (entry.contains("taskId") && entry["taskId"].is_string() && entry["taskId"].as<std::string>() == taskId)
      {
        return statusOf(entry);
      }
    }

    return {};
  };

  auto createTaskResult = [](std::int64_t id, const std::string &taskId) -> mcp::jsonrpc::Request
  {
    mcp::jsonrpc::Request resultRequest;
    resultRequest.id = id;
    resultRequest.method = "tasks/result";
    resultRequest.params = mcp::jsonrpc::JsonValue::object();
    (*resultRequest.params)["taskId"] = taskId;
    return resultRequest;
  };

  SECTION("Handler rejection surfaces as a task error with code -1")
  {
    client->setSamplingCreateMessageHandler([](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
                                            { return std::nullopt; });

    const auto accepted = client->handleRequest(mcp::jsonrpc::RequestContext {}, makeCreate(9301, withTask(basicSamplingParams(), mcp::jsonrpc::JsonValue::object()))).get();
    const auto *accept = std::get_if<mcp::jsonrpc::SuccessResponse>(&accepted);
    REQUIRE(accept != nullptr);
    REQUIRE(accept->result.contains("task"));
    const std::string taskId = accept->result["task"]["taskId"].as<std::string>();

    // tasks/result blocks until the worker settles the task (bounded by the
    // pool actually running; verified by the second poll below not hanging).
    const auto terminal = client->handleRequest(mcp::jsonrpc::RequestContext {}, createTaskResult(9302, taskId)).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&terminal);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.code == -1);
    REQUIRE(error->error.message == "User rejected sampling request");
    REQUIRE(taskStatusOf(client, taskId) == "failed");
  }

  SECTION("Handler exceptions are captured into the task as an internal error")
  {
    client->setSamplingCreateMessageHandler([](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
                                            { throw std::runtime_error("boom"); });

    const auto accepted = client->handleRequest(mcp::jsonrpc::RequestContext {}, makeCreate(9311, withTask(basicSamplingParams(), mcp::jsonrpc::JsonValue::object()))).get();
    const auto *accept = std::get_if<mcp::jsonrpc::SuccessResponse>(&accepted);
    REQUIRE(accept != nullptr);
    const std::string taskId = accept->result["task"]["taskId"].as<std::string>();

    const auto terminal = client->handleRequest(mcp::jsonrpc::RequestContext {}, createTaskResult(9312, taskId)).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&terminal);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.message == "sampling/createMessage failed: boom");
  }

  SECTION("Non-std exceptions escape into the asyncWorkPool catch-all reporter")
  {
    client->setSamplingCreateMessageHandler([](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
                                            { throw 42; });

    const auto accepted = client->handleRequest(mcp::jsonrpc::RequestContext {}, makeCreate(9321, withTask(basicSamplingParams(), mcp::jsonrpc::JsonValue::object()))).get();
    const auto *accept = std::get_if<mcp::jsonrpc::SuccessResponse>(&accepted);
    REQUIRE(accept != nullptr);
    const std::string taskId = accept->result["task"]["taskId"].as<std::string>();

    // The worker's catch only handles std::exception; the raw int escapes to
    // the managed-pool boundary, which must report it instead of killing the
    // process.
    REQUIRE(pollUntil(
      [&]
      {
        const std::scoped_lock lock(reportedMutex);
        return findComponent(reported, "Client::asyncWorkPool").has_value();
      }));

    {
      const std::scoped_lock lock(reportedMutex);
      REQUIRE(*findComponent(reported, "Client::asyncWorkPool") == "Unknown exception");
    }

    // The task never reaches a terminal state (the worker died mid-flight):
    // a status read still shows 'working'.
    REQUIRE(taskStatusOf(client, taskId) == "working");
  }

  SECTION("Managed posts are refused after stop(): the task is cancelled, not hung")
  {
    client->setSamplingCreateMessageHandler(
      [](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
      {
        mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
        result["role"] = "assistant";
        result["model"] = "m";
        result["content"] = mcp::jsonrpc::JsonValue::parse(R"({"type":"text","text":"ok"})");
        return result;
      });

    client->stop();

    const auto accepted = client->handleRequest(mcp::jsonrpc::RequestContext {}, makeCreate(9331, withTask(basicSamplingParams(), mcp::jsonrpc::JsonValue::object()))).get();
    const auto *accept = std::get_if<mcp::jsonrpc::SuccessResponse>(&accepted);
    REQUIRE(accept != nullptr);
    REQUIRE(accept->result.contains("task"));
    const std::string taskId = accept->result["task"]["taskId"].as<std::string>();

    const auto terminal = client->handleRequest(mcp::jsonrpc::RequestContext {}, createTaskResult(9332, taskId)).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&terminal);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.message == "Task cancelled because client is stopping.");
    REQUIRE(taskStatusOf(client, taskId) == "cancelled");
  }
}

TEST_CASE("Coverage client: sampling rejects unbalanced tool_use/tool_result sequences", "[coverage][client][sampling-validate]")
{
  auto client = std::make_shared<mcp::client::Client>(makeSession());
  auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();

  mcp::lifecycle::session::SamplingCapability samplingCapability;
  samplingCapability.tools = true;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, samplingCapability, std::nullopt, std::nullopt, std::nullopt);
  client->setInitializeConfiguration(std::move(configuration));
  REQUIRE(recordedHandshake(client, transport));

  client->setSamplingCreateMessageHandler(
    [](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
    { return mcp::jsonrpc::JsonValue::parse(R"({"role":"assistant","model":"m","stopReason":"endTurn","content":{"type":"text","text":"x"}})"); });

  // assistant tool_use(id=tu-1) followed by a user tool_result(id=tu-2): the
  // sorted id sets differ, so the sequence is rejected before the handler runs.
  mcp::jsonrpc::Request unbalanced;
  unbalanced.id = std::int64_t {9401};
  unbalanced.method = "sampling/createMessage";
  unbalanced.params = mcp::jsonrpc::JsonValue::parse(R"({"maxTokens":16,"messages":[
      {"role":"user","content":[{"type":"text","text":"go"}]},
      {"role":"assistant","content":[{"type":"tool_use","id":"tu-1","name":"f","input":{}}]},
      {"role":"user","content":[{"type":"tool_result","toolUseId":"tu-2","content":"done"}]}
    ]})");
  const auto response = client->handleRequest(mcp::jsonrpc::RequestContext {}, unbalanced).get();
  const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
  REQUIRE(error != nullptr);
  REQUIRE(error->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kInvalidParams));
  REQUIRE(error->error.message == "sampling/createMessage tool_use and tool_result blocks must be balanced in sequence");

  // The balanced variant (matching ids) passes validation and reaches the handler.
  mcp::jsonrpc::Request balanced;
  balanced.id = std::int64_t {9402};
  balanced.method = "sampling/createMessage";
  balanced.params = mcp::jsonrpc::JsonValue::parse(R"({"maxTokens":16,"messages":[
      {"role":"user","content":[{"type":"text","text":"go"}]},
      {"role":"assistant","content":[{"type":"tool_use","id":"tu-1","name":"f","input":{}}]},
      {"role":"user","content":[{"type":"tool_result","toolUseId":"tu-1","content":"done"}]},
      {"role":"assistant","content":[{"type":"text","text":"fin"}]}
    ]})");
  const auto okResponse = client->handleRequest(mcp::jsonrpc::RequestContext {}, balanced).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(okResponse));
  const auto &success = std::get<mcp::jsonrpc::SuccessResponse>(okResponse);
  REQUIRE(success.result["model"].as<std::string>() == "m");
}

TEST_CASE("Coverage client: elicitation task augmentation guards and worker recovery", "[coverage][client][tasks-elicitation]")
{
  // Stack client: no shared owner -> shared_from_this() throws bad_weak_ptr in
  // the task-acceptance path, which must be caught and degrade the task.
  auto session = makeSession();
  mcp::client::Client client(session);
  auto transport = std::make_shared<RecordingTransport>();
  client.attachTransport(transport);
  client.start();

  mcp::lifecycle::session::ElicitationCapability elicitationCapability;
  elicitationCapability.form = true;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = true;
  tasksCapability.elicitationCreate = true;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, std::nullopt, elicitationCapability, tasksCapability, std::nullopt);
  client.setInitializeConfiguration(std::move(configuration));

  auto initializeFuture = client.sendRequest("initialize", mcp::jsonrpc::JsonValue::object());
  REQUIRE(client.handleResponse(mcp::jsonrpc::RequestContext {}, makeInitializeResponse(transport->firstRequest().id, fullServerCapabilities())));
  static_cast<void>(initializeFuture.get());

  client.setFormElicitationHandler(
    [](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
    {
      mcp::client::FormElicitationResult result;
      result.action = mcp::client::ElicitationAction::kAccept;
      result.content = mcp::jsonrpc::JsonValue::parse(R"({"name":"octocat"})");
      return result;
    });

  auto makeElicitation = [](std::int64_t id, mcp::jsonrpc::JsonValue params) -> mcp::jsonrpc::Request
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "elicitation/create";
    request.params = std::move(params);
    return request;
  };

  auto formParams = []
  { return mcp::jsonrpc::JsonValue::parse(R"({"mode":"form","message":"name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}}}})"); };

  SECTION("Malformed task augmentation is rejected with invalid params")
  {
    const auto badType = client.handleRequest(mcp::jsonrpc::RequestContext {}, makeElicitation(9501, withTask(formParams(), mcp::jsonrpc::JsonValue {true}))).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&badType);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kInvalidParams));

    const auto badShape = client.handleRequest(mcp::jsonrpc::RequestContext {}, makeElicitation(9502, withTask(formParams(), mcp::jsonrpc::JsonValue {"yes"}))).get();
    const auto *shapeError = std::get_if<mcp::jsonrpc::ErrorResponse>(&badShape);
    REQUIRE(shapeError != nullptr);
    REQUIRE(shapeError->error.message == "params.task must be an object");
  }

  SECTION("Over-long ttl rejects task creation inside the accept path")
  {
    mcp::jsonrpc::JsonValue task = mcp::jsonrpc::JsonValue::object();
    task["ttl"] = std::int64_t {86400001};
    const auto rejected = client.handleRequest(mcp::jsonrpc::RequestContext {}, makeElicitation(9503, withTask(formParams(), std::move(task)))).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&rejected);
    REQUIRE(error != nullptr);
    REQUIRE(error->error.code == static_cast<std::int32_t>(mcp::sdk::JsonRpcErrorCode::kInvalidParams));
    REQUIRE_THAT(error->error.message, Catch::Matchers::ContainsSubstring("Task creation rejected:"));
  }

  SECTION("Accepted task on an unowned client: worker reports the client is gone")
  {
    const auto accepted = client.handleRequest(mcp::jsonrpc::RequestContext {}, makeElicitation(9504, withTask(formParams(), mcp::jsonrpc::JsonValue::object()))).get();
    const auto *accept = std::get_if<mcp::jsonrpc::SuccessResponse>(&accepted);
    REQUIRE(accept != nullptr);
    REQUIRE(accept->result.contains("task"));
    const std::string taskId = accept->result["task"]["taskId"].as<std::string>();

    // shared_from_this() threw bad_weak_ptr (caught at ~1995), leaving the
    // worker's weak reference empty: the task must fail with the client-gone
    // internal error instead of dangling or hanging.
    const bool terminal = pollUntil(
      [&, counter = std::int64_t {9550}]() mutable -> bool
      {
        mcp::jsonrpc::Request listRequest;
        listRequest.id = ++counter;
        listRequest.method = "tasks/list";
        listRequest.params = mcp::jsonrpc::JsonValue::object();
        const auto page = client.handleRequest(mcp::jsonrpc::RequestContext {}, listRequest).get();
        const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&page);
        if (success == nullptr || !success->result.contains("tasks"))
        {
          return false;
        }

        for (const auto &entry : success->result["tasks"].array_range())
        {
          if (entry.contains("taskId") && entry["taskId"].is_string() && entry["taskId"].as<std::string>() == taskId)
          {
            return statusOf(entry) != "working";
          }
        }

        return false;
      });
    REQUIRE(terminal);

    mcp::jsonrpc::Request resultRequest;
    resultRequest.id = std::int64_t {9506};
    resultRequest.method = "tasks/result";
    resultRequest.params = mcp::jsonrpc::JsonValue::object();
    (*resultRequest.params)["taskId"] = taskId;
    const auto terminalResponse = client.handleRequest(mcp::jsonrpc::RequestContext {}, resultRequest).get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&terminalResponse);
    REQUIRE(error != nullptr);
    REQUIRE_THAT(error->error.message, Catch::Matchers::ContainsSubstring("no longer available"));
  }
}

TEST_CASE("Coverage client: task status observer notification failures are reported", "[coverage][client][tasks-observer]")
{
  std::vector<std::pair<std::string, std::string>> reported;
  std::mutex reportedMutex;

  auto client = std::make_shared<mcp::client::Client>(makeSession(), makeCapturingReporter(reported, reportedMutex));
  auto transport = std::make_shared<RecordingTransport>();
  client->attachTransport(transport);
  client->start();
  applySamplingTasksCaps(*client);
  REQUIRE(recordedHandshake(client, transport));

  client->setSamplingCreateMessageHandler([](const mcp::client::SamplingCreateMessageContext &, const mcp::jsonrpc::JsonValue &) -> std::optional<mcp::jsonrpc::JsonValue>
                                          { return std::nullopt; });

  // With the transport refusing sends, the notifications/tasks status
  // notification throws inside the observer: the failure is reported, never
  // propagated into the request path.
  transport->setFailSends(true);

  mcp::jsonrpc::Request create;
  create.id = std::int64_t {9601};
  create.method = "sampling/createMessage";
  create.params = withTask(basicSamplingParams(), mcp::jsonrpc::JsonValue::object());
  const auto accepted = client->handleRequest(mcp::jsonrpc::RequestContext {}, create).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(accepted));

  REQUIRE(pollUntil(
    [&]
    {
      const std::scoped_lock lock(reportedMutex);
      return findComponent(reported, "Client::taskStatusObserver").has_value();
    }));
  transport->setFailSends(false);
}

TEST_CASE("Coverage client: sendRequestAsync callback exceptions go through the pool reporters", "[coverage][client][async]")
{
  std::vector<std::pair<std::string, std::string>> reported;
  std::mutex reportedMutex;

  auto client = std::make_shared<mcp::client::Client>(makeSession(), makeCapturingReporter(reported, reportedMutex));
  auto transport = std::make_shared<ScriptedTransport>(std::weak_ptr<mcp::client::Client> {client}, scriptedInitializeResponder());
  client->attachTransport(transport);
  client->start();
  REQUIRE(legacyHandshake(client));

  transport->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method != "coverage/ping-me")
      {
        return std::nullopt;
      }

      mcp::jsonrpc::SuccessResponse success;
      success.id = request.id;
      success.result = mcp::jsonrpc::JsonValue::object();
      return mcp::jsonrpc::Response {std::move(success)};
    });

  // std::exception from the callback: caught by the callback wrapper itself.
  client->sendRequestAsync("coverage/ping-me", mcp::jsonrpc::JsonValue::object(), [](const mcp::jsonrpc::Response &) -> void { throw std::runtime_error("cb-boom"); }, {});

  // A non-std throw escapes that wrapper and dies at the pool boundary.
  client->sendRequestAsync("coverage/ping-me", mcp::jsonrpc::JsonValue::object(), [](const mcp::jsonrpc::Response &) -> void { throw 7; }, {});

  REQUIRE(pollUntil(
    [&]
    {
      const std::scoped_lock lock(reportedMutex);
      return findComponent(reported, "Client::sendRequestAsync::callback").has_value() && findComponent(reported, "Client::callbackDispatchPool").has_value();
    }));
  {
    const std::scoped_lock lock(reportedMutex);
    REQUIRE(*findComponent(reported, "Client::sendRequestAsync::callback") == "cb-boom");
    REQUIRE(*findComponent(reported, "Client::callbackDispatchPool") == "Unknown exception");
  }
}

TEST_CASE("Coverage client: stateless -32022 triggers the one-shot downgrade retry", "[coverage][client][modern]")
{
  auto client = std::make_shared<mcp::client::Client>(makeSession());
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);

  auto responder = [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
  {
    if (request.method == "server/discover")
    {
      mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
      result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
      mcp::jsonrpc::JsonValue versions = mcp::jsonrpc::JsonValue::array();
      versions.push_back(std::string(mcp::sdk::kProtocolVersion20260728));
      versions.push_back(std::string(mcp::sdk::kProtocolVersion20251125));
      result["supportedVersions"] = std::move(versions);
      mcp::jsonrpc::JsonValue capabilities = mcp::jsonrpc::JsonValue::object();
      capabilities["tools"] = mcp::jsonrpc::JsonValue::object();
      result["capabilities"] = std::move(capabilities);
      mcp::jsonrpc::JsonValue serverInfo = mcp::jsonrpc::JsonValue::object();
      serverInfo["name"] = "coverage-server";
      serverInfo["version"] = "1";
      result["_meta"] = mcp::jsonrpc::JsonValue::object();
      result["_meta"][std::string(mcp::sdk::kMetaServerInfoKey)] = std::move(serverInfo);

      mcp::jsonrpc::SuccessResponse success;
      success.id = request.id;
      success.result = std::move(result);
      return mcp::jsonrpc::Response {std::move(success)};
    }

    if (request.method == "tools/list")
    {
      const std::string version =
        request.params.has_value() && (*request.params).contains("_meta") && (*request.params)["_meta"].contains(std::string(mcp::sdk::kMetaProtocolVersionKey))
        ? (*request.params)["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)].as<std::string>()
        : std::string();

      if (version == std::string(mcp::client::kStatelessProtocolVersion))
      {
        // Soft -32022 with the server's supported list: the client retries
        // once with a mutually supported revision instead of failing.
        mcp::jsonrpc::ErrorResponse error;
        error.id = request.id;
        error.error.code = mcp::client::kUnsupportedProtocolVersionErrorCode;
        error.error.message = "Unsupported protocol version";
        mcp::jsonrpc::JsonValue data = mcp::jsonrpc::JsonValue::object();
        mcp::jsonrpc::JsonValue supported = mcp::jsonrpc::JsonValue::array();
        supported.push_back(std::string(mcp::sdk::kProtocolVersion20251125));
        data["supported"] = std::move(supported);
        error.error.data = std::move(data);
        return mcp::jsonrpc::Response {std::move(error)};
      }

      mcp::jsonrpc::SuccessResponse success;
      success.id = request.id;
      mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
      result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
      result["tools"] = mcp::jsonrpc::JsonValue::array();
      result["ttlMs"] = std::int64_t {0};
      result["cacheScope"] = "private";
      success.result = std::move(result);
      return mcp::jsonrpc::Response {std::move(success)};
    }

    return std::nullopt;
  };

  auto transport = std::make_shared<ScriptedTransport>(std::weak_ptr<mcp::client::Client> {client}, responder);
  client->attachTransport(transport);
  client->start();

  const auto tools = client->listTools();
  REQUIRE(tools.tools.empty());

  // Two wire attempts with distinct ids; the retry self-describes with the
  // downgraded revision, and the selection is retained afterwards.
  std::vector<std::pair<std::string, std::string>> attempts;
  for (const auto &message : transport->messages())
  {
    const auto *request = std::get_if<mcp::jsonrpc::Request>(&message);
    if (request == nullptr || request->method != "tools/list")
    {
      continue;
    }

    const std::string version =
      request->params.has_value() && (*request->params).contains("_meta") && (*request->params)["_meta"].contains(std::string(mcp::sdk::kMetaProtocolVersionKey))
      ? (*request->params)["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)].as<std::string>()
      : std::string();
    attempts.emplace_back(std::to_string(std::get<std::int64_t>(request->id)), version);
  }

  REQUIRE(attempts.size() == 2);
  REQUIRE(attempts[0].second == std::string(mcp::client::kStatelessProtocolVersion));
  REQUIRE(attempts[1].second == std::string(mcp::sdk::kProtocolVersion20251125));
  REQUIRE(attempts[0].first != attempts[1].first);
  REQUIRE(client->selectedProtocolVersion() == std::string_view(mcp::sdk::kProtocolVersion20251125));
}

TEST_CASE("Coverage client: cacheable list/read pages are served from the result cache", "[coverage][client][caching]")
{
  struct Wire
  {
    std::atomic<int> toolsList {0};
    std::atomic<int> promptsList {0};
    std::atomic<int> resourcesRead {0};
  } wire;

  auto responder = [&wire](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
  {
    mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
    if (request.method == "tools/list")
    {
      ++wire.toolsList;
      result["tools"] = mcp::jsonrpc::JsonValue::array();
      result["ttlMs"] = std::int64_t {60000};
      result["cacheScope"] = "private";
    }
    else if (request.method == "prompts/list")
    {
      ++wire.promptsList;
      mcp::jsonrpc::JsonValue prompts = mcp::jsonrpc::JsonValue::array();
      mcp::jsonrpc::JsonValue prompt = mcp::jsonrpc::JsonValue::object();
      prompt["name"] = "greet";
      prompt["description"] = "Greets";
      prompts.push_back(std::move(prompt));
      result["prompts"] = std::move(prompts);
      result["ttlMs"] = std::int64_t {60000};
      result["cacheScope"] = "private";
    }
    else if (request.method == "resources/read")
    {
      ++wire.resourcesRead;
      mcp::jsonrpc::JsonValue contents = mcp::jsonrpc::JsonValue::array();
      mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
      content["uri"] = "file:///img.png";
      content["mimeType"] = "image/png";
      content["blob"] = "aGVsbG8=";
      contents.push_back(std::move(content));
      result["contents"] = std::move(contents);
      result["ttlMs"] = std::int64_t {60000};
      result["cacheScope"] = "private";
    }
    else if (request.method == "initialize")
    {
      return makeInitializeResponse(request.id, fullServerCapabilities());
    }
    else
    {
      return std::nullopt;
    }

    mcp::jsonrpc::SuccessResponse success;
    success.id = request.id;
    success.result = std::move(result);
    return mcp::jsonrpc::Response {std::move(success)};
  };

  auto client = std::make_shared<mcp::client::Client>(makeSession());
  auto transport = std::make_shared<ScriptedTransport>(std::weak_ptr<mcp::client::Client> {client}, responder);
  client->attachTransport(transport);
  client->start();
  REQUIRE(legacyHandshake(client));

  SECTION("tools/list private page with ttl is cached")
  {
    const auto first = client->listTools();
    REQUIRE(first.tools.empty());
    REQUIRE(wire.toolsList.load() == 1);

    const auto second = client->listTools();
    REQUIRE(second.tools.empty());
    REQUIRE(wire.toolsList.load() == 1);
  }

  SECTION("prompts/list private page with ttl is cached")
  {
    const auto first = client->listPrompts();
    REQUIRE(first.prompts.size() == 1);
    REQUIRE(wire.promptsList.load() == 1);

    const auto second = client->listPrompts();
    REQUIRE(second.prompts.size() == 1);
    REQUIRE(wire.promptsList.load() == 1);
  }

  SECTION("resources/read parses base64 blob content and caches the page")
  {
    const auto first = client->readResource("file:///img.png");
    REQUIRE(first.contents.size() == 1);
    REQUIRE(first.contents[0].uri == "file:///img.png");
    REQUIRE(first.contents[0].kind == mcp::server::ResourceContentKind::kBlobBase64);
    REQUIRE(first.contents[0].value == "aGVsbG8=");
    REQUIRE(wire.resourcesRead.load() == 1);

    const auto second = client->readResource("file:///img.png");
    REQUIRE(second.contents.size() == 1);
    REQUIRE(second.contents[0].value == "aGVsbG8=");
    REQUIRE(wire.resourcesRead.load() == 1);
  }
}

TEST_CASE("Coverage client: connectHttp bearer token fingerprints the auth context; cache partitions by it", "[coverage][client][auth-context]")
{
  auto client = std::make_shared<mcp::client::Client>(makeSession());

  // connectHttp(optionsWithBearer, executor) computes makeAuthContextFingerprint
  // (~180-186) via updateTransportAuthContext, then attaches the transport -
  // attachTransport resets dynamicAuthContext_ (client.cpp:2295-2296), so the
  // fingerprint never survives as the live key on this path. The fingerprint
  // lines still execute, and cache partitioning by auth context (the feature
  // the fingerprint serves) is asserted here through explicit contexts.
  mcp::transport::http::StreamableHttpClientOptions httpOptions;
  httpOptions.endpointUrl = "http://127.0.0.1:9/mcp";
  httpOptions.bearerToken = "coverage-secret";
  client->connectHttp(std::move(httpOptions),
                      [](const mcp::transport::http::ServerRequest &) -> mcp::transport::http::ServerResponse { return mcp::transport::http::ServerResponse {}; });

  // Replace the never-started streamable transport with the scripted fake.
  auto transport = std::make_shared<ScriptedTransport>(std::weak_ptr<mcp::client::Client> {client},
                                                       [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
                                                       {
                                                         if (request.method == "initialize")
                                                         {
                                                           return makeInitializeResponse(request.id, fullServerCapabilities());
                                                         }

                                                         if (request.method != "tools/list")
                                                         {
                                                           return std::nullopt;
                                                         }

                                                         mcp::jsonrpc::JsonValue result = mcp::jsonrpc::JsonValue::object();
                                                         result["tools"] = mcp::jsonrpc::JsonValue::array();
                                                         result["ttlMs"] = std::int64_t {60000};
                                                         result["cacheScope"] = "private";
                                                         mcp::jsonrpc::SuccessResponse success;
                                                         success.id = request.id;
                                                         success.result = std::move(result);
                                                         return mcp::jsonrpc::Response {std::move(success)};
                                                       });
  client->attachTransport(transport);
  client->start();
  REQUIRE(legacyHandshake(client));

  mcp::lifecycle::session::RequestOptions rawTokenContext;
  rawTokenContext.authContext = "coverage-secret";

  mcp::lifecycle::session::RequestOptions emptyContext;
  emptyContext.authContext = std::string();

  // Private pages are partitioned by auth context: the implicit (empty)
  // context and the raw token context are separate buckets; an explicit empty
  // context shares the implicit bucket.
  static_cast<void>(client->listTools());
  static_cast<void>(client->listTools());
  REQUIRE(transport->requestCount("tools/list") == 1);

  static_cast<void>(client->listTools(std::nullopt, rawTokenContext));
  static_cast<void>(client->listTools(std::nullopt, rawTokenContext));
  REQUIRE(transport->requestCount("tools/list") == 2);

  static_cast<void>(client->listTools(std::nullopt, emptyContext));
  REQUIRE(transport->requestCount("tools/list") == 2);

  // A third context fetches again: private results never cross auth contexts.
  mcp::lifecycle::session::RequestOptions otherContext;
  otherContext.authContext = "other-principal";
  static_cast<void>(client->listTools(std::nullopt, otherContext));
  REQUIRE(transport->requestCount("tools/list") == 3);
}

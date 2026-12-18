// Coverage-targeted suite: Server dispatch edge/error paths (src/server/server.cpp).
//
// Drives the in-process Server::handleRequest / handleNotification / sendRequest /
// openSubscriptionStream seams (same harness style as tests/server_test.cpp) and
// asserts observable JSON-RPC responses, lifecycle throws, outbound messages, and
// error-reporter events for: ctor configuration edges, decorateModernHandlerResponse
// (ready / pool-async / detached-async / throwing-handler), unregister* hit+miss
// paths, resource/prompt handler exception mapping, prompts/get legacy-argument
// scans, completion malformed/ambiguous/truncated paths, MRTR retry-input scans,
// the modern tasks branch of handleToolsCallRequest, subscription-listen
// validations, and the task-status observer fan-out in the constructor.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

#include <boost/asio/thread_pool.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/lifecycle_error.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server.hpp>
#include <mcp/server/all.hpp>
#include <mcp/util/in_memory_task_store.hpp>
#include <mcp/util/task_store.hpp>

namespace
{

constexpr std::string_view kProtocolVersionMeta = mcp::sdk::kMetaProtocolVersionKey;
constexpr std::string_view kClientCapabilitiesMeta = mcp::sdk::kMetaClientCapabilitiesKey;
constexpr std::string_view kTasksExtensionId = mcp::sdk::kExtensionTasksId;
constexpr int kWaitSliceMs = 5;
constexpr int kWaitBudgetMs = 3000;

static auto waitFor(const std::function<bool()> &predicate, int budgetMs = kWaitBudgetMs) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (predicate())
    {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kWaitSliceMs));
  }
  return predicate();
}

static auto makeInitializeRequest(std::int64_t requestId = 1) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = "initialize";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  (*request.params)["capabilities"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["clientInfo"]["name"] = "coverage-server-client";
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
  INFO("error message: " << errorResponse.error.message);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(expectedCode));
}

static auto assertError(const mcp::jsonrpc::Response &response, mcp::JsonRpcErrorCode expectedCode, std::string_view messageNeedle) -> void
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  const auto &errorResponse = std::get<mcp::jsonrpc::ErrorResponse>(response);
  INFO("error message: " << errorResponse.error.message);
  REQUIRE(errorResponse.error.code == static_cast<std::int32_t>(expectedCode));
  REQUIRE(errorResponse.error.message.find(messageNeedle) != std::string::npos);
}

static auto assertSuccess(const mcp::jsonrpc::Response &response) -> mcp::jsonrpc::SuccessResponse
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response);
}

static auto completeInitialization(mcp::server::Server &server) -> void
{
  const mcp::jsonrpc::Response initializeResponse = dispatchRequest(server, makeInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeResponse));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
}

// Builds a 2026-07-28 modern-envelope request: params._meta carries the reserved
// protocolVersion + clientCapabilities keys (and, when requested, a tasks-extension
// declaration the server-side task gating inspects).
static auto makeModernRequest(std::int64_t requestId, std::string method, bool declareTasksExtension = false) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = std::move(method);
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["_meta"][std::string(kProtocolVersionMeta)] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*request.params)["_meta"][std::string(kClientCapabilitiesMeta)] = mcp::jsonrpc::JsonValue::object();
  if (declareTasksExtension)
  {
    mcp::jsonrpc::JsonValue &clientCapabilities = (*request.params)["_meta"][std::string(kClientCapabilitiesMeta)];
    clientCapabilities["extensions"] = mcp::jsonrpc::JsonValue::object();
    clientCapabilities["extensions"][std::string(kTasksExtensionId)] = mcp::jsonrpc::JsonValue::object();
  }
  return request;
}

static auto makeToolDefinition(std::string name, std::optional<std::string> taskSupport = std::nullopt) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = "coverage tool";
  definition.inputSchema = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"] = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["properties"]["value"]["type"] = "string";
  definition.inputSchema["required"] = mcp::jsonrpc::JsonValue::array();
  if (taskSupport.has_value())
  {
    definition.execution = mcp::jsonrpc::JsonValue::object();
    (*definition.execution)["taskSupport"] = *taskSupport;
  }
  return definition;
}

static auto echoToolHandler(const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
{
  std::string text = "echo";
  if (context.arguments.contains("value") && context.arguments["value"].is_string())
  {
    text += ":" + context.arguments["value"].as<std::string>();
  }
  if (context.requestState.has_value())
  {
    text += "|state=" + *context.requestState;
  }
  if (context.inputResponses.has_value())
  {
    text += "|responses=" + std::to_string(context.inputResponses->size());
  }
  return mcp::server::CallToolResult::text(text);
}

static auto makeResourceDefinition(std::string uri, std::string name) -> mcp::server::ResourceDefinition
{
  mcp::server::ResourceDefinition definition;
  definition.uri = std::move(uri);
  definition.name = std::move(name);
  definition.description = "coverage resource";
  return definition;
}

static auto okResourceHandler(const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
{
  return {mcp::server::ResourceContent::text(context.uri, "content")};
}

static auto makePromptDefinition(std::string name, std::vector<std::pair<std::string, bool>> arguments) -> mcp::server::PromptDefinition
{
  mcp::server::PromptDefinition definition;
  definition.name = std::move(name);
  definition.description = "coverage prompt";
  for (auto &[argumentName, required] : arguments)
  {
    mcp::server::PromptArgumentDefinition argument;
    argument.name = std::move(argumentName);
    argument.required = required;
    definition.arguments.push_back(std::move(argument));
  }
  return definition;
}

static auto okPromptHandler(const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
{
  mcp::server::PromptGetResult result;
  result.messages.push_back(mcp::server::PromptMessage::userText("hello"));
  return result;
}

// Capture state is shared_ptr-owned: the product invokes outbound senders and
// the error reporter from DETACHED task workers (server.cpp spawns
// std::thread(...).detach() for task-augmented tools/call), which can outlive
// the test-case frame. A callback capturing the raw stack object would be a
// use-after-free once the frame pops (valgrind: invalid read on the capture's
// mutex; glibc: intermittent fastbin double-free abort). Capturing a
// shared_ptr copy instead keeps the state alive until the last holder —
// including the worker thread — is done with it.
struct OutboundState
{
  std::mutex mutex;
  std::vector<mcp::jsonrpc::Message> messages;
};

struct OutboundCapture
{
  std::shared_ptr<OutboundState> state = std::make_shared<OutboundState>();

  auto sender() -> mcp::jsonrpc::OutboundMessageSender
  {
    auto state = this->state;  // shared_ptr copy held by the callback
    return [state](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message message) -> void
    {
      const std::scoped_lock lock(state->mutex);
      state->messages.push_back(std::move(message));
    };
  }

  auto countNotifications(std::string_view method) -> std::size_t
  {
    const std::scoped_lock lock(state->mutex);
    std::size_t total = 0;
    for (const auto &message : state->messages)
    {
      if (const auto *notification = std::get_if<mcp::jsonrpc::Notification>(&message); notification != nullptr && notification->method == method)
      {
        ++total;
      }
    }
    return total;
  }
};

struct ReporterState
{
  std::mutex mutex;
  std::vector<std::string> components;
};

struct ReporterCapture
{
  auto reporter() -> mcp::sdk::ErrorReporter
  {
    auto state = this->state;  // shared_ptr copy held by the callback
    return [state](const mcp::sdk::ErrorEvent &event) -> void
    {
      const std::scoped_lock lock(state->mutex);
      state->components.emplace_back(event.component());
    };
  }

  auto hasComponent(std::string_view component) -> bool
  {
    const std::scoped_lock lock(state->mutex);
    return std::find(state->components.begin(), state->components.end(), std::string(component)) != state->components.end();
  }

  std::shared_ptr<ReporterState> state = std::make_shared<ReporterState>();
};

enum class StoreFailure
{
  kNone,
  kThrowOnCreate,
  kErrorOnCreate,
  kThrowOnSetResult,
};

// Delegating TaskStore with failure injection for the tools/call task-creation
// and background-completion windows.
class FlakyTaskStore final : public mcp::util::TaskStore
{
public:
  explicit FlakyTaskStore(StoreFailure failure)
    : failure_(failure)
  {
  }

  auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override
  {
    if (failure_ == StoreFailure::kThrowOnCreate)
    {
      throw std::runtime_error("store down");
    }
    if (failure_ == StoreFailure::kErrorOnCreate)
    {
      mcp::util::TaskRecordResult refused;
      refused.error = mcp::util::TaskStoreError::kLimitExceeded;
      refused.errorMessage = "task budget exhausted";
      return refused;
    }
    return inner_.createTask(std::move(options));
  }

  auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner_.getTask(taskId, authContext); }

  auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner_.listTasks(authContext); }

  auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return inner_.updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
  }

  auto setTaskResult(std::string_view taskId,
                     mcp::util::TaskStatus terminalStatus,
                     std::optional<std::string> statusMessage,
                     mcp::jsonrpc::JsonValue result,
                     const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    if (failure_ == StoreFailure::kThrowOnSetResult)
    {
      throw std::runtime_error("disk on fire");
    }
    return inner_.setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
  }

  auto setTaskError(std::string_view taskId,
                    mcp::util::TaskStatus terminalStatus,
                    std::optional<std::string> statusMessage,
                    mcp::JsonRpcError error,
                    const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return inner_.setTaskError(taskId, terminalStatus, std::move(statusMessage), error, authContext);
  }

  auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return inner_.cancelTask(taskId, std::move(statusMessage), cancellationError, authContext);
  }

  auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
  {
    return inner_.waitForTaskTerminal(taskId, authContext);
  }

private:
  mcp::util::InMemoryTaskStore inner_;
  StoreFailure failure_;
};

static auto makeServerWithTasks(std::shared_ptr<mcp::util::TaskStore> taskStore = nullptr, bool emitTaskStatusNotifications = false) -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability tools;
  tools.listChanged = true;
  mcp::lifecycle::session::TasksCapability tasks;
  tasks.list = true;
  tasks.cancel = true;
  tasks.toolsCall = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cov-server", "7.7.7");
  configuration.taskStore = std::move(taskStore);
  configuration.emitTaskStatusNotifications = emitTaskStatusNotifications;
  return mcp::server::Server::create(std::move(configuration));
}

// Shared-owned gate so the detached background worker always outlives the test
// frame: the tool blocks here until released, records its exit, and the test
// only finishes once the worker has demonstrably left the handler.
class BlockUntilReleased final
{
public:
  auto handler(const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
  {
    {
      std::unique_lock lock(mutex_);
      released_.wait(lock, [this] { return stop_.load(); });
    }
    finished_.store(true);
    return mcp::server::CallToolResult::text("released");
  }

  auto release() -> void
  {
    {
      // Under the mutex, so a handler between its predicate check and its wait cannot miss this.
      const std::scoped_lock lock(mutex_);
      stop_.store(true);
    }
    released_.notify_all();
  }

  [[nodiscard]] auto finished() const -> bool { return finished_.load(); }

private:
  std::mutex mutex_;
  std::condition_variable released_;
  std::atomic<bool> stop_ {false};
  std::atomic<bool> finished_ {false};
};

class RecordingSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const mcp::jsonrpc::Message &message) -> bool override
  {
    const std::scoped_lock lock(mutex_);
    messages_.push_back(message);
    return true;
  }

  auto messages() -> std::vector<mcp::jsonrpc::Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  std::mutex mutex_;
  std::vector<mcp::jsonrpc::Message> messages_;
};

}  // namespace

// NOLINTBEGIN(readability-function-cognitive-complexity)

TEST_CASE("coverage: Server constructed directly from a Session serves ping", "[coverage][server][dispatch]")
{
  // server.cpp:151-154 (delegating ctor) + ctor defaults fill-in 194-202.
  auto session = std::make_shared<mcp::lifecycle::Session>();
  mcp::server::Server server(session);

  REQUIRE(server.session() == session);
  REQUIRE(server.configuration().serverInfo.has_value());
  REQUIRE(server.configuration().taskStore != nullptr);

  mcp::jsonrpc::Request ping;
  ping.id = std::int64_t {1};
  ping.method = "ping";
  assertSuccess(dispatchRequest(server, ping));
}

TEST_CASE("coverage: routerOptionsOverride deprecated pool fields are ignored while async modern handler still decorates", "[coverage][server][dispatch]")
{
  auto completionPool = std::make_shared<boost::asio::thread_pool>(2);
  auto timeoutPool = std::make_shared<boost::asio::thread_pool>(1);
  // Stop both pools up front to prove neither Router nor Server schedules work onto them.
  completionPool->stop();
  completionPool->join();
  timeoutPool->stop();
  timeoutPool->join();

  mcp::server::ServerConfiguration configuration;
  {
    mcp::jsonrpc::RouterOptions routerOptions;
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4996)
#else
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    routerOptions.completionPool = completionPool;
    routerOptions.timeoutPool = timeoutPool;
    configuration.routerOptionsOverride = routerOptions;
#if defined(_MSC_VER)
#  pragma warning(pop)
#else
#  pragma GCC diagnostic pop
#endif
  }
  configuration.serverInfo = mcp::lifecycle::session::Implementation("pool-server", "1.2.3");
  auto server = mcp::server::Server::create(std::move(configuration));
  // Neither Router nor Server retains references to the deprecated pool fields.
  REQUIRE(completionPool.use_count() == 1L);
  REQUIRE(timeoutPool.use_count() == 1L);
  completeInitialization(*server);

  auto pending = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
  server->registerRequestHandler(
    "cov/pending", [pending](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response> { return pending->get_future(); });
  const mcp::jsonrpc::Request request = makeModernRequest(10, "cov/pending");
  std::future<mcp::jsonrpc::Response> outer = server->handleRequest(mcp::jsonrpc::RequestContext {}, request);
  REQUIRE(outer.wait_for(std::chrono::seconds(0)) != std::future_status::ready);

  mcp::jsonrpc::SuccessResponse inner;
  inner.id = request.id;
  inner.result = mcp::jsonrpc::JsonValue::object();
  inner.result["marker"] = "deferred";
  pending->set_value(mcp::jsonrpc::Response {std::move(inner)});

  REQUIRE(waitFor([&outer] { return outer.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready; }));
  const auto &success = assertSuccess(outer.get());
  REQUIRE(success.result["marker"].as<std::string>() == "deferred");
  REQUIRE(success.result.contains("_meta"));
  REQUIRE(success.result["_meta"][std::string(mcp::sdk::kMetaServerInfoKey)]["name"].as<std::string>() == "pool-server");
}

TEST_CASE("coverage: async modern handler future containing an exception maps to internal error", "[coverage][server][dispatch]")
{
  // server.cpp:475-493 (work lambda: handlerFuture.get() throws -> -32603) on the
  // detached-thread fallback (496-503; default server has no completionPool_).
  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  completeInitialization(*server);

  auto pending = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
  server->registerRequestHandler(
    "cov/throwasync", [pending](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response> { return pending->get_future(); });

  const mcp::jsonrpc::Request request = makeModernRequest(11, "cov/throwasync");
  std::future<mcp::jsonrpc::Response> outer = server->handleRequest(mcp::jsonrpc::RequestContext {}, request);
  pending->set_exception(std::make_exception_ptr(std::runtime_error("handler exploded")));

  REQUIRE(waitFor([&outer] { return outer.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready; }));
  assertError(outer.get(), mcp::JsonRpcErrorCode::kInternalError, "Request handler threw an exception.");
}

TEST_CASE("coverage: async modern handler on a default server decorates with the fallback serverInfo", "[coverage][server][dispatch]")
{
  // server.cpp:500-503 + default serverInfo fill (ctor 194-197).
  auto server = mcp::server::Server::create(mcp::server::ServerConfiguration {});
  completeInitialization(*server);

  auto pending = std::make_shared<std::promise<mcp::jsonrpc::Response>>();
  server->registerRequestHandler(
    "cov/threaded", [pending](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> std::future<mcp::jsonrpc::Response> { return pending->get_future(); });

  const mcp::jsonrpc::Request request = makeModernRequest(12, "cov/threaded");
  std::future<mcp::jsonrpc::Response> outer = server->handleRequest(mcp::jsonrpc::RequestContext {}, request);
  mcp::jsonrpc::SuccessResponse inner;
  inner.id = request.id;
  inner.result = mcp::jsonrpc::JsonValue::object();
  pending->set_value(mcp::jsonrpc::Response {std::move(inner)});

  REQUIRE(waitFor([&outer] { return outer.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready; }));
  const auto &success = assertSuccess(outer.get());
  REQUIRE(success.result.contains("_meta"));
  REQUIRE(success.result["_meta"][std::string(mcp::sdk::kMetaServerInfoKey)]["name"].as<std::string>() == "mcp-cpp-sdk");
}

TEST_CASE("coverage: ready modern handler decorates synchronously; legacy envelope passes through", "[coverage][server][dispatch]")
{
  // server.cpp:452-462 (ready branch + !isModernRequest pass-through).
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = mcp::lifecycle::session::Implementation("ready-server", "0.1.0");
  auto server = mcp::server::Server::create(std::move(configuration));
  completeInitialization(*server);

  server->registerRequestHandler("cov/ready",
                                 [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<mcp::jsonrpc::Response>
                                 {
                                   mcp::jsonrpc::SuccessResponse success;
                                   success.id = request.id;
                                   success.result = mcp::jsonrpc::JsonValue::object();
                                   std::promise<mcp::jsonrpc::Response> promise;
                                   promise.set_value(mcp::jsonrpc::Response {std::move(success)});
                                   return promise.get_future();
                                 });

  const auto &modernSuccess = assertSuccess(dispatchRequest(*server, makeModernRequest(20, "cov/ready")));
  REQUIRE(modernSuccess.result.contains("_meta"));
  REQUIRE(modernSuccess.result["_meta"][std::string(mcp::sdk::kMetaServerInfoKey)]["name"].as<std::string>() == "ready-server");

  mcp::jsonrpc::Request legacy;
  legacy.id = std::int64_t {21};
  legacy.method = "cov/ready";
  const auto &legacySuccess = assertSuccess(dispatchRequest(*server, legacy));
  REQUIRE_FALSE(legacySuccess.result.contains("_meta"));
}

TEST_CASE("coverage: unregisterTool miss/hit/repeat; tools/call after removal reports unknown tool", "[coverage][server][dispatch]")
{
  // server.cpp:617-638.
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-tool"), echoToolHandler);

  REQUIRE_FALSE(server->unregisterTool("no-such-tool"));
  REQUIRE(server->unregisterTool("cov-tool"));
  REQUIRE_FALSE(server->unregisterTool("cov-tool"));

  completeInitialization(*server);
  mcp::jsonrpc::Request call;
  call.id = std::int64_t {30};
  call.method = "tools/call";
  call.params = mcp::jsonrpc::JsonValue::object();
  (*call.params)["name"] = "cov-tool";
  assertError(dispatchRequest(*server, call), mcp::JsonRpcErrorCode::kInvalidParams, "Unknown tool: cov-tool");
}

TEST_CASE("coverage: tools/call argument-shape scans reject malformed params", "[coverage][server][dispatch]")
{
  // server.cpp:1418-1436.
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-arg"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request noParams;
  noParams.id = std::int64_t {31};
  noParams.method = "tools/call";
  assertError(dispatchRequest(*server, noParams), mcp::JsonRpcErrorCode::kInvalidParams, "tools/call requires params object");

  mcp::jsonrpc::Request missingName;
  missingName.id = std::int64_t {32};
  missingName.method = "tools/call";
  missingName.params = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, missingName), mcp::JsonRpcErrorCode::kInvalidParams, "tools/call requires string params.name");

  mcp::jsonrpc::Request badArguments;
  badArguments.id = std::int64_t {33};
  badArguments.method = "tools/call";
  badArguments.params = mcp::jsonrpc::JsonValue::object();
  (*badArguments.params)["name"] = "cov-arg";
  (*badArguments.params)["arguments"] = mcp::jsonrpc::JsonValue::array();
  assertError(dispatchRequest(*server, badArguments), mcp::JsonRpcErrorCode::kInvalidParams, "params.arguments to be an object");
}

TEST_CASE("coverage: unregisterPrompt miss/hit/repeat; prompts/get unknown name scan", "[coverage][server][dispatch]")
{
  // server.cpp:866-887 + 2136-2142.
  mcp::lifecycle::session::PromptsCapability prompts;
  prompts.listChanged = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, prompts, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerPrompt(makePromptDefinition("cov-prompt", {{"topic", true}}), okPromptHandler);
  REQUIRE_FALSE(server->unregisterPrompt("ghost"));
  REQUIRE(server->unregisterPrompt("cov-prompt"));
  REQUIRE_FALSE(server->unregisterPrompt("cov-prompt"));

  completeInitialization(*server);

  mcp::jsonrpc::Request get;
  get.id = std::int64_t {40};
  get.method = "prompts/get";
  get.params = mcp::jsonrpc::JsonValue::object();
  (*get.params)["name"] = "ghost";
  (*get.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, get), mcp::JsonRpcErrorCode::kInvalidParams, "Unknown prompt: ghost");
}

TEST_CASE("coverage: prompts/get legacy-argument scans reject unknown and missing-required arguments", "[coverage][server][dispatch]")
{
  // server.cpp:2154-2173 (find_if over definition.arguments + required-but-absent scan).
  mcp::lifecycle::session::PromptsCapability prompts;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, prompts, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerPrompt(makePromptDefinition("cov-args", {{"topic", true}, {"style", false}}), okPromptHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request unknownArgument;
  unknownArgument.id = std::int64_t {41};
  unknownArgument.method = "prompts/get";
  unknownArgument.params = mcp::jsonrpc::JsonValue::object();
  (*unknownArgument.params)["name"] = "cov-args";
  (*unknownArgument.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*unknownArgument.params)["arguments"]["topic"] = "cpp";
  (*unknownArgument.params)["arguments"]["bogus"] = "x";
  assertError(dispatchRequest(*server, unknownArgument), mcp::JsonRpcErrorCode::kInvalidParams, "unknown argument: bogus");

  mcp::jsonrpc::Request missingRequired;
  missingRequired.id = std::int64_t {42};
  missingRequired.method = "prompts/get";
  missingRequired.params = mcp::jsonrpc::JsonValue::object();
  (*missingRequired.params)["name"] = "cov-args";
  (*missingRequired.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*missingRequired.params)["arguments"]["style"] = "terse";
  assertError(dispatchRequest(*server, missingRequired), mcp::JsonRpcErrorCode::kInvalidParams, "missing required argument: topic");

  mcp::jsonrpc::Request good;
  good.id = std::int64_t {43};
  good.method = "prompts/get";
  good.params = mcp::jsonrpc::JsonValue::object();
  (*good.params)["name"] = "cov-args";
  (*good.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*good.params)["arguments"]["topic"] = "cpp";
  assertSuccess(dispatchRequest(*server, good));
}

TEST_CASE("coverage: prompts/get handler exceptions map to internal error (std::exception and foreign)", "[coverage][server][dispatch]")
{
  // server.cpp:2184-2191.
  mcp::lifecycle::session::PromptsCapability prompts;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, prompts, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerPrompt(makePromptDefinition("cov-throw", {}),
                         [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult { throw std::runtime_error("prompt boom"); });
  server->registerPrompt(makePromptDefinition("cov-throw-foreign", {}), [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult { throw 42; });
  completeInitialization(*server);

  mcp::jsonrpc::Request failing;
  failing.id = std::int64_t {44};
  failing.method = "prompts/get";
  failing.params = mcp::jsonrpc::JsonValue::object();
  (*failing.params)["name"] = "cov-throw";
  assertError(dispatchRequest(*server, failing), mcp::JsonRpcErrorCode::kInternalError, "prompts/get failed: prompt boom");

  mcp::jsonrpc::Request foreign;
  foreign.id = std::int64_t {45};
  foreign.method = "prompts/get";
  foreign.params = mcp::jsonrpc::JsonValue::object();
  (*foreign.params)["name"] = "cov-throw-foreign";
  assertError(dispatchRequest(*server, foreign), mcp::JsonRpcErrorCode::kInternalError, "prompts/get failed: unknown error");
}

TEST_CASE("coverage: unregisterResource miss/hit purges subscriptions; reads of removed uri report not-found", "[coverage][server][dispatch]")
{
  // server.cpp:740-766 (find_if miss / hit + resourceSubscriptions erase-remove).
  mcp::lifecycle::session::ResourcesCapability resources;
  resources.listChanged = true;
  resources.subscribe = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resources, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->registerResource(makeResourceDefinition("cov://res", "res"), okResourceHandler);
  completeInitialization(*server);

  mcp::jsonrpc::RequestContext subscriber;
  subscriber.sessionId = std::string("session-1");
  mcp::jsonrpc::Request subscribe;
  subscribe.id = std::int64_t {50};
  subscribe.method = "resources/subscribe";
  subscribe.params = mcp::jsonrpc::JsonValue::object();
  (*subscribe.params)["uri"] = "cov://res";
  assertSuccess(dispatchRequest(*server, subscribe, subscriber));

  REQUIRE_FALSE(server->unregisterResource("cov://missing"));
  REQUIRE(server->unregisterResource("cov://res"));
  REQUIRE_FALSE(server->unregisterResource("cov://res"));

  mcp::jsonrpc::Request read;
  read.id = std::int64_t {51};
  read.method = "resources/read";
  read.params = mcp::jsonrpc::JsonValue::object();
  (*read.params)["uri"] = "cov://res";
  assertErrorCode(dispatchRequest(*server, read, subscriber), mcp::JsonRpcErrorCode::kResourceNotFound);
}

TEST_CASE("coverage: resources/read handler exceptions map to internal error (std::exception and foreign)", "[coverage][server][dispatch]")
{
  // server.cpp:1806-1821.
  mcp::lifecycle::session::ResourcesCapability resources;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resources, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerResource(makeResourceDefinition("cov://throws", "throws"),
                           [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent> { throw std::runtime_error("read boom"); });
  server->registerResource(makeResourceDefinition("cov://throws-foreign", "throws-foreign"),
                           [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent> { throw 42; });
  completeInitialization(*server);

  mcp::jsonrpc::Request read;
  read.method = "resources/read";
  read.params = mcp::jsonrpc::JsonValue::object();
  read.id = std::int64_t {60};
  (*read.params)["uri"] = "cov://throws";
  assertError(dispatchRequest(*server, read), mcp::JsonRpcErrorCode::kInternalError, "resources/read failed: read boom");

  read.id = std::int64_t {61};
  (*read.params)["uri"] = "cov://throws-foreign";
  assertError(dispatchRequest(*server, read), mcp::JsonRpcErrorCode::kInternalError, "resources/read failed: unknown error");
}

TEST_CASE("coverage: handleNotification drops removed modern notifications but serves legacy ones", "[coverage][server][dispatch]")
{
  // server.cpp:521-527 (isRemovedModernNotification drop) vs 539 (legacy dispatch).
  auto server = makeServerWithTasks();
  std::atomic_flag fired = ATOMIC_FLAG_INIT;
  server->registerNotificationHandler("notifications/roots/list_changed",
                                      [&fired](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { fired.test_and_set(); });

  mcp::jsonrpc::Notification modernDrop;
  modernDrop.method = "notifications/roots/list_changed";
  modernDrop.params = mcp::jsonrpc::JsonValue::object();
  (*modernDrop.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*modernDrop.params)["_meta"][std::string(kProtocolVersionMeta)] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*modernDrop.params)["_meta"][std::string(kClientCapabilitiesMeta)] = mcp::jsonrpc::JsonValue::object();
  server->handleNotification(mcp::jsonrpc::RequestContext {}, modernDrop);
  REQUIRE_FALSE(fired.test_and_set());

  mcp::jsonrpc::Notification legacy;
  legacy.method = "notifications/roots/list_changed";
  server->handleNotification(mcp::jsonrpc::RequestContext {}, legacy);
  REQUIRE(fired.test_and_set());
}

TEST_CASE("coverage: modern notification dispatch rewrites the context; non-modern _meta and unknown methods fall back", "[coverage][server][dispatch]")
{
  // server.cpp:529-537 (modernContext stamping + sessionId reset) vs 539.
  auto server = makeServerWithTasks();
  std::mutex mutex;
  std::vector<std::string> observedVersions;
  std::vector<bool> observedSessionIds;
  server->registerNotificationHandler("cov/note",
                                      [&](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Notification &) -> void
                                      {
                                        const std::scoped_lock lock(mutex);
                                        observedVersions.push_back(context.protocolVersion);
                                        observedSessionIds.push_back(context.sessionId.has_value());
                                      });

  mcp::jsonrpc::Notification modernNote;
  modernNote.method = "cov/note";
  modernNote.params = mcp::jsonrpc::JsonValue::object();
  (*modernNote.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*modernNote.params)["_meta"][std::string(kProtocolVersionMeta)] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*modernNote.params)["_meta"][std::string(kClientCapabilitiesMeta)] = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::RequestContext withSession;
  withSession.sessionId = std::string("ignored-by-modern");
  server->handleNotification(withSession, modernNote);

  mcp::jsonrpc::Notification staleMeta;
  staleMeta.method = "cov/note";
  staleMeta.params = mcp::jsonrpc::JsonValue::object();
  (*staleMeta.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
  (*staleMeta.params)["_meta"][std::string(kProtocolVersionMeta)] = std::string(mcp::sdk::kProtocolVersion20251125);
  server->handleNotification(withSession, staleMeta);

  mcp::jsonrpc::Notification unknown;
  unknown.method = "cov/never-registered";
  REQUIRE_NOTHROW(server->handleNotification(mcp::jsonrpc::RequestContext {}, unknown));

  REQUIRE(waitFor(
    [&]
    {
      const std::scoped_lock lock(mutex);
      return observedVersions.size() == 2;
    }));
  const std::scoped_lock lock(mutex);
  REQUIRE(observedVersions[0] == std::string(mcp::sdk::kProtocolVersion20260728));
  REQUIRE_FALSE(observedSessionIds[0]);  // sessionId reset on the modern path.
  REQUIRE(observedVersions[1] == std::string(mcp::sdk::kProtocolVersion20251125));
  REQUIRE(observedSessionIds[1]);  // legacy dispatch keeps the caller context.
}

TEST_CASE("coverage: notification handler exceptions are reported through the error reporter, not propagated", "[coverage][server][dispatch]")
{
  // Router::dispatchNotification(handler) catch surfaced via the shared error reporter.
  ReporterCapture reporter;
  mcp::server::ServerConfiguration configuration;
  configuration.sessionOptions.errorReporter = reporter.reporter();
  auto server = mcp::server::Server::create(std::move(configuration));

  server->registerNotificationHandler("cov/badparams",
                                      [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                      {
                                        if (!notification.params.has_value() || !notification.params->is_object())
                                        {
                                          throw std::invalid_argument("cov/badparams requires params object");
                                        }
                                      });

  mcp::jsonrpc::Notification malformed;
  malformed.method = "cov/badparams";
  malformed.params = mcp::jsonrpc::JsonValue::array();
  REQUIRE_NOTHROW(server->handleNotification(mcp::jsonrpc::RequestContext {}, malformed));
  REQUIRE(waitFor([&reporter] { return reporter.hasComponent("Router::dispatchNotification(handler)"); }));
}

TEST_CASE("coverage: notifications/cancelled cancels open subscriptions by int and string request ids", "[coverage][server][dispatch]")
{
  // server.cpp:510-518 + handleSubscriptionCancelled:1073-1099 (int / string branches + early return).
  auto server = makeServerWithTasks();
  auto sink = std::make_shared<RecordingSink>();

  auto openListen = [&](mcp::jsonrpc::RequestId id, std::atomic<bool> &completed) -> void
  {
    mcp::jsonrpc::Request listenRequest;
    listenRequest.id = id;
    listenRequest.method = "subscriptions/listen";
    listenRequest.params = mcp::jsonrpc::JsonValue::object();
    (*listenRequest.params)["_meta"] = mcp::jsonrpc::JsonValue::object();
    (*listenRequest.params)["_meta"][std::string(kProtocolVersionMeta)] = std::string(mcp::sdk::kProtocolVersion20260728);
    (*listenRequest.params)["_meta"][std::string(kClientCapabilitiesMeta)] = mcp::jsonrpc::JsonValue::object();
    (*listenRequest.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
    (*listenRequest.params)["notifications"]["toolsListChanged"] = true;

    std::vector<mcp::jsonrpc::Message> ackOut;
    const std::optional<mcp::jsonrpc::Response> error = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {},
                                                                                       listenRequest,
                                                                                       sink,
                                                                                       ackOut,
                                                                                       [&completed](std::optional<mcp::jsonrpc::Response> finalResponse) -> void
                                                                                       {
                                                                                         static_cast<void>(finalResponse);
                                                                                         completed.store(true);
                                                                                       });
    REQUIRE_FALSE(error.has_value());
    REQUIRE(ackOut.size() == 1);
  };

  std::atomic<bool> intCompleted {false};
  openListen(mcp::jsonrpc::RequestId {std::int64_t {700}}, intCompleted);
  mcp::jsonrpc::Notification cancelInt;
  cancelInt.method = "notifications/cancelled";
  cancelInt.params = mcp::jsonrpc::JsonValue::object();
  (*cancelInt.params)["requestId"] = std::int64_t {700};
  server->handleNotification(mcp::jsonrpc::RequestContext {}, cancelInt);
  REQUIRE(intCompleted.load());

  std::atomic<bool> stringCompleted {false};
  openListen(mcp::jsonrpc::RequestId {std::string("listen-1")}, stringCompleted);
  mcp::jsonrpc::Notification cancelString;
  cancelString.method = "notifications/cancelled";
  cancelString.params = mcp::jsonrpc::JsonValue::object();
  (*cancelString.params)["requestId"] = "listen-1";
  server->handleNotification(mcp::jsonrpc::RequestContext {}, cancelString);
  REQUIRE(stringCompleted.load());

  // Malformed / unmatched bodies return silently: absent params, non-object
  // params, absent requestId, and a requestId that is neither int nor string.
  mcp::jsonrpc::Notification bare;
  bare.method = "notifications/cancelled";
  REQUIRE_NOTHROW(server->handleNotification(mcp::jsonrpc::RequestContext {}, bare));

  mcp::jsonrpc::Notification noRequestId;
  noRequestId.method = "notifications/cancelled";
  noRequestId.params = mcp::jsonrpc::JsonValue::object();
  REQUIRE_NOTHROW(server->handleNotification(mcp::jsonrpc::RequestContext {}, noRequestId));

  mcp::jsonrpc::Notification objectRequestId;
  objectRequestId.method = "notifications/cancelled";
  objectRequestId.params = mcp::jsonrpc::JsonValue::object();
  (*objectRequestId.params)["requestId"] = mcp::jsonrpc::JsonValue::object();
  REQUIRE_NOTHROW(server->handleNotification(mcp::jsonrpc::RequestContext {}, objectRequestId));

  // An int requestId that matches no open subscription is a no-op: a freshly
  // opened subscription stays open (cancel is synchronous in handleNotification).
  std::atomic<bool> untouchedCompleted {false};
  openListen(mcp::jsonrpc::RequestId {std::int64_t {702}}, untouchedCompleted);
  mcp::jsonrpc::Notification unknownId;
  unknownId.method = "notifications/cancelled";
  unknownId.params = mcp::jsonrpc::JsonValue::object();
  (*unknownId.params)["requestId"] = std::int64_t {9999};
  server->handleNotification(mcp::jsonrpc::RequestContext {}, unknownId);
  REQUIRE_FALSE(untouchedCompleted.load());

  mcp::jsonrpc::Notification cancelThatOne;
  cancelThatOne.method = "notifications/cancelled";
  cancelThatOne.params = mcp::jsonrpc::JsonValue::object();
  (*cancelThatOne.params)["requestId"] = std::int64_t {702};
  server->handleNotification(mcp::jsonrpc::RequestContext {}, cancelThatOne);
  REQUIRE(untouchedCompleted.load());
}

TEST_CASE("coverage: sendRequest enforces the server outbound lifecycle", "[coverage][server][dispatch]")
{
  // server.cpp:547-554 + Session::enforceOutboundRequestLifecycle server-role gate.
  auto server = makeServerWithTasks();

  mcp::jsonrpc::Request outbound;
  outbound.id = std::int64_t {80};
  outbound.method = "sampling/createMessage";
  outbound.params = mcp::jsonrpc::JsonValue::object();
  REQUIRE_THROWS_AS(server->sendRequest(mcp::jsonrpc::RequestContext {}, outbound), mcp::lifecycle::session::LifecycleError);

  completeInitialization(*server);

  // Lifecycle gate passes now; with no transport sender installed the router
  // resolves the future with an internal-error send failure.
  mcp::jsonrpc::Request feature;
  feature.id = std::int64_t {81};
  feature.method = "sampling/createMessage";
  feature.params = mcp::jsonrpc::JsonValue::object();
  std::future<mcp::jsonrpc::Response> future = server->sendRequest(mcp::jsonrpc::RequestContext {}, feature);
  assertError(future.get(), mcp::JsonRpcErrorCode::kInternalError, "Failed to send outbound request.");
}

TEST_CASE("coverage: sendRequest round-trips through handleResponse; unknown ids return false", "[coverage][server][dispatch]")
{
  // server.cpp:542-544 (handleResponse) + sendRequest round trip via the outbound sender.
  auto server = makeServerWithTasks();
  auto outbound = std::make_shared<OutboundCapture>();
  server->setOutboundMessageSender(outbound->sender());
  completeInitialization(*server);

  mcp::jsonrpc::Request ping;
  ping.id = std::string("cov-out-1");
  ping.method = "ping";
  std::future<mcp::jsonrpc::Response> future = server->sendRequest(mcp::jsonrpc::RequestContext {}, ping);
  REQUIRE(outbound->countNotifications("ping") == 0);  // The request variant was sent, not a notification.

  mcp::jsonrpc::SuccessResponse ack;
  ack.id = mcp::jsonrpc::RequestId {std::string("cov-out-1")};
  ack.result = mcp::jsonrpc::JsonValue::object();
  REQUIRE(server->handleResponse(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Response {std::move(ack)}));

  REQUIRE(waitFor([&future] { return future.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready; }));
  assertSuccess(future.get());

  mcp::jsonrpc::SuccessResponse stranger;
  stranger.id = mcp::jsonrpc::RequestId {std::string("cov-unknown")};
  stranger.result = mcp::jsonrpc::JsonValue::object();
  REQUIRE_FALSE(server->handleResponse(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Response {std::move(stranger)}));
}

TEST_CASE("coverage: sendNotification forwards to the outbound sender", "[coverage][server][dispatch]")
{
  // server.cpp:557-560.
  auto server = makeServerWithTasks();
  auto outbound = std::make_shared<OutboundCapture>();
  server->setOutboundMessageSender(outbound->sender());
  completeInitialization(*server);

  mcp::jsonrpc::Notification progress;
  progress.method = "notifications/progress";
  progress.params = mcp::jsonrpc::JsonValue::object();
  (*progress.params)["progressToken"] = "tok-1";
  (*progress.params)["progress"] = 0.5;
  server->sendNotification(mcp::jsonrpc::RequestContext {}, progress);

  REQUIRE(waitFor([&outbound] { return outbound->countNotifications("notifications/progress") == 1; }));
}

TEST_CASE("coverage: completion handler throwing maps to internal error", "[coverage][server][dispatch]")
{
  // server.cpp:2437-2444.
  mcp::lifecycle::session::CompletionsCapability completions;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, completions, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->setCompletionHandler([](const mcp::server::CompletionRequest &) -> mcp::server::CompletionResult { throw std::runtime_error("completion boom"); });
  completeInitialization(*server);

  mcp::jsonrpc::Request request;
  request.id = std::int64_t {90};
  request.method = "completion/complete";
  request.params = mcp::jsonrpc::JsonValue::object();
  (*request.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["ref"]["type"] = "ref/prompt";
  (*request.params)["ref"]["name"] = "p";
  (*request.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  (*request.params)["argument"]["name"] = "language";
  (*request.params)["argument"]["value"] = "c";
  assertError(dispatchRequest(*server, request), mcp::JsonRpcErrorCode::kInternalError, "completion/complete failed: completion boom");
}

TEST_CASE("coverage: completion malformed ref/argument scans", "[coverage][server][dispatch]")
{
  // server.cpp:2364-2418 (ambiguous/absent candidate discrimination).
  mcp::lifecycle::session::CompletionsCapability completions;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, completions, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->setCompletionHandler([](const mcp::server::CompletionRequest &) -> mcp::server::CompletionResult { return {}; });
  completeInitialization(*server);

  auto base = [](std::int64_t id)
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "completion/complete";
    return request;
  };

  assertError(dispatchRequest(*server, base(100)), mcp::JsonRpcErrorCode::kInvalidParams, "completion/complete requires params object");

  mcp::jsonrpc::Request missingRef = base(101);
  missingRef.params = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, missingRef), mcp::JsonRpcErrorCode::kInvalidParams, "requires object params.ref");

  mcp::jsonrpc::Request missingArgument = base(102);
  missingArgument.params = mcp::jsonrpc::JsonValue::object();
  (*missingArgument.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, missingArgument), mcp::JsonRpcErrorCode::kInvalidParams, "requires object params.argument");

  mcp::jsonrpc::Request missingRefType = base(103);
  missingRefType.params = mcp::jsonrpc::JsonValue::object();
  (*missingRefType.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*missingRefType.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, missingRefType), mcp::JsonRpcErrorCode::kInvalidParams, "requires string params.ref.type");

  mcp::jsonrpc::Request unsupportedRef = base(104);
  unsupportedRef.params = mcp::jsonrpc::JsonValue::object();
  (*unsupportedRef.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*unsupportedRef.params)["ref"]["type"] = "ref/other";
  (*unsupportedRef.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, unsupportedRef), mcp::JsonRpcErrorCode::kInvalidParams, "Unsupported completion reference type");

  mcp::jsonrpc::Request promptNoName = base(105);
  promptNoName.params = mcp::jsonrpc::JsonValue::object();
  (*promptNoName.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*promptNoName.params)["ref"]["type"] = "ref/prompt";
  (*promptNoName.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, promptNoName), mcp::JsonRpcErrorCode::kInvalidParams, "ref/prompt requires params.ref.name");

  mcp::jsonrpc::Request resourceNoUri = base(106);
  resourceNoUri.params = mcp::jsonrpc::JsonValue::object();
  (*resourceNoUri.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*resourceNoUri.params)["ref"]["type"] = "ref/resource";
  (*resourceNoUri.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, resourceNoUri), mcp::JsonRpcErrorCode::kInvalidParams, "ref/resource requires params.ref.uri");

  mcp::jsonrpc::Request badArgument = base(107);
  badArgument.params = mcp::jsonrpc::JsonValue::object();
  (*badArgument.params)["ref"] = mcp::jsonrpc::JsonValue::object();
  (*badArgument.params)["ref"]["type"] = "ref/prompt";
  (*badArgument.params)["ref"]["name"] = "p";
  (*badArgument.params)["argument"] = mcp::jsonrpc::JsonValue::object();
  (*badArgument.params)["argument"]["name"] = "language";
  assertError(dispatchRequest(*server, badArgument), mcp::JsonRpcErrorCode::kInvalidParams, "string params.argument.name and params.argument.value");
}

TEST_CASE("coverage: completion disambiguates via context.arguments and truncates at the 100-value cap", "[coverage][server][dispatch]")
{
  // server.cpp:2423-2426 (contextArguments) + 2447-2472 (truncation / hasMore / total).
  mcp::lifecycle::session::CompletionsCapability completions;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, completions, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));
  server->setCompletionHandler(
    [](const mcp::server::CompletionRequest &request) -> mcp::server::CompletionResult
    {
      mcp::server::CompletionResult result;
      if (request.argumentName == "ambiguous")
      {
        // Same reference+argument: candidates collapse only via contextArguments.
        if (request.contextArguments.has_value() && request.contextArguments->contains("mode") && (*request.contextArguments)["mode"].as<std::string>() == "strict")
        {
          result.values = {"strict-only"};
        }
        else
        {
          result.values = {"loose-a", "loose-b"};
        }
        result.total = result.values.size();
        result.hasMore = false;
        return result;
      }

      // Over-cap payloads: handler hasMore false (engaged) vs nullopt.
      result.values.assign(120, "overflow");
      if (request.argumentName == "overflow")
      {
        result.hasMore = false;
      }
      return result;
    });
  completeInitialization(*server);

  auto complete = [&](std::int64_t id, std::string argumentName, std::optional<std::string> mode)
  {
    mcp::jsonrpc::Request request;
    request.id = id;
    request.method = "completion/complete";
    request.params = mcp::jsonrpc::JsonValue::object();
    (*request.params)["ref"] = mcp::jsonrpc::JsonValue::object();
    (*request.params)["ref"]["type"] = "ref/prompt";
    (*request.params)["ref"]["name"] = "p";
    (*request.params)["argument"] = mcp::jsonrpc::JsonValue::object();
    (*request.params)["argument"]["name"] = argumentName;
    (*request.params)["argument"]["value"] = "x";
    if (mode.has_value())
    {
      (*request.params)["context"] = mcp::jsonrpc::JsonValue::object();
      (*request.params)["context"]["arguments"] = mcp::jsonrpc::JsonValue::object();
      (*request.params)["context"]["arguments"]["mode"] = *mode;
    }
    return request;
  };

  const auto &looseSuccess = assertSuccess(dispatchRequest(*server, complete(110, "ambiguous", std::nullopt)));
  REQUIRE(looseSuccess.result["completion"]["values"].size() == 2);
  REQUIRE(looseSuccess.result["completion"]["hasMore"].as<bool>() == false);

  const auto &strictSuccess = assertSuccess(dispatchRequest(*server, complete(111, "ambiguous", std::string("strict"))));
  REQUIRE(strictSuccess.result["completion"]["values"].size() == 1);
  REQUIRE(strictSuccess.result["completion"]["values"][0].as<std::string>() == "strict-only");
  REQUIRE(strictSuccess.result["completion"]["total"].as<std::uint64_t>() == 1);

  const auto &explicitMore = assertSuccess(dispatchRequest(*server, complete(112, "overflow", std::nullopt)));
  REQUIRE(explicitMore.result["completion"]["values"].size() == 100);
  REQUIRE(explicitMore.result["completion"]["hasMore"].as<bool>() == true);
  REQUIRE_FALSE(explicitMore.result["completion"].contains("total"));

  const auto &implicitMore = assertSuccess(dispatchRequest(*server, complete(113, "overflow-totalless", std::nullopt)));
  REQUIRE(implicitMore.result["completion"]["values"].size() == 100);
  REQUIRE(implicitMore.result["completion"]["hasMore"].as<bool>() == true);
}

TEST_CASE("coverage: modern tools/call MRTR retry-input validation rejects malformed shapes", "[coverage][server][dispatch]")
{
  // server.cpp:1461-1468 (extractRetryInputs failure) + codec error strings.
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-mrtr"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request badResponses = makeModernRequest(120, "tools/call");
  (*badResponses.params)["name"] = "cov-mrtr";
  (*badResponses.params)["inputResponses"] = std::int64_t {5};
  assertError(dispatchRequest(*server, badResponses), mcp::JsonRpcErrorCode::kInvalidParams, "invalid MRTR retry inputs: inputResponses must be an object");

  mcp::jsonrpc::Request badEntry = makeModernRequest(121, "tools/call");
  (*badEntry.params)["name"] = "cov-mrtr";
  (*badEntry.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  (*badEntry.params)["inputResponses"]["q1"] = std::int64_t {7};
  assertError(dispatchRequest(*server, badEntry), mcp::JsonRpcErrorCode::kInvalidParams, "inputResponses entry 'q1' must be an object");

  mcp::jsonrpc::Request badState = makeModernRequest(122, "tools/call");
  (*badState.params)["name"] = "cov-mrtr";
  (*badState.params)["requestState"] = std::int64_t {9};
  assertError(dispatchRequest(*server, badState), mcp::JsonRpcErrorCode::kInvalidParams, "requestState must be a string");
}

TEST_CASE("coverage: valid modern MRTR retry inputs take priority over task creation", "[coverage][server][dispatch]")
{
  // server.cpp:1466-1477 (happy parse) + 1503-1509 (retry beats task).
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-retry", "optional"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request retry = makeModernRequest(130, "tools/call", /*declareTasksExtension=*/true);
  (*retry.params)["name"] = "cov-retry";
  (*retry.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*retry.params)["arguments"]["value"] = "again";
  (*retry.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  (*retry.params)["inputResponses"]["q1"] = mcp::jsonrpc::JsonValue::object();
  (*retry.params)["inputResponses"]["q1"]["answer"] = "yes";
  (*retry.params)["requestState"] = "opaque-state";

  const auto &success = assertSuccess(dispatchRequest(*server, retry));
  REQUIRE(success.result["resultType"].as<std::string>() == "complete");
  const std::string text = success.result["content"][0]["text"].as<std::string>();
  REQUIRE(text.find("again") != std::string::npos);
  REQUIRE(text.find("state=opaque-state") != std::string::npos);
  REQUIRE(text.find("responses=1") != std::string::npos);
  REQUIRE_FALSE(success.result.contains("task"));
}

TEST_CASE("coverage: modern required-task tool without the extension declaration yields -32021", "[coverage][server][dispatch]")
{
  // server.cpp:1511-1516.
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-required", "required"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request call = makeModernRequest(140, "tools/call", /*declareTasksExtension=*/false);
  (*call.params)["name"] = "cov-required";
  (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  assertErrorCode(dispatchRequest(*server, call), mcp::JsonRpcErrorCode::kMissingRequiredClientCapability);
}

TEST_CASE("coverage: modern optional-task tool creates a task; tasks/get observes completion", "[coverage][server][dispatch]")
{
  // server.cpp:1518-1591 (createTask, background worker thread, modern ack).
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-modern-task", "optional"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request call = makeModernRequest(150, "tools/call", /*declareTasksExtension=*/true);
  (*call.params)["name"] = "cov-modern-task";
  (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*call.params)["arguments"]["value"] = "modern";

  const auto &createdSuccess = assertSuccess(dispatchRequest(*server, call));
  REQUIRE(createdSuccess.result["resultType"].as<std::string>() == "task");
  REQUIRE(createdSuccess.result["status"].as<std::string>() == "working");
  const std::string taskId = createdSuccess.result["taskId"].as<std::string>();
  REQUIRE_FALSE(taskId.empty());

  std::int64_t pollId = 151;
  REQUIRE(waitFor(
    [&]
    {
      mcp::jsonrpc::Request get = makeModernRequest(pollId++, "tasks/get", /*declareTasksExtension=*/true);
      (*get.params)["taskId"] = taskId;
      const mcp::jsonrpc::Response polled = dispatchRequest(*server, get);
      const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&polled);
      return success != nullptr && success->result["status"].as<std::string>() == "completed";
    }));
}

TEST_CASE("coverage: tools/call task creation rejected by the store maps to invalid params (modern + legacy)", "[coverage][server][dispatch]")
{
  // server.cpp:1533-1540 (modern catch) + 1621-1629 (legacy catch incl. TaskStoreError propagation).
  {
    auto server = makeServerWithTasks(std::make_shared<FlakyTaskStore>(StoreFailure::kThrowOnCreate));
    server->registerTool(makeToolDefinition("cov-modern-reject", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call = makeModernRequest(160, "tools/call", /*declareTasksExtension=*/true);
    (*call.params)["name"] = "cov-modern-reject";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    assertError(dispatchRequest(*server, call), mcp::JsonRpcErrorCode::kInvalidParams, "Task creation rejected: store down");
  }

  {
    auto server = makeServerWithTasks(std::make_shared<FlakyTaskStore>(StoreFailure::kErrorOnCreate));
    server->registerTool(makeToolDefinition("cov-legacy-reject", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call;
    call.id = std::int64_t {161};
    call.method = "tools/call";
    call.params = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "cov-legacy-reject";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"]["ttl"] = std::int64_t {5000};
    assertError(dispatchRequest(*server, call), mcp::JsonRpcErrorCode::kInvalidParams, "Task creation rejected: task budget exhausted");
  }
}

TEST_CASE("coverage: legacy tools/call task augmentation shape errors and support guards", "[coverage][server][dispatch]")
{
  // server.cpp:1593-1614 (parse error / required / forbidden / non-augmented).
  auto server = makeServerWithTasks();
  server->registerTool(makeToolDefinition("cov-forbidden"), echoToolHandler);  // execution absent -> forbidden
  server->registerTool(makeToolDefinition("cov-legacy-required", "required"), echoToolHandler);
  completeInitialization(*server);

  mcp::jsonrpc::Request malformedTask;
  malformedTask.id = std::int64_t {170};
  malformedTask.method = "tools/call";
  malformedTask.params = mcp::jsonrpc::JsonValue::object();
  (*malformedTask.params)["name"] = "cov-forbidden";
  (*malformedTask.params)["task"] = std::int64_t {3};
  assertError(dispatchRequest(*server, malformedTask), mcp::JsonRpcErrorCode::kInvalidParams, "params.task must be an object");

  mcp::jsonrpc::Request forbiddenAugmented;
  forbiddenAugmented.id = std::int64_t {171};
  forbiddenAugmented.method = "tools/call";
  forbiddenAugmented.params = mcp::jsonrpc::JsonValue::object();
  (*forbiddenAugmented.params)["name"] = "cov-forbidden";
  (*forbiddenAugmented.params)["task"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, forbiddenAugmented), mcp::JsonRpcErrorCode::kMethodNotFound, "Task augmentation is not supported for this tool");

  mcp::jsonrpc::Request requiredWithoutTask;
  requiredWithoutTask.id = std::int64_t {172};
  requiredWithoutTask.method = "tools/call";
  requiredWithoutTask.params = mcp::jsonrpc::JsonValue::object();
  (*requiredWithoutTask.params)["name"] = "cov-legacy-required";
  assertError(dispatchRequest(*server, requiredWithoutTask), mcp::JsonRpcErrorCode::kMethodNotFound, "Task augmentation required for this tool");
}

TEST_CASE("coverage: background task worker exception is reported through the error reporter (legacy + modern)", "[coverage][server][dispatch]")
{
  // server.cpp:1667-1670 (legacy worker catch) + 1577-1581 (modern worker catch).
  ReporterCapture reporter;
  {
    mcp::server::ServerConfiguration configuration;
    configuration.sessionOptions.errorReporter = reporter.reporter();
    mcp::lifecycle::session::ToolsCapability tools;
    mcp::lifecycle::session::TasksCapability tasks;
    tasks.toolsCall = true;
    configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
    configuration.taskStore = std::make_shared<FlakyTaskStore>(StoreFailure::kThrowOnSetResult);
    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition("cov-legacy-worker", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call;
    call.id = std::int64_t {180};
    call.method = "tools/call";
    call.params = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "cov-legacy-worker";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"] = mcp::jsonrpc::JsonValue::object();
    assertSuccess(dispatchRequest(*server, call));
    REQUIRE(waitFor([&reporter] { return reporter.hasComponent("ServerToolTask"); }));
  }

  {
    mcp::server::ServerConfiguration configuration;
    configuration.sessionOptions.errorReporter = reporter.reporter();
    mcp::lifecycle::session::ToolsCapability tools;
    mcp::lifecycle::session::TasksCapability tasks;
    tasks.cancel = true;
    configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
    configuration.taskStore = std::make_shared<FlakyTaskStore>(StoreFailure::kThrowOnSetResult);
    auto server = mcp::server::Server::create(std::move(configuration));
    server->registerTool(makeToolDefinition("cov-modern-worker", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call = makeModernRequest(181, "tools/call", /*declareTasksExtension=*/true);
    (*call.params)["name"] = "cov-modern-worker";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    assertSuccess(dispatchRequest(*server, call));
    REQUIRE(waitFor([&reporter] { return reporter.hasComponent("ServerToolTask"); }));
  }
}

TEST_CASE("coverage: tasks/update from a legacy peer is method-not-found; declared modern peers reach the receiver", "[coverage][server][dispatch]")
{
  // server.cpp:2276-2283 (legacy guard) + handleTasksUpdateRequestModern unknown-task.
  auto server = makeServerWithTasks();
  completeInitialization(*server);

  mcp::jsonrpc::Request legacyUpdate;
  legacyUpdate.id = std::int64_t {190};
  legacyUpdate.method = "tasks/update";
  legacyUpdate.params = mcp::jsonrpc::JsonValue::object();
  (*legacyUpdate.params)["taskId"] = "nope";
  (*legacyUpdate.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, legacyUpdate), mcp::JsonRpcErrorCode::kMethodNotFound, "tasks/update is not supported by this server");

  mcp::jsonrpc::Request undeclaredUpdate = makeModernRequest(191, "tasks/update", /*declareTasksExtension=*/false);
  (*undeclaredUpdate.params)["taskId"] = "nope";
  (*undeclaredUpdate.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  assertErrorCode(dispatchRequest(*server, undeclaredUpdate), mcp::JsonRpcErrorCode::kMissingRequiredClientCapability);

  mcp::jsonrpc::Request modernUpdate = makeModernRequest(192, "tasks/update", /*declareTasksExtension=*/true);
  (*modernUpdate.params)["taskId"] = "no-such-task";
  (*modernUpdate.params)["inputResponses"] = mcp::jsonrpc::JsonValue::object();
  assertError(dispatchRequest(*server, modernUpdate), mcp::JsonRpcErrorCode::kInvalidParams, "Failed to update task: Task not found");
}

TEST_CASE("coverage: tasks/cancel legacy miss and modern miss reach the receiver identically", "[coverage][server][dispatch]")
{
  // server.cpp:2295-2301 dispatch by protocol era + receiver unknown-task errors.
  auto server = makeServerWithTasks();
  completeInitialization(*server);

  mcp::jsonrpc::Request legacyCancel;
  legacyCancel.id = std::int64_t {200};
  legacyCancel.method = "tasks/cancel";
  legacyCancel.params = mcp::jsonrpc::JsonValue::object();
  (*legacyCancel.params)["taskId"] = "missing-legacy";
  assertError(dispatchRequest(*server, legacyCancel), mcp::JsonRpcErrorCode::kInvalidParams, "Failed to cancel task: Task not found");

  mcp::jsonrpc::Request modernCancel = makeModernRequest(201, "tasks/cancel", /*declareTasksExtension=*/true);
  (*modernCancel.params)["taskId"] = "missing-modern";
  assertError(dispatchRequest(*server, modernCancel), mcp::JsonRpcErrorCode::kInvalidParams, "Failed to cancel task: Task not found");
}

TEST_CASE("coverage: modern tasks/cancel drives the 2026-07-28 observer branch through the registry", "[coverage][server][dispatch]")
{
  // server.cpp:210-232: observer invoked with a 2026-07-28 context fans out to
  // subscriptionRegistry_->notifyTaskUpdated and returns (no legacy status).
  auto blocker = std::make_shared<BlockUntilReleased>();
  auto server = makeServerWithTasks(nullptr, /*emitTaskStatusNotifications=*/true);
  auto outbound = std::make_shared<OutboundCapture>();
  server->setOutboundMessageSender(outbound->sender());
  server->registerTool(makeToolDefinition("cov-block", "optional"),
                       [blocker](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult { return blocker->handler(context); });
  completeInitialization(*server);

  const auto &created = assertSuccess(dispatchRequest(*server,
                                                      [&]
                                                      {
                                                        mcp::jsonrpc::Request call = makeModernRequest(210, "tools/call", true);
                                                        (*call.params)["name"] = "cov-block";
                                                        (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
                                                        return call;
                                                      }()));
  const std::string taskId = created.result["taskId"].as<std::string>();

  mcp::jsonrpc::Request modernCancel = makeModernRequest(211, "tasks/cancel", /*declareTasksExtension=*/true);
  (*modernCancel.params)["taskId"] = taskId;
  assertSuccess(dispatchRequest(*server, modernCancel));

  std::int64_t pollId = 212;
  REQUIRE(waitFor(
    [&]
    {
      mcp::jsonrpc::Request get = makeModernRequest(pollId++, "tasks/get", true);
      (*get.params)["taskId"] = taskId;
      const mcp::jsonrpc::Response polled = dispatchRequest(*server, get);
      const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&polled);
      return success != nullptr && success->result["status"].as<std::string>() == "cancelled";
    }));

  // The modern observer branch returned early: no legacy notifications/tasks/status
  // stream message was produced.
  REQUIRE(outbound->countNotifications("notifications/tasks/status") == 0);

  blocker->release();
  REQUIRE(waitFor([blocker] { return blocker->finished(); }));
}

TEST_CASE("coverage: legacy observer emits notifications/tasks/status and swallows sender failures", "[coverage][server][dispatch]")
{
  // server.cpp:234-262: successful emit path and the catch(...) return at 259-262.
  {
    auto server = makeServerWithTasks(nullptr, /*emitTaskStatusNotifications=*/true);
    auto outbound = std::make_shared<OutboundCapture>();
    server->setOutboundMessageSender(outbound->sender());
    server->registerTool(makeToolDefinition("cov-legacy-emit", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call;
    call.id = std::int64_t {220};
    call.method = "tools/call";
    call.params = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "cov-legacy-emit";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"]["ttl"] = std::int64_t {30000};
    assertSuccess(dispatchRequest(*server, call));

    REQUIRE(waitFor([&outbound] { return outbound->countNotifications("notifications/tasks/status") >= 1; }));
  }

  {
    // Outbound sender throws: the observer's catch(...) must swallow it and the
    // task must still reach `completed`.
    auto server = makeServerWithTasks(nullptr, /*emitTaskStatusNotifications=*/true);
    server->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, mcp::jsonrpc::Message) -> void { throw std::runtime_error("stream gone"); });
    server->registerTool(makeToolDefinition("cov-legacy-throws", "optional"), echoToolHandler);
    completeInitialization(*server);

    mcp::jsonrpc::Request call;
    call.id = std::int64_t {221};
    call.method = "tools/call";
    call.params = mcp::jsonrpc::JsonValue::object();
    (*call.params)["name"] = "cov-legacy-throws";
    (*call.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
    (*call.params)["task"] = mcp::jsonrpc::JsonValue::object();
    const std::string taskId = assertSuccess(dispatchRequest(*server, call)).result["task"]["taskId"].as<std::string>();

    std::int64_t pollId = 222;
    REQUIRE(waitFor(
      [&]
      {
        mcp::jsonrpc::Request get;
        get.id = pollId++;
        get.method = "tasks/get";
        get.params = mcp::jsonrpc::JsonValue::object();
        (*get.params)["taskId"] = taskId;
        const mcp::jsonrpc::Response polled = dispatchRequest(*server, get);
        const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&polled);
        return success != nullptr && success->result["status"].as<std::string>() == "completed";
      }));
  }
}

TEST_CASE("coverage: openSubscriptionStream validations and supported-filter fan-out markers", "[coverage][server][dispatch]")
{
  // server.cpp:987-1071: subscribe/tasks markers in supportedSubscriptionFilter
  // and every validation branch of openSubscriptionStream.
  mcp::lifecycle::session::ResourcesCapability resources;
  resources.subscribe = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, resources, std::nullopt, std::nullopt, std::nullopt);
  configuration.emitTaskStatusNotifications = true;
  auto server = mcp::server::Server::create(std::move(configuration));
  auto sink = std::make_shared<RecordingSink>();
  auto noop = [](std::optional<mcp::jsonrpc::Response>) -> void {};

  mcp::jsonrpc::Request wrongMethod;
  wrongMethod.id = std::int64_t {230};
  wrongMethod.method = "cov/not-listen";
  std::vector<mcp::jsonrpc::Message> ignoredAck;
  const std::optional<mcp::jsonrpc::Response> wrongMethodError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, wrongMethod, sink, ignoredAck, noop);
  REQUIRE(wrongMethodError.has_value());
  assertErrorCode(*wrongMethodError, mcp::JsonRpcErrorCode::kMethodNotFound);

  // Legacy-envelope listen: the method does not exist before 2026-07-28.
  mcp::jsonrpc::Request legacyListen;
  legacyListen.id = std::int64_t {231};
  legacyListen.method = "subscriptions/listen";
  legacyListen.params = mcp::jsonrpc::JsonValue::object();
  (*legacyListen.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  (*legacyListen.params)["notifications"]["toolsListChanged"] = true;
  const std::optional<mcp::jsonrpc::Response> legacyError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, legacyListen, sink, ignoredAck, noop);
  REQUIRE(legacyError.has_value());
  assertErrorCode(*legacyError, mcp::JsonRpcErrorCode::kMethodNotFound);

  // Modern listen without object clientCapabilities: invalid params.
  mcp::jsonrpc::Request noCapabilities = makeModernRequest(232, "subscriptions/listen");
  (*noCapabilities.params)["_meta"].erase(std::string(kClientCapabilitiesMeta));
  (*noCapabilities.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  (*noCapabilities.params)["notifications"]["toolsListChanged"] = true;
  const std::optional<mcp::jsonrpc::Response> missingCapabilitiesError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, noCapabilities, sink, ignoredAck, noop);
  REQUIRE(missingCapabilitiesError.has_value());
  assertError(*missingCapabilitiesError, mcp::JsonRpcErrorCode::kInvalidParams, "clientCapabilities");

  // Missing "notifications" filter: invalid params.
  mcp::jsonrpc::Request noFilter = makeModernRequest(233, "subscriptions/listen");
  const std::optional<mcp::jsonrpc::Response> missingFilterError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, noFilter, sink, ignoredAck, noop);
  REQUIRE(missingFilterError.has_value());
  assertError(*missingFilterError, mcp::JsonRpcErrorCode::kInvalidParams, "\"notifications\" filter");

  // Empty filter opt-in: registry rejects with invalid params.
  mcp::jsonrpc::Request emptyFilter = makeModernRequest(234, "subscriptions/listen");
  (*emptyFilter.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  const std::optional<mcp::jsonrpc::Response> emptyFilterError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, emptyFilter, sink, ignoredAck, noop);
  REQUIRE(emptyFilterError.has_value());
  assertError(*emptyFilterError, mcp::JsonRpcErrorCode::kInvalidParams, "at least one notification type");

  // Malformed taskIds member: parse error.
  mcp::jsonrpc::Request badTaskIds = makeModernRequest(235, "subscriptions/listen");
  (*badTaskIds.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  (*badTaskIds.params)["notifications"]["taskIds"] = "not-an-array";
  const std::optional<mcp::jsonrpc::Response> parseError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, badTaskIds, sink, ignoredAck, noop);
  REQUIRE(parseError.has_value());
  assertError(*parseError, mcp::JsonRpcErrorCode::kInvalidParams, "expecting \"taskIds\" to be an array of strings");

  // taskIds without the extension declaration: -32021.
  mcp::jsonrpc::Request taskIdsUndeclared = makeModernRequest(236, "subscriptions/listen", /*declareTasksExtension=*/false);
  (*taskIdsUndeclared.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  (*taskIdsUndeclared.params)["notifications"]["taskIds"] = mcp::jsonrpc::JsonValue::array();
  (*taskIdsUndeclared.params)["notifications"]["taskIds"].push_back("task-x");
  const std::optional<mcp::jsonrpc::Response> missingExtensionError = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, taskIdsUndeclared, sink, ignoredAck, noop);
  REQUIRE(missingExtensionError.has_value());
  assertErrorCode(*missingExtensionError, mcp::JsonRpcErrorCode::kMissingRequiredClientCapability);

  // Accepted listen: resourceSubscriptions honored; the unknown task id is
  // left out of the acknowledgment (only accessible tasks are agreed to).
  mcp::jsonrpc::Request goodListen = makeModernRequest(237, "subscriptions/listen", /*declareTasksExtension=*/true);
  (*goodListen.params)["notifications"] = mcp::jsonrpc::JsonValue::object();
  (*goodListen.params)["notifications"]["resourceSubscriptions"] = mcp::jsonrpc::JsonValue::array();
  (*goodListen.params)["notifications"]["resourceSubscriptions"].push_back("cov://res");
  (*goodListen.params)["notifications"]["taskIds"] = mcp::jsonrpc::JsonValue::array();
  (*goodListen.params)["notifications"]["taskIds"].push_back("task-x");
  std::vector<mcp::jsonrpc::Message> ackOut;
  const std::optional<mcp::jsonrpc::Response> accepted = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, goodListen, sink, ackOut, noop);
  REQUIRE_FALSE(accepted.has_value());
  REQUIRE(ackOut.size() == 1);
  const auto *ack = std::get_if<mcp::jsonrpc::Notification>(&ackOut.front());
  REQUIRE(ack != nullptr);
  REQUIRE(ack->params.has_value());
  REQUIRE(ack->params->contains("notifications"));
  REQUIRE((*ack->params)["notifications"].contains("resourceSubscriptions"));
  REQUIRE_FALSE((*ack->params)["notifications"].contains("taskIds"));

  // Duplicate request id: rejected.
  std::vector<mcp::jsonrpc::Message> duplicateAck;
  const std::optional<mcp::jsonrpc::Response> duplicate = server->openSubscriptionStream(mcp::jsonrpc::RequestContext {}, goodListen, sink, duplicateAck, noop);
  REQUIRE(duplicate.has_value());
  assertError(*duplicate, mcp::JsonRpcErrorCode::kInvalidParams, "Duplicate subscription request id");
}

TEST_CASE("coverage: modern subscriptions/listen via handleRequest reports the stream-transport guard", "[coverage][server][dispatch]")
{
  // server.cpp:389-397.
  auto server = makeServerWithTasks();
  completeInitialization(*server);

  const mcp::jsonrpc::Request listen = makeModernRequest(240, "subscriptions/listen");
  assertError(dispatchRequest(*server, listen), mcp::JsonRpcErrorCode::kInvalidParams, "stream-capable transport");
}

// NOLINTEND(readability-function-cognitive-complexity)

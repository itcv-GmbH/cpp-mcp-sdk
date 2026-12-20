// Model tests of the Streamable HTTP runner: what runs on which thread, what a session costs in
// threads, and a client and a server on one runtime whose execution contexts the application
// owns. Every case talks to the runner through Client::connectHttp(HttpClientOptions), the wiring
// an application uses, over the loopback interface.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/request_options.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/http/http_client_options.hpp>

#include "cm_support.hpp"

namespace
{

using mcp::client::Client;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::Response;

/// Bound for something that must happen; generous for a loaded machine.
constexpr std::chrono::seconds kBound {10};
constexpr int kSessionCount = 100;

/// Set once, with the thread that set it.
class Seen
{
public:
  auto mark() -> void
  {
    std::call_once(once_, [this]() -> void { on_.set_value(std::this_thread::get_id()); });
  }

  /// The thread that marked it, or nothing when nothing did within the bound.
  [[nodiscard]] auto waitForThread() -> std::optional<std::thread::id>
  {
    if (marked_.wait_for(kBound) != std::future_status::ready)
    {
      return std::nullopt;
    }
    return marked_.get();
  }

private:
  std::promise<std::thread::id> on_;
  std::future<std::thread::id> marked_ {on_.get_future()};
  std::once_flag once_;
};

/// Every call into application code the runner made, with the thread it made it on.
class CallLog
{
public:
  auto record(std::string_view kind) -> void
  {
    const std::scoped_lock lock(mutex_);
    calls_.emplace_back(std::string(kind), std::this_thread::get_id());
  }

  [[nodiscard]] auto snapshot() const -> std::vector<std::pair<std::string, std::thread::id>>
  {
    const std::scoped_lock lock(mutex_);
    return calls_;
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::pair<std::string, std::thread::id>> calls_;
};

auto threadOf(const boost::asio::any_io_executor &executor) -> std::thread::id
{
  std::promise<std::thread::id> id;
  boost::asio::post(executor, [&id]() -> void { id.set_value(std::this_thread::get_id()); });
  return id.get_future().get();
}

auto toolDefinition(std::string name) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.inputSchema = JsonValue::parse(R"({"type":"object"})");
  return definition;
}

/// A server configuration that offers tools and runs on @p runtime (the process default when null).
auto toolServerConfiguration(std::shared_ptr<mcp::runtime::Runtime> runtime) -> mcp::server::ServerConfiguration
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  configuration.sessionOptions.runtime = std::move(runtime);
  return configuration;
}

/// Runner options for a session-based endpoint on the loopback interface; the transport runs on
/// @p runtime (the process default when null).
auto runnerOptions(std::shared_ptr<mcp::runtime::Runtime> runtime) -> mcp::server::StreamableHttpServerRunnerOptions
{
  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.port = 0;
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = true;
  options.runtime = std::move(runtime);
  return options;
}

auto endpointUrl(const mcp::server::StreamableHttpServerRunner &runner) -> std::string
{
  return "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
}

/// A started client over HTTP on @p runtime (the process default when null).
auto connectClient(const std::string &url, std::shared_ptr<mcp::runtime::Runtime> runtime = nullptr) -> std::shared_ptr<Client>
{
  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = std::move(runtime);
  auto client = Client::create(std::move(sessionOptions));
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = url;
  client->connectHttp(options);
  client->start();
  return client;
}

[[nodiscard]] auto initialized(Client &client) -> bool
{
  std::future<Response> answer = client.initialize();
  return answer.wait_for(kBound) == std::future_status::ready && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(answer.get());
}

[[nodiscard]] auto answered(std::future<Response> &answer) -> bool
{
  return answer.wait_for(kBound) == std::future_status::ready && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(answer.get());
}

auto boundedRequestOptions() -> mcp::lifecycle::session::RequestOptions
{
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = kBound;
  return options;
}

auto firstText(const mcp::server::CallToolResult &result) -> std::string
{
  if (result.content.is_array() && !result.content.empty() && result.content.at(0).is_object() && result.content.at(0).contains("text")
      && result.content.at(0).at("text").is_string())
  {
    return result.content.at(0).at("text").as<std::string>();
  }
  return {};
}

auto readyAnswer(const Request &request) -> std::future<Response>
{
  mcp::jsonrpc::SuccessResponse success;
  success.id = request.id;
  success.result = JsonValue::object();
  std::promise<Response> answer;
  answer.set_value(Response {std::move(success)});
  return answer.get_future();
}

/// The three execution contexts of an application, each run by a thread of the application; the
/// destructor stops them and joins the threads.
class ApplicationContexts
{
public:
  ApplicationContexts() = default;
  ~ApplicationContexts() { static_cast<void>(stop()); }
  ApplicationContexts(const ApplicationContexts &) = delete;
  ApplicationContexts(ApplicationContexts &&) = delete;
  auto operator=(const ApplicationContexts &) -> ApplicationContexts & = delete;
  auto operator=(ApplicationContexts &&) -> ApplicationContexts & = delete;

  [[nodiscard]] auto ioExecutor() -> boost::asio::any_io_executor { return io_.get_executor(); }
  [[nodiscard]] auto handlerExecutor() -> boost::asio::any_io_executor { return handler_.get_executor(); }
  [[nodiscard]] auto blockingExecutor() -> boost::asio::any_io_executor { return blocking_.get_executor(); }
  [[nodiscard]] auto handlerThread() const -> std::thread::id { return handlerThreadId_; }

  /// Stops the contexts and joins their threads; returns how many handlers the I/O context ran.
  auto stop() -> std::size_t
  {
    ioWork_.reset();
    handlerWork_.reset();
    blockingWork_.reset();
    io_.stop();
    handler_.stop();
    blocking_.stop();
    for (std::thread *thread : {&ioThread_, &handlerThread_, &blockingThread_})
    {
      if (thread->joinable())
      {
        thread->join();
      }
    }
    return ioHandlersRun_;
  }

private:
  boost::asio::io_context io_;
  boost::asio::io_context handler_;
  boost::asio::io_context blocking_;
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> ioWork_ {boost::asio::make_work_guard(io_)};
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> handlerWork_ {boost::asio::make_work_guard(handler_)};
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> blockingWork_ {boost::asio::make_work_guard(blocking_)};
  std::size_t ioHandlersRun_ = 0;
  std::thread ioThread_ {[this]() -> void { ioHandlersRun_ = io_.run(); }};
  std::thread handlerThread_ {[this]() -> void { static_cast<void>(handler_.run()); }};
  std::thread blockingThread_ {[this]() -> void { static_cast<void>(blocking_.run()); }};
  std::thread::id handlerThreadId_ {handlerThread_.get_id()};
};

}  // namespace

// Runs first in this file: run in declaration order or on its own, no earlier case has started the
// threads of the process-wide runtime, so an object that fell back to that runtime would show in
// the thread count.
TEST_CASE("runtime: an adopted user io_context serves a client and a server", "[concurrency][cm][CM-P-014]")
{
  ApplicationContexts application;
  const long threadsBefore = cm_support::processThreadCount();

  const auto toolRan = std::make_shared<Seen>();
  const auto clientNotified = std::make_shared<Seen>();
  std::string toolText;
  std::optional<std::thread::id> notifiedOn;
  bool clientInitialized = false;
  {
    const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(application.ioExecutor(), application.handlerExecutor(), application.blockingExecutor());

    mcp::server::StreamableHttpServerRunner runner(
      [runtime, toolRan]() -> std::shared_ptr<mcp::server::Server>
      {
        auto server = mcp::server::Server::create(toolServerConfiguration(runtime));
        const std::weak_ptr<mcp::server::Server> self = server;
        server->registerTool(toolDefinition("echo"),
                             [toolRan, self](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                             {
                               toolRan->mark();
                               if (const std::shared_ptr<mcp::server::Server> owner = self.lock())
                               {
                                 Notification progress;
                                 progress.method = "test/progress";
                                 owner->sendNotification(context.requestContext, std::move(progress));
                               }
                               return mcp::server::CallToolResult::text("echoed");
                             });
        return server;
      },
      runnerOptions(runtime));
    runner.start();

    mcp::lifecycle::session::SessionOptions sessionOptions;
    sessionOptions.runtime = runtime;
    const std::shared_ptr<Client> client = Client::create(std::move(sessionOptions));
    client->registerNotificationHandler("test/progress", [clientNotified](const RequestContext &, const Notification &) -> void { clientNotified->mark(); });
    mcp::transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = endpointUrl(runner);
    client->connectHttp(clientOptions);
    client->start();

    clientInitialized = initialized(*client);
    if (clientInitialized)
    {
      toolText = firstText(client->callTool("echo", JsonValue::object(), boundedRequestOptions()));
      notifiedOn = clientNotified->waitForThread();
    }
    client->stop();
    runner.stop();
  }
  const long threadsAfter = cm_support::processThreadCount();
  const std::size_t ioHandlersRun = application.stop();

  REQUIRE(clientInitialized);
  // The server ran the tool on the application's handler thread and its answer reached the client.
  CHECK(toolText == "echoed");
  const std::optional<std::thread::id> toolRanOn = toolRan->waitForThread();
  REQUIRE(toolRanOn.has_value());
  CHECK(*toolRanOn == application.handlerThread());
  // The client ran its notification handler on the application's handler thread.
  REQUIRE(notifiedOn.has_value());
  CHECK(*notifiedOn == application.handlerThread());
  // The exchanges ran on the application's I/O context, and no thread was started for them.
  CHECK(ioHandlersRun > 0U);
  if (threadsBefore >= 0)
  {
    INFO("threads before: " << threadsBefore << ", after: " << threadsAfter);
    CHECK(threadsAfter == threadsBefore);
  }
}

// Runs second in this file, for the reason the case above runs first: a server whose session fell
// back to the process-wide runtime would start that runtime's threads.
TEST_CASE("runtime: a server configured with only ServerConfiguration::runtime starts no thread and answers a request", "[concurrency][cm]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  ApplicationContexts application;
  const long threadsBefore = cm_support::processThreadCount();

  const auto toolRan = std::make_shared<Seen>();
  std::string toolText;
  bool clientInitialized = false;
  {
    const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(application.ioExecutor(), application.handlerExecutor(), application.blockingExecutor());

    mcp::server::StreamableHttpServerRunner runner(
      [runtime, toolRan]() -> std::shared_ptr<mcp::server::Server>
      {
        mcp::server::ServerConfiguration configuration = toolServerConfiguration(nullptr);
        configuration.runtime = runtime;
        auto server = mcp::server::Server::create(std::move(configuration));
        server->registerTool(toolDefinition("echo"),
                             [toolRan](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               toolRan->mark();
                               return mcp::server::CallToolResult::text("echoed");
                             });
        return server;
      },
      runnerOptions(runtime));
    runner.start();

    const std::shared_ptr<Client> client = connectClient(endpointUrl(runner), runtime);
    clientInitialized = initialized(*client);
    if (clientInitialized)
    {
      toolText = firstText(client->callTool("echo", JsonValue::object(), boundedRequestOptions()));
    }
    client->stop();
    runner.stop();
  }
  const long threadsAfter = cm_support::processThreadCount();
  static_cast<void>(application.stop());

  REQUIRE(clientInitialized);
  // The server answered the request on the application's handler thread.
  CHECK(toolText == "echoed");
  const std::optional<std::thread::id> toolRanOn = toolRan->waitForThread();
  REQUIRE(toolRanOn.has_value());
  CHECK(*toolRanOn == application.handlerThread());
  // Neither the server nor the session it was created with started the process-wide runtime.
  INFO("threads before: " << threadsBefore << ", after: " << threadsAfter);
  CHECK(threadsAfter == threadsBefore);
}

TEST_CASE("http runner: no server factory, request, notification or tool handler runs on an I/O thread", "[concurrency][cm][CM-N-192]")
{
  mcp::runtime::RuntimeOptions runtimeOptions;
  runtimeOptions.ioThreads = 1;
  runtimeOptions.handlerThreads = 2;
  runtimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);
  const cm_support::ShutDownOnExit<mcp::runtime::Runtime> shutDownOnExit(runtime);
  // The runtime has one I/O thread: this is it.
  const std::thread::id ioThread = threadOf(runtime->ioExecutor());

  const auto calls = std::make_shared<CallLog>();
  const auto noted = std::make_shared<Seen>();
  mcp::server::StreamableHttpServerRunner runner(
    [runtime, calls, noted]() -> std::shared_ptr<mcp::server::Server>
    {
      calls->record("server factory");
      auto server = mcp::server::Server::create(toolServerConfiguration(runtime));
      server->registerTool(toolDefinition("probe"),
                           [calls](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                           {
                             calls->record("tool handler");
                             return mcp::server::CallToolResult::text("probed");
                           });
      server->registerRequestHandler("test/echo",
                                     [calls](const RequestContext &, const Request &request) -> std::future<Response>
                                     {
                                       calls->record("request handler");
                                       return readyAnswer(request);
                                     });
      server->registerNotificationHandler("test/note",
                                          [calls, noted](const RequestContext &, const Notification &) -> void
                                          {
                                            calls->record("notification handler");
                                            noted->mark();
                                          });
      return server;
    },
    runnerOptions(runtime));
  runner.start();
  const std::string url = endpointUrl(runner);

  // The first session takes the server start() built; the second one has its server built by the
  // factory while the request that creates the session is served.
  const std::shared_ptr<Client> first = connectClient(url);
  const std::shared_ptr<Client> second = connectClient(url);
  const bool bothInitialized = initialized(*first) && initialized(*second);
  std::string toolText;
  bool echoed = false;
  std::optional<std::thread::id> notedOn;
  if (bothInitialized)
  {
    toolText = firstText(second->callTool("probe", JsonValue::object(), boundedRequestOptions()));
    std::future<Response> echo = second->sendRequest("test/echo", JsonValue::object(), boundedRequestOptions());
    echoed = answered(echo);
    second->sendNotification("test/note", JsonValue::object());
    notedOn = noted->waitForThread();
  }
  first->stop();
  second->stop();
  runner.stop();

  REQUIRE(bothInitialized);
  CHECK(toolText == "probed");
  CHECK(echoed);
  CHECK(notedOn.has_value());

  std::size_t factoryCalls = 0;
  for (const auto &[kind, thread] : calls->snapshot())
  {
    CAPTURE(kind);
    CHECK(thread != ioThread);
    if (kind == "server factory")
    {
      ++factoryCalls;
    }
  }
  // start() built one server and the second session another.
  CHECK(factoryCalls >= 2U);
}

TEST_CASE("http runner: a tool handler blocked on its client's reply delays no other request of its session", "[concurrency][cm][CM-N-148]")
{
  // Two handler threads: the blocked tool holds one of them.
  mcp::runtime::RuntimeOptions runtimeOptions;
  runtimeOptions.ioThreads = 1;
  runtimeOptions.handlerThreads = 2;
  runtimeOptions.blockingThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeOptions);
  const cm_support::ShutDownOnExit<mcp::runtime::Runtime> shutDownOnExit(runtime);

  const auto askReturned = std::make_shared<std::atomic<bool>>(false);
  mcp::server::StreamableHttpServerRunner runner(
    [runtime, askReturned]() -> std::shared_ptr<mcp::server::Server>
    {
      auto server = mcp::server::Server::create(toolServerConfiguration(runtime));
      const std::weak_ptr<mcp::server::Server> self = server;
      // "ask" sends a request to its client and blocks its thread until the reply is there.
      server->registerTool(toolDefinition("ask"),
                           [self, askReturned](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                           {
                             std::string text = "no reply";
                             if (const std::shared_ptr<mcp::server::Server> owner = self.lock())
                             {
                               Request question;
                               question.id = std::string("server-question-1");
                               question.method = "test/question";
                               question.params = JsonValue::object();
                               mcp::jsonrpc::OutboundRequestOptions options;
                               options.timeout = kBound;
                               const Response reply = owner->sendRequest(context.requestContext, std::move(question), std::move(options)).get();
                               if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply))
                               {
                                 text = "replied";
                               }
                             }
                             askReturned->store(true);
                             return mcp::server::CallToolResult::text(text);
                           });
      server->registerTool(toolDefinition("quick"), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("quick"); });
      return server;
    },
    runnerOptions(runtime));
  runner.start();

  // The client keeps the responder of the server's question until the case answers it.
  struct Question
  {
    std::mutex mutex;
    std::optional<mcp::jsonrpc::Responder> responder;
    std::optional<mcp::jsonrpc::RequestId> id;
  };
  const auto question = std::make_shared<Question>();
  const auto questionArrived = std::make_shared<Seen>();
  const std::shared_ptr<Client> client = Client::create();
  client->registerRequestHandler("test/question",
                                 [question, questionArrived](const RequestContext &, const Request &request, mcp::jsonrpc::Responder responder) -> void
                                 {
                                   {
                                     const std::scoped_lock lock(question->mutex);
                                     question->id = request.id;
                                     question->responder.emplace(std::move(responder));
                                   }
                                   questionArrived->mark();
                                 });
  mcp::transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = endpointUrl(runner);
  client->connectHttp(clientOptions);
  client->start();
  REQUIRE(initialized(*client));

  std::future<std::string> asking =
    std::async(std::launch::async, [client]() -> std::string { return firstText(client->callTool("ask", JsonValue::object(), boundedRequestOptions())); });
  const bool asked = questionArrived->waitForThread().has_value();

  // While "ask" blocks on its client, the session answers a ping and another tool call.
  std::future<Response> pong = client->sendRequest("ping", JsonValue::object(), boundedRequestOptions());
  const bool pinged = answered(pong);
  const std::string quickText = firstText(client->callTool("quick", JsonValue::object(), boundedRequestOptions()));
  const bool askStillBlocked = !askReturned->load();

  // The client replies; the blocked tool completes its own request.
  bool replied = false;
  {
    const std::scoped_lock lock(question->mutex);
    if (question->responder.has_value() && question->id.has_value())
    {
      mcp::jsonrpc::SuccessResponse reply;
      reply.id = *question->id;
      reply.result = JsonValue::object();
      replied = question->responder->respond(Response {std::move(reply)});
    }
  }
  const bool askAnswered = asking.wait_for(kBound) == std::future_status::ready;
  const std::string askText = askAnswered ? asking.get() : std::string();
  client->stop();
  runner.stop();

  REQUIRE(asked);
  CHECK(pinged);
  CHECK(quickText == "quick");
  CHECK(askStillBlocked);
  CHECK(replied);
  REQUIRE(askAnswered);
  CHECK(askText == "replied");
}

TEST_CASE("runner: 100 sessions created and ended change the process thread count by zero", "[concurrency][cm][CM-P-191]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  mcp::server::StreamableHttpServerRunner runner([]() -> std::shared_ptr<mcp::server::Server> { return mcp::server::Server::create(toolServerConfiguration(nullptr)); },
                                                 runnerOptions(nullptr));
  runner.start();
  const std::string url = endpointUrl(runner);

  // A session is created by initialize and ended by the DELETE of the client's stop().
  const auto useOneSession = [&url]() -> void
  {
    const std::shared_ptr<Client> client = connectClient(url);
    const bool clientInitialized = initialized(*client);
    std::future<Response> pong = client->sendRequest("ping", JsonValue::object(), boundedRequestOptions());
    const bool pinged = answered(pong);
    client->stop();
    REQUIRE(clientInitialized);
    REQUIRE(pinged);
  };

  // The first session starts the threads of the process-wide runtime.
  useOneSession();
  const long before = cm_support::processThreadCount();

  for (int index = 0; index < kSessionCount; ++index)
  {
    useOneSession();
  }

  const long after = cm_support::processThreadCount();
  runner.stop();
  INFO("threads before: " << before << ", after: " << after);
  CHECK(after == before);
}

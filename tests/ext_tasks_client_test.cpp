// Tasks extension (io.modelcontextprotocol/tasks, 2026-07-28), client side,
// against the SDK's own server over real Streamable HTTP (loopback socket):
// per-request declaration, typed results and task handles, polling with
// pollIntervalMs, input fulfilment, cancellation, Mcp-Name, and task
// subscriptions. Self-interop: both peers are this SDK.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/all.hpp>
#include <mcp/ext/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/all.hpp>

#include "ext_tasks_test_support.hpp"

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::server::CallToolResult;
using mcp::server::ToolCallContext;
using mcp::server::ToolTaskContext;
using mcp::util::TaskStatus;
using tsk_test::ObservedTaskStore;

/// A server behind a Streamable HTTP runner and an SDK client connected to it.
class HttpFixture
{
public:
  HttpFixture(const std::function<void(mcp::server::Server &)> &registerTools, bool declareTasks)
    : store(std::make_shared<ObservedTaskStore>())
  {
    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.endpoint.port = 0;
    runner = std::make_unique<mcp::server::StreamableHttpServerRunner>(
      [store = store, registerTools]() -> std::shared_ptr<mcp::server::Server>
      {
        auto server = tsk_test::makeServer(store);
        registerTools(*server);
        return server;
      },
      std::move(options));
    runner->start();

    client = mcp::client::Client::create();
    mcp::lifecycle::session::ElicitationCapability elicitation;
    elicitation.form = true;
    mcp::client::ClientInitializeConfiguration configuration;
    configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, std::nullopt, elicitation, std::nullopt, std::nullopt);
    client->setInitializeConfiguration(std::move(configuration));
    if (declareTasks)
    {
      client->declareExtension(std::string(mcp::util::kTasksExtensionId));
    }
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    client->setFormElicitationHandler(
      [](const mcp::client::ElicitationCreateContext &, const mcp::client::FormElicitationRequest &) -> mcp::client::FormElicitationResult
      {
        mcp::client::FormElicitationResult result;
        result.action = mcp::client::ElicitationAction::kAccept;
        result.content = JsonValue::object();
        (*result.content)["name"] = "Luca";
        return result;
      });

    mcp::transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner->localPort()) + "/mcp";
    client->connectHttp(clientOptions);
    client->start();
  }

  HttpFixture(const HttpFixture &) = delete;
  HttpFixture(HttpFixture &&) = delete;
  auto operator=(const HttpFixture &) -> HttpFixture & = delete;
  auto operator=(HttpFixture &&) -> HttpFixture & = delete;

  ~HttpFixture()
  {
    client->stop();
    runner->stop();
  }

  std::shared_ptr<ObservedTaskStore> store;
  std::unique_ptr<mcp::server::StreamableHttpServerRunner> runner;
  std::shared_ptr<mcp::client::Client> client;
};

auto gatedTool(const std::shared_ptr<tsk_test::Gate> &gate, mcp::server::ToolTaskOptions options = {}) -> mcp::server::ToolHandler
{
  return [gate, options](const ToolCallContext &) -> CallToolResult
  {
    return CallToolResult::runAsTask(
      [gate](ToolTaskContext &) -> CallToolResult
      {
        gate->wait();
        return CallToolResult::text("done");
      },
      options);
  };
}

/// Work that asks for one name per round (keys given) and greets them.
auto askingTool(std::vector<std::string> keys) -> mcp::server::ToolHandler
{
  return [keys](const ToolCallContext &) -> CallToolResult
  {
    return CallToolResult::runAsTask(
      [keys](ToolTaskContext &task) -> CallToolResult
      {
        std::string names;
        for (const std::string &key : keys)
        {
          mcp::mrtr::InputRequests requests;
          requests.emplace(key, tsk_test::nameElicitation());
          const auto answers = task.requestInput(std::move(requests));
          if (!answers.has_value())
          {
            return CallToolResult::errorText("no input");
          }
          names += (names.empty() ? "" : ",") + answers->at(key)["content"]["name"].as<std::string>();
        }
        return CallToolResult::text("Hello, " + names);
      });
  };
}

/// Collects task states delivered by Client::listenTasks.
class TaskInbox
{
public:
  auto push(const mcp::util::Task &task) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      tasks_.push_back(task);
    }
    condition_.notify_all();
  }

  auto waitForStatus(TaskStatus status) -> std::optional<mcp::util::Task>
  {
    std::unique_lock<std::mutex> lock(mutex_);
    std::optional<mcp::util::Task> found;
    condition_.wait_for(lock,
                        tsk_test::kBoundedWait,
                        [this, status, &found]() -> bool
                        {
                          for (const auto &task : tasks_)
                          {
                            if (task.status == status)
                            {
                              found = task;
                              return true;
                            }
                          }
                          return false;
                        });
    return found;
  }

  [[nodiscard]] auto taskIds() -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<std::string> ids;
    for (const auto &task : tasks_)
    {
      ids.push_back(task.taskId);
    }
    return ids;
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  std::vector<mcp::util::Task> tasks_;
};

/// A further stateless SDK client of @p fixture's server (another caller),
/// declaring the tasks extension and form elicitation.
auto connectAnotherClient(const HttpFixture &fixture) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  mcp::lifecycle::session::ElicitationCapability elicitation;
  elicitation.form = true;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, std::nullopt, elicitation, std::nullopt, std::nullopt);
  client->setInitializeConfiguration(std::move(configuration));
  client->declareExtension(std::string(mcp::util::kTasksExtensionId));
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(fixture.runner->localPort()) + "/mcp";
  client->connectHttp(options);
  client->start();
  return client;
}

auto firstText(const JsonValue &toolResult) -> std::string
{
  return toolResult["content"][0]["text"].as<std::string>();
}

}  // namespace

// ---------------------------------------------------------------------------
// TSK-02 per-request declaration
// ---------------------------------------------------------------------------

TEST_CASE("TSK-02: a client that declares the extension carries it on every request", "[ext][ext_tasks][TSK-P-020]")
{
  const auto seen = std::make_shared<std::vector<bool>>();
  const auto seenMutex = std::make_shared<std::mutex>();
  const HttpFixture fixture(
    [seen, seenMutex](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server,
                             "probe",
                             [seen, seenMutex](const ToolCallContext &call) -> CallToolResult
                             {
                               const std::scoped_lock lock(*seenMutex);
                               seen->push_back(call.taskCreationAllowed && mcp::ext::clientDeclaresExtension(call.requestContext, mcp::util::kTasksExtensionId));
                               return CallToolResult::text("ok");
                             });
    },
    /*declareTasks=*/true);

  static_cast<void>(fixture.client->callTool("probe"));
  static_cast<void>(fixture.client->callTool("probe"));
  const std::scoped_lock lock(*seenMutex);
  REQUIRE(*seen == std::vector<bool> {true, true});
}

TEST_CASE("TSK-02: without a declaration, or after withdrawing it, requests carry none", "[ext][ext_tasks][TSK-N-020]")
{
  const auto seen = std::make_shared<std::vector<bool>>();
  const auto seenMutex = std::make_shared<std::mutex>();
  const HttpFixture fixture(
    [seen, seenMutex](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server,
                             "probe",
                             [seen, seenMutex](const ToolCallContext &call) -> CallToolResult
                             {
                               const std::scoped_lock lock(*seenMutex);
                               seen->push_back(call.taskCreationAllowed);
                               return CallToolResult::text("ok");
                             });
    },
    /*declareTasks=*/false);

  static_cast<void>(fixture.client->callTool("probe"));
  fixture.client->declareExtension(std::string(mcp::util::kTasksExtensionId));
  static_cast<void>(fixture.client->callTool("probe"));
  REQUIRE(fixture.client->withdrawExtension(mcp::util::kTasksExtensionId));
  static_cast<void>(fixture.client->callTool("probe"));
  const std::scoped_lock lock(*seenMutex);
  REQUIRE(*seen == std::vector<bool> {false, true, false});
}

// ---------------------------------------------------------------------------
// TSK-04, TSK-05 typed results
// ---------------------------------------------------------------------------

TEST_CASE("TSK-04: the client surfaces -32021 as MissingRequiredCapabilityError naming the extension", "[ext][ext_tasks][TSK-P-041]")
{
  const HttpFixture fixture(
    [](mcp::server::Server &server) -> void
    { tsk_test::registerTool(server, "task_only", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required")); },
    /*declareTasks=*/false);

  try
  {
    static_cast<void>(fixture.client->callToolOrTask("task_only"));
    FAIL("callToolOrTask must throw");
  }
  catch (const mcp::client::MissingRequiredCapabilityError &error)
  {
    REQUIRE(error.requiredCapabilities()["extensions"].contains(std::string(mcp::util::kTasksExtensionId)));
  }
  REQUIRE(fixture.store->createdTaskIds().empty());
}

TEST_CASE("TSK-04: a declaring client is not refused by a task-only tool", "[ext][ext_tasks][TSK-N-041]")
{
  const HttpFixture fixture(
    [](mcp::server::Server &server) -> void
    { tsk_test::registerTool(server, "task_only", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required")); },
    /*declareTasks=*/true);

  const mcp::client::ToolCallOutcome outcome = fixture.client->callToolOrTask("task_only");
  REQUIRE(outcome.isTask());
  REQUIRE(fixture.store->awaitTerminal(outcome.task->taskId()).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-05: callToolOrTask returns the tool result or a typed task handle", "[ext][ext_tasks][TSK-P-050]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.pollIntervalMs = 250;
  options.ttlMs = 60000;
  const HttpFixture fixture(
    [gate, options](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server, "greet", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("hello"); });
      tsk_test::registerTool(server, "slow_compute", gatedTool(gate, options));
    },
    true);

  const mcp::client::ToolCallOutcome direct = fixture.client->callToolOrTask("greet");
  REQUIRE_FALSE(direct.isTask());
  REQUIRE(direct.result->content[0]["text"].as<std::string>() == "hello");

  const mcp::client::ToolCallOutcome deferred = fixture.client->callToolOrTask("slow_compute");
  REQUIRE(deferred.isTask());
  REQUIRE_FALSE(deferred.result.has_value());
  REQUIRE(deferred.task->task.status == TaskStatus::kWorking);
  REQUIRE(deferred.task->task.pollInterval == std::optional<std::int64_t>(250));
  REQUIRE(deferred.task->task.ttl == std::optional<std::int64_t>(60000));
  REQUIRE(deferred.task->method == "tools/call");
  gate->open();
  REQUIRE(fixture.store->awaitTerminal(deferred.task->taskId()).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-05: resultType task is invalid without negotiation or on another method", "[ext][ext_tasks][TSK-N-050]")
{
  const JsonValue createTaskResult =
    JsonValue::parse(R"({"resultType":"task","taskId":"t","status":"working","createdAt":"2026-07-28T10:00:00Z","lastUpdatedAt":"2026-07-28T10:00:00Z","ttlMs":null})");

  const HttpFixture undeclared([](mcp::server::Server &) -> void {}, /*declareTasks=*/false);
  REQUIRE_THROWS_AS(undeclared.client->validateResultType("tools/call", createTaskResult), std::runtime_error);

  const HttpFixture declared([](mcp::server::Server &) -> void {}, /*declareTasks=*/true);
  REQUIRE(declared.client->validateResultType("tools/call", createTaskResult) == "task");
  REQUIRE_THROWS_AS(declared.client->validateResultType("prompts/get", createTaskResult), std::runtime_error);
  REQUIRE_THROWS_AS(declared.client->validateResultType("tasks/get", createTaskResult), std::runtime_error);
}

// ---------------------------------------------------------------------------
// TSK-09, TSK-15, TSK-16, TSK-21 typed task methods over HTTP
// ---------------------------------------------------------------------------

TEST_CASE("TSK-09: fetchTask returns the typed status variant", "[ext][ext_tasks][TSK-P-091]")
{
  const HttpFixture fixture([](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "ask_name", askingTool({"name"})); }, true);

  const mcp::client::ToolCallOutcome outcome = fixture.client->callToolOrTask("ask_name");
  REQUIRE(outcome.isTask());
  const std::string taskId = outcome.task->taskId();
  REQUIRE(fixture.store->waitForStatus(taskId, TaskStatus::kInputRequired));

  const mcp::util::Task waiting = fixture.client->fetchTask(taskId);
  REQUIRE(waiting.status == TaskStatus::kInputRequired);
  REQUIRE(waiting.inputRequests.value().contains("name"));

  mcp::mrtr::InputResponses responses;
  responses.emplace("name", tsk_test::acceptedName("Ada"));
  fixture.client->provideTaskInput(taskId, std::move(responses));
  REQUIRE(fixture.store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);

  const mcp::util::Task completed = fixture.client->fetchTask(taskId);
  REQUIRE(completed.status == TaskStatus::kCompleted);
  REQUIRE(firstText(completed.result.value()) == "Hello, Ada");
}

TEST_CASE("TSK-09: fetchTask refuses an unknown task", "[ext][ext_tasks][TSK-N-091]")
{
  const HttpFixture fixture([](mcp::server::Server &) -> void {}, true);
  REQUIRE_THROWS_AS(fixture.client->fetchTask("no-such-task"), std::runtime_error);
}

TEST_CASE("TSK-15: provideTaskInput delivers a partial answer and the task keeps waiting for the rest", "[ext][ext_tasks][TSK-P-151]")
{
  const HttpFixture fixture(
    [](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server,
                             "two_questions",
                             [](const ToolCallContext &) -> CallToolResult
                             {
                               return CallToolResult::runAsTask(
                                 [](ToolTaskContext &task) -> CallToolResult
                                 {
                                   mcp::mrtr::InputRequests requests;
                                   requests.emplace("a", tsk_test::nameElicitation());
                                   requests.emplace("b", tsk_test::nameElicitation());
                                   const auto answers = task.requestInput(std::move(requests));
                                   return CallToolResult::text(answers.has_value() ? std::to_string(answers->size()) : std::string("none"));
                                 });
                             });
    },
    true);

  const std::string taskId = fixture.client->callToolOrTask("two_questions").task.value().taskId();
  REQUIRE(fixture.store->waitForStatus(taskId, TaskStatus::kInputRequired));
  mcp::mrtr::InputResponses partial;
  partial.emplace("a", tsk_test::acceptedName("Ada"));
  fixture.client->provideTaskInput(taskId, std::move(partial));

  const mcp::util::Task waiting = fixture.client->fetchTask(taskId);
  REQUIRE(waiting.status == TaskStatus::kInputRequired);
  REQUIRE_FALSE(waiting.inputRequests->contains("a"));
  REQUIRE(waiting.inputRequests->contains("b"));

  mcp::mrtr::InputResponses rest;
  rest.emplace("b", tsk_test::acceptedName("Bob"));
  fixture.client->provideTaskInput(taskId, std::move(rest));
  REQUIRE(fixture.store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-15: provideTaskInput for an unknown task throws", "[ext][ext_tasks][TSK-N-151]")
{
  const HttpFixture fixture([](mcp::server::Server &) -> void {}, true);
  mcp::mrtr::InputResponses responses;
  responses.emplace("name", tsk_test::acceptedName("Ada"));
  REQUIRE_THROWS_AS(fixture.client->provideTaskInput("no-such-task", std::move(responses)), std::runtime_error);
}

TEST_CASE("TSK-16: requestTaskCancellation is acknowledged, also for a finished task", "[ext][ext_tasks][TSK-P-161]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  const HttpFixture fixture([gate](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "slow_compute", gatedTool(gate)); }, true);

  const std::string taskId = fixture.client->callToolOrTask("slow_compute").task.value().taskId();
  fixture.client->requestTaskCancellation(taskId);
  REQUIRE(fixture.client->fetchTask(taskId).status == TaskStatus::kCancelled);
  REQUIRE_NOTHROW(fixture.client->requestTaskCancellation(taskId));
  gate->open();
}

TEST_CASE("TSK-16: requestTaskCancellation of an unknown task throws", "[ext][ext_tasks][TSK-N-161]")
{
  const HttpFixture fixture([](mcp::server::Server &) -> void {}, true);
  REQUIRE_THROWS_AS(fixture.client->requestTaskCancellation("no-such-task"), std::runtime_error);
}

TEST_CASE("TSK-21: the client's task requests pass the server's Mcp-Name check over Streamable HTTP", "[ext][ext_tasks][TSK-P-210]")
{
  // The runner answers a tasks/get, tasks/update or tasks/cancel without a
  // matching Mcp-Name with HTTP 400 (TSK-N-210): these calls succeed only
  // because the client sends Mcp-Name: <taskId>.
  const HttpFixture fixture([](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "ask_name", askingTool({"name"})); }, true);

  const std::string taskId = fixture.client->callToolOrTask("ask_name").task.value().taskId();
  REQUIRE(fixture.store->waitForStatus(taskId, TaskStatus::kInputRequired));
  REQUIRE(fixture.client->fetchTask(taskId).status == TaskStatus::kInputRequired);
  mcp::mrtr::InputResponses responses;
  responses.emplace("name", tsk_test::acceptedName("Ada"));
  fixture.client->provideTaskInput(taskId, std::move(responses));
  REQUIRE(fixture.store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  fixture.client->requestTaskCancellation(taskId);
}

// ---------------------------------------------------------------------------
// TSK-13 (client), TSK-24 polling and handles
// ---------------------------------------------------------------------------

TEST_CASE("TSK-13: waitForTask answers each input key once through the client's handlers", "[ext][ext_tasks][TSK-P-131]")
{
  const HttpFixture fixture([](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "ask_twice", askingTool({"first", "second"})); }, true);

  mcp::client::TaskHandle handle = fixture.client->callToolOrTask("ask_twice").task.value();
  const auto presented = std::make_shared<std::vector<std::string>>();
  mcp::client::TaskWaitOptions options;
  options.sleep = [](std::chrono::milliseconds) -> void {};
  options.inputFetcher = [presented](const mcp::mrtr::InputRequiredResult &pending) -> std::optional<mcp::mrtr::InputResponses>
  {
    mcp::mrtr::InputResponses responses;
    for (const auto &[key, request] : *pending.inputRequests)
    {
      static_cast<void>(request);
      presented->push_back(key);
      responses.emplace(key, tsk_test::acceptedName(key == "first" ? "Ada" : "Lovelace"));
    }
    return responses;
  };

  const mcp::util::Task finished = fixture.client->waitForTask(handle, options);
  REQUIRE(finished.status == TaskStatus::kCompleted);
  REQUIRE(firstText(finished.result.value()) == "Hello, Ada,Lovelace");
  REQUIRE(*presented == std::vector<std::string> {"first", "second"});
  REQUIRE(handle.answeredInputKeys == std::set<std::string> {"first", "second"});
}

TEST_CASE("TSK-13: a resumed handle never answers a key it answered before", "[ext][ext_tasks][TSK-N-131]")
{
  const HttpFixture fixture([](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "ask_name", askingTool({"name"})); }, true);

  mcp::client::TaskHandle handle = fixture.client->callToolOrTask("ask_name").task.value();
  REQUIRE(fixture.store->waitForStatus(handle.taskId(), TaskStatus::kInputRequired));
  handle.answeredInputKeys.insert("name");

  const auto fetches = std::make_shared<std::atomic<int>>(0);
  const auto client = fixture.client;
  const std::string taskId = handle.taskId();
  mcp::client::TaskWaitOptions options;
  options.inputFetcher = [fetches](const mcp::mrtr::InputRequiredResult &) -> std::optional<mcp::mrtr::InputResponses>
  {
    ++*fetches;
    return std::nullopt;
  };
  // The answer arrives through another path (the instance that answered
  // before the restart): the first wait delivers it.
  options.sleep = [client, taskId](std::chrono::milliseconds) -> void
  {
    mcp::mrtr::InputResponses responses;
    responses.emplace("name", tsk_test::acceptedName("Ada"));
    try
    {
      client->provideTaskInput(taskId, std::move(responses));
    }
    catch (const std::exception &)
    {
      // Later waits find nothing outstanding; the key is gone.
    }
  };

  const mcp::util::Task finished = fixture.client->waitForTask(handle, options);
  REQUIRE(finished.status == TaskStatus::kCompleted);
  REQUIRE(fetches->load() == 0);
}

TEST_CASE("TSK-24: waitForTask polls at pollIntervalMs until terminal and the handle survives a restart", "[ext][ext_tasks][TSK-P-240]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.pollIntervalMs = 250;
  const HttpFixture fixture([gate, options](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "slow_compute", gatedTool(gate, options)); }, true);

  const mcp::client::TaskHandle original = fixture.client->callToolOrTask("slow_compute").task.value();

  // Persist and restore, as a client that restarted would.
  mcp::client::TaskHandle restored = mcp::client::TaskHandle::fromJson(JsonValue::parse(original.toJson().to_string()));
  REQUIRE(restored.taskId() == original.taskId());
  REQUIRE(restored.task.pollInterval == std::optional<std::int64_t>(250));

  const auto waits = std::make_shared<std::vector<std::chrono::milliseconds>>();
  const auto store = fixture.store;
  const std::string taskId = original.taskId();
  mcp::client::TaskWaitOptions waitOptions;
  waitOptions.sleep = [waits, gate, store, taskId](std::chrono::milliseconds interval) -> void
  {
    waits->push_back(interval);
    if (waits->size() == 2)
    {
      gate->open();
      static_cast<void>(store->awaitTerminal(taskId));
    }
  };
  const auto observed = std::make_shared<std::vector<TaskStatus>>();
  waitOptions.onStatus = [observed](const mcp::util::Task &task) -> void { observed->push_back(task.status); };

  const mcp::util::Task finished = fixture.client->waitForTask(restored, waitOptions);
  REQUIRE(finished.status == TaskStatus::kCompleted);
  REQUIRE(firstText(finished.result.value()) == "done");
  REQUIRE(*waits == std::vector<std::chrono::milliseconds> {std::chrono::milliseconds(250), std::chrono::milliseconds(250)});
  REQUIRE(*observed == std::vector<TaskStatus> {TaskStatus::kWorking, TaskStatus::kWorking, TaskStatus::kCompleted});
  REQUIRE(restored.task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-24: waitForTask gives up at its timeout, declined input sends nothing, and malformed handles are refused", "[ext][ext_tasks][TSK-N-240]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.pollIntervalMs = 250;
  mcp::server::ToolTaskOptions unevenOptions;
  unevenOptions.pollIntervalMs = 400;
  const HttpFixture fixture(
    [gate, options, unevenOptions](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server, "slow_compute", gatedTool(gate, options));
      tsk_test::registerTool(server, "uneven_compute", gatedTool(gate, unevenOptions));
      tsk_test::registerTool(server, "ask_name", askingTool({"name"}));
    },
    true);

  // Timeout on a fake clock: polls at 0, 250, 500, 750 and the deadline.
  mcp::client::TaskHandle slow = fixture.client->callToolOrTask("slow_compute").task.value();
  const auto start = std::chrono::steady_clock::now();
  const auto now = std::make_shared<std::chrono::steady_clock::time_point>(start);
  const auto sleeps = std::make_shared<std::vector<std::chrono::milliseconds>>();
  const auto polls = std::make_shared<int>(0);
  mcp::client::TaskWaitOptions timeoutOptions;
  timeoutOptions.timeout = std::chrono::milliseconds(1000);
  timeoutOptions.clock = [now]() -> std::chrono::steady_clock::time_point { return *now; };
  timeoutOptions.sleep = [now, sleeps](std::chrono::milliseconds interval) -> void
  {
    sleeps->push_back(interval);
    *now += interval;
  };
  timeoutOptions.onStatus = [polls](const mcp::util::Task &) -> void { ++*polls; };
  REQUIRE_THROWS_AS(fixture.client->waitForTask(slow, timeoutOptions), std::runtime_error);
  REQUIRE(sleeps->size() == 4);
  REQUIRE(*polls == 5);

  // An interval that does not divide the timeout: the last wait is cut to
  // the deadline and the task is polled once more there, never later.
  mcp::client::TaskHandle uneven = fixture.client->callToolOrTask("uneven_compute").task.value();
  *now = start;
  sleeps->clear();
  *polls = 0;
  REQUIRE_THROWS_AS(fixture.client->waitForTask(uneven, timeoutOptions), std::runtime_error);
  REQUIRE(*sleeps == std::vector<std::chrono::milliseconds> {std::chrono::milliseconds(400), std::chrono::milliseconds(400), std::chrono::milliseconds(200)});
  REQUIRE(*polls == 4);
  REQUIRE(*now - start == std::chrono::milliseconds(1000));
  gate->open();

  // Declined input: no tasks/update is sent, the key stays outstanding.
  mcp::client::TaskHandle asking = fixture.client->callToolOrTask("ask_name").task.value();
  REQUIRE(fixture.store->waitForStatus(asking.taskId(), TaskStatus::kInputRequired));
  mcp::client::TaskWaitOptions declineOptions;
  declineOptions.inputFetcher = [](const mcp::mrtr::InputRequiredResult &) -> std::optional<mcp::mrtr::InputResponses> { return std::nullopt; };
  REQUIRE_THROWS_AS(fixture.client->waitForTask(asking, declineOptions), std::runtime_error);
  REQUIRE(asking.answeredInputKeys.empty());
  REQUIRE(fixture.client->fetchTask(asking.taskId()).inputRequests.value().contains("name"));
  fixture.client->requestTaskCancellation(asking.taskId());

  REQUIRE_THROWS_AS(mcp::client::TaskHandle::fromJson(JsonValue::object()), std::invalid_argument);
  JsonValue noTaskId = slow.toJson();
  noTaskId.erase("taskId");
  REQUIRE_THROWS_AS(mcp::client::TaskHandle::fromJson(noTaskId), std::invalid_argument);
  JsonValue badStatus = slow.toJson();
  badStatus["status"] = "sleeping";
  REQUIRE_THROWS_AS(mcp::client::TaskHandle::fromJson(badStatus), std::invalid_argument);
}

// ---------------------------------------------------------------------------
// TSK-18, TSK-19 subscriptions end to end over Streamable HTTP
// ---------------------------------------------------------------------------

TEST_CASE("TSK-18: notifications/tasks reach the client over Streamable HTTP for the subscribed task", "[ext][ext_tasks][TSK-P-180]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  const HttpFixture fixture([gate](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "slow_compute", gatedTool(gate)); }, true);

  const std::string taskId = fixture.client->callToolOrTask("slow_compute").task.value().taskId();
  const auto inbox = std::make_shared<TaskInbox>();
  const auto subscription = fixture.client->listenTasks({taskId}, [inbox](const mcp::util::Task &task) -> void { inbox->push(task); });
  REQUIRE(subscription->acknowledgedFilter().value().taskIds == std::vector<std::string> {taskId});

  gate->open();
  const std::optional<mcp::util::Task> completed = inbox->waitForStatus(TaskStatus::kCompleted);
  REQUIRE(completed.has_value());
  REQUIRE(completed->taskId == taskId);
  REQUIRE(firstText(completed->result.value()) == "done");
  subscription->cancel();
}

TEST_CASE("TSK-18: only acknowledged task ids are delivered to the client", "[ext][ext_tasks][TSK-N-180]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  const HttpFixture fixture(
    [gate](mcp::server::Server &server) -> void
    {
      tsk_test::registerTool(server, "slow_compute", gatedTool(gate));
      tsk_test::registerTool(server, "ask_name", askingTool({"name"}));
    },
    true);

  // Caller A subscribes to its own task (and an unknown id, left out).
  const std::string taskId = fixture.client->callToolOrTask("slow_compute").task.value().taskId();
  const auto inbox = std::make_shared<TaskInbox>();
  const auto subscription = fixture.client->listenTasks({taskId, "no-such-task"}, [inbox](const mcp::util::Task &task) -> void { inbox->push(task); });
  REQUIRE(subscription->acknowledgedFilter().value().taskIds == std::vector<std::string> {taskId});

  // Caller B changes its own task. A tasks/update fans out before it is
  // acknowledged, so anything B's change pushed to A's stream is ahead of
  // A's own completion below: the check does not depend on timing.
  const auto other = connectAnotherClient(fixture);
  const std::string otherId = other->callToolOrTask("ask_name").task.value().taskId();
  REQUIRE(fixture.store->waitForStatus(otherId, TaskStatus::kInputRequired));
  mcp::mrtr::InputResponses answer;
  answer.emplace("name", tsk_test::acceptedName("Ada"));
  other->provideTaskInput(otherId, std::move(answer));
  REQUIRE(fixture.store->awaitTerminal(otherId).task.status == TaskStatus::kCompleted);

  gate->open();
  const std::optional<mcp::util::Task> completed = inbox->waitForStatus(TaskStatus::kCompleted);
  REQUIRE(completed.has_value());
  REQUIRE(completed->taskId == taskId);
  for (const std::string &delivered : inbox->taskIds())
  {
    REQUIRE(delivered == taskId);
  }
  subscription->cancel();
  other->stop();
}

TEST_CASE("TSK-24: a huge pollIntervalMs is capped and never waits past the deadline", "[ext][ext_tasks][TSK-N-241]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.pollIntervalMs = std::int64_t {9007199254740991};  // 2^53-1, the schema maximum
  const HttpFixture fixture([gate, options](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "slow_compute", gatedTool(gate, options)); }, true);

  mcp::client::TaskHandle handle = fixture.client->callToolOrTask("slow_compute").task.value();
  REQUIRE(handle.task.pollInterval == std::optional<std::int64_t>(std::int64_t {9007199254740991}));
  const auto start = std::chrono::steady_clock::now();
  const auto now = std::make_shared<std::chrono::steady_clock::time_point>(start);
  const auto sleeps = std::make_shared<std::vector<std::chrono::milliseconds>>();
  mcp::client::TaskWaitOptions withTimeout;
  withTimeout.timeout = std::chrono::milliseconds(1000);
  withTimeout.clock = [now]() -> std::chrono::steady_clock::time_point { return *now; };
  withTimeout.sleep = [now, sleeps](std::chrono::milliseconds interval) -> void
  {
    sleeps->push_back(interval);
    *now += interval;
  };
  REQUIRE_THROWS_AS(fixture.client->waitForTask(handle, withTimeout), std::runtime_error);
  REQUIRE(*sleeps == std::vector<std::chrono::milliseconds> {std::chrono::milliseconds(1000)});
  REQUIRE(*now - start == std::chrono::milliseconds(1000));

  // Without a timeout every wait is capped by maxPollInterval.
  sleeps->clear();
  const auto store = fixture.store;
  const std::string taskId = handle.taskId();
  mcp::client::TaskWaitOptions capped;
  capped.maxPollInterval = std::chrono::milliseconds(50);
  capped.sleep = [sleeps, gate, store, taskId](std::chrono::milliseconds interval) -> void
  {
    sleeps->push_back(interval);
    if (sleeps->size() == 2)
    {
      gate->open();
      static_cast<void>(store->awaitTerminal(taskId));
    }
  };
  REQUIRE(fixture.client->waitForTask(handle, capped).status == TaskStatus::kCompleted);
  REQUIRE(*sleeps == std::vector<std::chrono::milliseconds> {std::chrono::milliseconds(50), std::chrono::milliseconds(50)});
}

TEST_CASE("TSK-19: a declaring client's task subscription is acknowledged", "[ext][ext_tasks][TSK-P-190]")
{
  const auto gate = std::make_shared<tsk_test::Gate>();
  const HttpFixture fixture([gate](mcp::server::Server &server) -> void { tsk_test::registerTool(server, "slow_compute", gatedTool(gate)); }, true);

  const std::string taskId = fixture.client->callToolOrTask("slow_compute").task.value().taskId();
  const auto subscription = fixture.client->listenTasks({taskId}, [](const mcp::util::Task &) -> void {});
  REQUIRE(subscription->isActive());
  REQUIRE(subscription->acknowledgedFilter().has_value());
  REQUIRE_FALSE(subscription->error().has_value());
  subscription->cancel();
  gate->open();
}

TEST_CASE("TSK-19: a task subscription without the declaration fails at the caller with -32021", "[ext][ext_tasks][TSK-N-191]")
{
  const HttpFixture fixture([](mcp::server::Server &) -> void {}, /*declareTasks=*/false);
  const auto delivered = std::make_shared<std::atomic<int>>(0);
  try
  {
    static_cast<void>(fixture.client->listenTasks({"any"}, [delivered](const mcp::util::Task &) -> void { ++*delivered; }));
    FAIL("listenTasks must throw");
  }
  catch (const mcp::client::MissingRequiredCapabilityError &error)
  {
    REQUIRE(error.requiredCapabilities()["extensions"].contains(std::string(mcp::util::kTasksExtensionId)));
  }
  REQUIRE(delivered->load() == 0);
}

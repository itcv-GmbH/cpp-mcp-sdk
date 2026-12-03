// Tasks extension (io.modelcontextprotocol/tasks, 2026-07-28), server side:
// per-request task creation through the tool handler API, the task
// lifecycle, in-task input, failure, cancellation, TTL, auth binding and
// task subscriptions. In-process: requests go through Server::handleRequest.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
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
#include <mcp/jsonrpc/all.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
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

constexpr std::int32_t kInvalidParams = -32602;
constexpr std::int32_t kMissingCapability = -32021;

auto tasksValidator() -> const mcp::schema::Validator &
{
  static const mcp::schema::Validator validator = mcp::schema::Validator::loadTasksExtensionSchema();
  return validator;
}

auto taskIdOf(const mcp::jsonrpc::Response &response) -> std::string
{
  const JsonValue result = tsk_test::successResult(response);
  REQUIRE(result["resultType"].as<std::string>() == "task");
  return result["taskId"].as<std::string>();
}

auto getTask(mcp::server::Server &server, const std::string &taskId, const std::optional<std::string> &authContext = std::nullopt) -> JsonValue
{
  return tsk_test::successResult(tsk_test::taskRequest(server, 900, "tasks/get", taskId, authContext));
}

auto updateTask(mcp::server::Server &server, const std::string &taskId, JsonValue responses, const std::optional<std::string> &authContext = std::nullopt) -> mcp::jsonrpc::Response
{
  JsonValue params = JsonValue::object();
  params["inputResponses"] = std::move(responses);
  return tsk_test::taskRequest(server, 901, "tasks/update", taskId, authContext, std::move(params));
}

auto firstText(const JsonValue &toolResult) -> std::string
{
  return toolResult["content"][0]["text"].as<std::string>();
}

/// Records the messages of a subscription stream.
class RecordingSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const mcp::jsonrpc::Message &message) -> bool override
  {
    {
      const std::scoped_lock lock(mutex_);
      messages_.push_back(message);
    }
    condition_.notify_all();
    return true;
  }

  /// Blocks (bounded) until a notifications/tasks with @p status arrived.
  auto waitForTaskStatus(const std::string &status) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock,
                               tsk_test::kBoundedWait,
                               [this, &status]() -> bool
                               {
                                 for (const auto &message : messages_)
                                 {
                                   if (std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == "notifications/tasks"
                                       && std::get<mcp::jsonrpc::Notification>(message).params.value()["status"].as<std::string>() == status)
                                   {
                                     return true;
                                   }
                                 }
                                 return false;
                               });
  }
  [[nodiscard]] auto methods() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<std::string> methods;
    for (const auto &message : messages_)
    {
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
      {
        methods.push_back(std::get<mcp::jsonrpc::Notification>(message).method);
      }
    }
    return methods;
  }

  [[nodiscard]] auto taskStatuses() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<std::string> statuses;
    for (const auto &message : messages_)
    {
      if (std::holds_alternative<mcp::jsonrpc::Notification>(message) && std::get<mcp::jsonrpc::Notification>(message).method == "notifications/tasks")
      {
        statuses.push_back(std::get<mcp::jsonrpc::Notification>(message).params.value()["status"].as<std::string>());
      }
    }
    return statuses;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::vector<mcp::jsonrpc::Message> messages_;
};

auto openTaskSubscription(mcp::server::Server &server,
                          std::int64_t id,
                          const std::vector<std::string> &taskIds,
                          const std::optional<std::string> &authContext,
                          const std::shared_ptr<RecordingSink> &sink,
                          bool declareTasks = true) -> std::pair<std::optional<mcp::jsonrpc::Response>, std::vector<mcp::jsonrpc::Message>>
{
  JsonValue params = JsonValue::object();
  params["notifications"] = JsonValue::object();
  params["notifications"]["taskIds"] = JsonValue::array();
  for (const std::string &taskId : taskIds)
  {
    params["notifications"]["taskIds"].push_back(taskId);
  }

  mcp::jsonrpc::RequestContext context;
  context.authContext = authContext;
  std::vector<mcp::jsonrpc::Message> ackOut;
  std::optional<mcp::jsonrpc::Response> error = server.openSubscriptionStream(
    context, tsk_test::modernRequest(id, "subscriptions/listen", std::move(params), declareTasks), sink, ackOut, [](const std::optional<mcp::jsonrpc::Response> &) -> void {});
  if (!error.has_value())
  {
    REQUIRE(server.subscriptionRegistry()->activate(mcp::jsonrpc::RequestId {id}));
  }
  return {std::move(error), std::move(ackOut)};
}

auto acknowledgedTaskIds(const std::vector<mcp::jsonrpc::Message> &ackOut) -> std::vector<std::string>
{
  REQUIRE(ackOut.size() == 1);
  const JsonValue params = std::get<mcp::jsonrpc::Notification>(ackOut.front()).params.value();
  std::vector<std::string> ids;
  if (params["notifications"].contains("taskIds"))
  {
    for (const auto &id : params["notifications"]["taskIds"].array_range())
    {
      ids.push_back(id.as<std::string>());
    }
  }
  return ids;
}

/// Tool whose task work waits for @p gate, then returns "done".
auto gatedTaskTool(const std::shared_ptr<tsk_test::Gate> &gate, mcp::server::ToolTaskOptions options = {}) -> mcp::server::ToolHandler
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

/// Clock shared by a fake-clock store and the test.
struct FakeClock
{
  std::chrono::system_clock::time_point base = std::chrono::system_clock::now();
  std::atomic<std::int64_t> offsetMs {0};

  auto now() const -> std::chrono::system_clock::time_point { return base + std::chrono::milliseconds(offsetMs.load()); }
};

}  // namespace

// ---------------------------------------------------------------------------
// TSK-01 advertisement
// ---------------------------------------------------------------------------

TEST_CASE("TSK-01: server/discover advertises the tasks extension when enabled", "[ext][ext_tasks][TSK-P-010]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const JsonValue result = tsk_test::successResult(server->handleRequest({}, tsk_test::modernRequest(1, "server/discover", JsonValue::object(), false)).get());
  REQUIRE(result["capabilities"]["extensions"].contains(std::string(mcp::util::kTasksExtensionId)));
  REQUIRE(result["capabilities"]["extensions"][std::string(mcp::util::kTasksExtensionId)] == JsonValue::object());
  REQUIRE_FALSE(result["capabilities"].contains("tasks"));
}

TEST_CASE("TSK-01: a server that did not enable the extension neither advertises nor serves it", "[ext][ext_tasks][TSK-N-010]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store, /*enableTasks=*/false);
  const JsonValue result = tsk_test::successResult(server->handleRequest({}, tsk_test::modernRequest(1, "server/discover", JsonValue::object(), false)).get());
  REQUIRE_FALSE(result["capabilities"].contains("extensions"));
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 2, "tasks/get", "any")).code == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
}

// ---------------------------------------------------------------------------
// TSK-03, TSK-04, TSK-06 task creation decided by the server per request
// ---------------------------------------------------------------------------

TEST_CASE("TSK-03: a declaring request to a task tool receives CreateTaskResult", "[ext][ext_tasks][TSK-P-030]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "always_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "always_task"));
  REQUIRE(store->createdTaskIds() == std::vector<std::string> {taskId});
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-03: without the declaration no CreateTaskResult is returned and no task is created", "[ext][ext_tasks][TSK-N-030]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "maybe_task",
                         [](const ToolCallContext &) -> CallToolResult
                         { return CallToolResult::runAsTask([](ToolTaskContext &) -> CallToolResult { return CallToolResult::text("ran inline"); }); });
  tsk_test::registerTool(*server, "optional_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("sync"); }, std::string("optional"));

  const JsonValue inline_ = tsk_test::successResult(tsk_test::callTool(*server, 1, "maybe_task", JsonValue::object(), /*declareTasks=*/false));
  REQUIRE(inline_["resultType"].as<std::string>() == "complete");
  REQUIRE(firstText(inline_) == "ran inline");
  REQUIRE_FALSE(inline_.contains("taskId"));

  const JsonValue optional = tsk_test::successResult(tsk_test::callTool(*server, 2, "optional_task", JsonValue::object(), /*declareTasks=*/false));
  REQUIRE(optional["resultType"].as<std::string>() == "complete");
  REQUIRE(store->createdTaskIds().empty());
}

TEST_CASE("TSK-04: a task-only tool refuses an undeclared request with -32021 naming the extension", "[ext][ext_tasks][TSK-P-040]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto runs = std::make_shared<std::atomic<int>>(0);
  tsk_test::registerTool(
    *server,
    "task_only",
    [runs](const ToolCallContext &) -> CallToolResult
    {
      ++*runs;
      return CallToolResult::text("done");
    },
    std::string("required"));

  const mcp::JsonRpcError error = tsk_test::errorOf(tsk_test::callTool(*server, 1, "task_only", JsonValue::object(), /*declareTasks=*/false));
  REQUIRE(error.code == kMissingCapability);
  REQUIRE(error.data.value()["requiredCapabilities"]["extensions"][std::string(mcp::util::kTasksExtensionId)] == JsonValue::object());
  REQUIRE(runs->load() == 0);
  REQUIRE(store->createdTaskIds().empty());
}

TEST_CASE("TSK-04: a declaring request to a task-only tool is not refused", "[ext][ext_tasks][TSK-N-040]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "task_only", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));

  const mcp::jsonrpc::Response response = tsk_test::callTool(*server, 1, "task_only");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  REQUIRE(store->awaitTerminal(taskIdOf(response)).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-06: the handler decides per request whether to answer with a task", "[ext][ext_tasks][TSK-P-060]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "compute",
                         [](const ToolCallContext &call) -> CallToolResult
                         {
                           const bool slow = call.arguments.contains("slow") && call.arguments["slow"].as<bool>();
                           if (slow && call.taskCreationAllowed)
                           {
                             return CallToolResult::runAsTask([](ToolTaskContext &) -> CallToolResult { return CallToolResult::text("slow done"); });
                           }
                           return CallToolResult::text("fast done");
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "compute", JsonValue::parse(R"({"slow":true})")));
  const JsonValue fast = tsk_test::successResult(tsk_test::callTool(*server, 2, "compute", JsonValue::parse(R"({"slow":false})")));
  REQUIRE(fast["resultType"].as<std::string>() == "complete");
  REQUIRE(firstText(fast) == "fast done");

  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "slow done");
  REQUIRE(store->createdTaskIds().size() == 1);
}

TEST_CASE("TSK-06: a handler's task request runs inline when the request may not create a task", "[ext][ext_tasks][TSK-N-060]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto observed = std::make_shared<std::vector<std::string>>();
  tsk_test::registerTool(*server,
                         "compute",
                         [observed](const ToolCallContext &call) -> CallToolResult
                         {
                           observed->push_back(call.taskCreationAllowed ? "allowed" : "not allowed");
                           return CallToolResult::runAsTask(
                             [observed](ToolTaskContext &task) -> CallToolResult
                             {
                               observed->push_back(task.taskId().empty() ? "inline" : "task");
                               return CallToolResult::text("computed");
                             });
                         });

  const JsonValue result = tsk_test::successResult(tsk_test::callTool(*server, 1, "compute", JsonValue::object(), /*declareTasks=*/false));
  REQUIRE(firstText(result) == "computed");
  REQUIRE(*observed == std::vector<std::string> {"not allowed", "inline"});
  REQUIRE(store->createdTaskIds().empty());
}

// ---------------------------------------------------------------------------
// TSK-07, TSK-08, TSK-09 task shapes
// ---------------------------------------------------------------------------

TEST_CASE("TSK-07: CreateTaskResult carries the task fields with ttlMs and pollIntervalMs", "[ext][ext_tasks][TSK-P-070]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.ttlMs = 60000;
  options.pollIntervalMs = 250;
  options.statusMessage = std::string("Queued");
  tsk_test::registerTool(*server, "timed", gatedTaskTool(gate, options));
  tsk_test::registerTool(*server, "untimed", gatedTaskTool(gate));

  const JsonValue created = tsk_test::successResult(tsk_test::callTool(*server, 1, "timed"));
  REQUIRE(tasksValidator().validateInstance(created, "CreateTaskResult").valid);
  REQUIRE(created["status"].as<std::string>() == "working");
  REQUIRE(created["statusMessage"].as<std::string>() == "Queued");
  REQUIRE(created["createdAt"].is_string());
  REQUIRE(created["lastUpdatedAt"].is_string());
  REQUIRE(created["ttlMs"].as<std::int64_t>() == 60000);
  REQUIRE(created["pollIntervalMs"].as<std::int64_t>() == 250);

  const JsonValue unlimited = tsk_test::successResult(tsk_test::callTool(*server, 2, "untimed"));
  REQUIRE(unlimited["ttlMs"].is_null());
  REQUIRE(unlimited["pollIntervalMs"].as<std::int64_t>() == mcp::util::kDefaultTaskPollIntervalMs);

  gate->open();
  REQUIRE(store->awaitTerminal(created["taskId"].as<std::string>()).task.status == TaskStatus::kCompleted);
  REQUIRE(store->awaitTerminal(unlimited["taskId"].as<std::string>()).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-07: a task state without ttlMs or without its status payload is rejected", "[ext][ext_tasks][TSK-N-070]")
{
  const std::string base = R"("taskId":"t","createdAt":"2026-07-28T10:00:00Z","lastUpdatedAt":"2026-07-28T10:00:01Z")";
  const JsonValue noTtl = JsonValue::parse("{" + base + R"(,"status":"working"})");
  const JsonValue completedWithoutResult = JsonValue::parse("{" + base + R"(,"status":"completed","ttlMs":null})");
  const JsonValue failedWithoutError = JsonValue::parse("{" + base + R"(,"status":"failed","ttlMs":null})");
  const JsonValue inputWithoutRequests = JsonValue::parse("{" + base + R"(,"status":"input_required","ttlMs":null})");

  for (const JsonValue &invalid : {noTtl, completedWithoutResult, failedWithoutError, inputWithoutRequests})
  {
    REQUIRE_FALSE(mcp::util::parseDetailedTask(invalid).has_value());
    JsonValue asResult = invalid;
    asResult["resultType"] = "complete";
    REQUIRE_FALSE(tasksValidator().validateInstance(asResult, "GetTaskResult").valid);
  }

  REQUIRE(mcp::util::parseDetailedTask(JsonValue::parse("{" + base + R"(,"status":"working","ttlMs":null})")).has_value());
}

TEST_CASE("TSK-08: the task exists before CreateTaskResult is returned", "[ext][ext_tasks][TSK-P-080]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  const JsonValue created = tsk_test::successResult(tsk_test::callTool(*server, 1, "slow"));
  REQUIRE_FALSE(created.contains("task"));
  const std::string taskId = created["taskId"].as<std::string>();

  // The work is still blocked: the task resolves immediately anyway.
  const JsonValue polled = getTask(*server, taskId);
  REQUIRE(polled["taskId"].as<std::string>() == taskId);
  REQUIRE(polled["status"].as<std::string>() == "working");

  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-08: resultType task appears only on CreateTaskResult", "[ext][ext_tasks][TSK-N-080]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));
  tsk_test::registerTool(*server, "fast", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("fast"); });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow"));
  REQUIRE(getTask(*server, taskId)["resultType"].as<std::string>() == "complete");
  REQUIRE(tsk_test::successResult(tsk_test::callTool(*server, 2, "fast"))["resultType"].as<std::string>() == "complete");
  REQUIRE(tsk_test::successResult(updateTask(*server, taskId, JsonValue::object()))["resultType"].as<std::string>() == "complete");
  REQUIRE(tsk_test::successResult(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId))["resultType"].as<std::string>() == "complete");
  gate->open();
}

TEST_CASE("TSK-09: tasks/get returns the status variant with every outstanding input request", "[ext][ext_tasks][TSK-P-090]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(
    *server,
    "two_questions",
    [](const ToolCallContext &) -> CallToolResult
    {
      return CallToolResult::runAsTask(
        [](ToolTaskContext &task) -> CallToolResult
        {
          mcp::mrtr::InputRequests requests;
          requests.emplace("first", tsk_test::nameElicitation());
          requests.emplace("second", tsk_test::nameElicitation());
          const auto answers = task.requestInput(std::move(requests));
          if (!answers.has_value())
          {
            return CallToolResult::errorText("no answers");
          }
          return CallToolResult::text(answers->at("first")["content"]["name"].as<std::string>() + "+" + answers->at("second")["content"]["name"].as<std::string>());
        });
    });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "two_questions", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  const JsonValue waiting = getTask(*server, taskId);
  REQUIRE(tasksValidator().validateInstance(waiting, "GetTaskResult").valid);
  REQUIRE(waiting["status"].as<std::string>() == "input_required");
  REQUIRE(waiting["inputRequests"].contains("first"));
  REQUIRE(waiting["inputRequests"].contains("second"));
  REQUIRE(waiting["inputRequests"]["first"]["method"].as<std::string>() == "elicitation/create");

  JsonValue answers = JsonValue::object();
  answers["first"] = tsk_test::acceptedName("Ada");
  answers["second"] = tsk_test::acceptedName("Luca");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answers)));

  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  const JsonValue completed = getTask(*server, taskId);
  REQUIRE(completed["status"].as<std::string>() == "completed");
  REQUIRE(firstText(completed["result"]) == "Ada+Luca");
  REQUIRE_FALSE(completed.contains("inputRequests"));
}

TEST_CASE("TSK-09: a working task carries no status payload and an unknown task is refused", "[ext][ext_tasks][TSK-N-090]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow"));
  const JsonValue working = getTask(*server, taskId);
  REQUIRE_FALSE(working.contains("result"));
  REQUIRE_FALSE(working.contains("error"));
  REQUIRE_FALSE(working.contains("inputRequests"));

  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 2, "tasks/get", "no-such-task")).code == kInvalidParams);
  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

// ---------------------------------------------------------------------------
// TSK-10 TTL
// ---------------------------------------------------------------------------

TEST_CASE("TSK-10: a tool task honours its TTL and is gone after it elapsed", "[ext][ext_tasks][TSK-P-100]")
{
  const auto clock = std::make_shared<FakeClock>();
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.clock = [clock]() -> std::chrono::system_clock::time_point { return clock->now(); };
  const auto store = std::make_shared<ObservedTaskStore>(storeOptions);
  const auto server = tsk_test::makeServer(store, true, [](mcp::server::ServerConfiguration &configuration) -> void { configuration.defaultTaskTtl = 3000; });
  const auto gate = std::make_shared<tsk_test::Gate>();
  mcp::server::ToolTaskOptions options;
  options.ttlMs = 5000;
  tsk_test::registerTool(*server, "short_lived", gatedTaskTool(gate, options));
  tsk_test::registerTool(*server, "policy_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "short_lived"));
  REQUIRE(getTask(*server, taskId)["ttlMs"].as<std::int64_t>() == 5000);

  // Tools that set no TTL get ServerConfiguration::defaultTaskTtl.
  const JsonValue policyTask = tsk_test::successResult(tsk_test::callTool(*server, 2, "policy_task"));
  REQUIRE(policyTask["ttlMs"].as<std::int64_t>() == 3000);

  clock->offsetMs.store(6000);
  const mcp::JsonRpcError expired = tsk_test::errorOf(tsk_test::taskRequest(*server, 3, "tasks/get", taskId));
  REQUIRE(expired.code == kInvalidParams);
  gate->open();
}

TEST_CASE("TSK-10: a task without TTL is kept", "[ext][ext_tasks][TSK-N-100]")
{
  const auto clock = std::make_shared<FakeClock>();
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.clock = [clock]() -> std::chrono::system_clock::time_point { return clock->now(); };
  const auto store = std::make_shared<ObservedTaskStore>(storeOptions);
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "unlimited", gatedTaskTool(gate));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "unlimited"));
  clock->offsetMs.store(std::int64_t {10} * 24 * 60 * 60 * 1000);
  const JsonValue polled = getTask(*server, taskId);
  REQUIRE(polled["ttlMs"].is_null());
  REQUIRE(polled["status"].as<std::string>() == "working");
  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

// ---------------------------------------------------------------------------
// TSK-11 failed vs completed
// ---------------------------------------------------------------------------

TEST_CASE("TSK-11: a JSON-RPC error fails the task with error and statusMessage", "[ext][ext_tasks][TSK-P-110]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "protocol_error_job",
                         [](const ToolCallContext &call) -> CallToolResult
                         {
                           const bool withMessage = call.arguments.contains("withMessage");
                           return CallToolResult::runAsTask(
                             [withMessage](ToolTaskContext &) -> CallToolResult
                             {
                               mcp::JsonRpcError error;
                               error.code = -32603;
                               error.message = "API rate limit exceeded";
                               throw mcp::server::ToolCallError(error, withMessage ? std::optional<std::string>("Tool execution failed: API rate limit exceeded") : std::nullopt);
                             });
                         });

  const std::string explicitId = taskIdOf(tsk_test::callTool(*server, 1, "protocol_error_job", JsonValue::parse(R"({"withMessage":true})")));
  const std::string defaultId = taskIdOf(tsk_test::callTool(*server, 2, "protocol_error_job"));
  REQUIRE(store->awaitTerminal(explicitId).task.status == TaskStatus::kFailed);
  REQUIRE(store->awaitTerminal(defaultId).task.status == TaskStatus::kFailed);

  const JsonValue failed = getTask(*server, explicitId);
  REQUIRE(tasksValidator().validateInstance(failed, "GetTaskResult").valid);
  REQUIRE(failed["status"].as<std::string>() == "failed");
  REQUIRE(failed["error"]["code"].as<std::int32_t>() == -32603);
  REQUIRE(failed["error"]["message"].as<std::string>() == "API rate limit exceeded");
  REQUIRE(failed["statusMessage"].as<std::string>() == "Tool execution failed: API rate limit exceeded");
  REQUIRE_FALSE(failed.contains("result"));
  REQUIRE(getTask(*server, defaultId)["statusMessage"].as<std::string>() == "API rate limit exceeded");
}

TEST_CASE("TSK-11: tool errors complete the task instead of failing it", "[ext][ext_tasks][TSK-N-110]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "failing_job",
                         [](const ToolCallContext &call) -> CallToolResult
                         {
                           const bool throws = call.arguments.contains("throw");
                           return CallToolResult::runAsTask(
                             [throws](ToolTaskContext &) -> CallToolResult
                             {
                               if (throws)
                               {
                                 throw std::runtime_error("disk full");
                               }
                               return CallToolResult::errorText("invalid input");
                             });
                         });

  const std::string toolErrorId = taskIdOf(tsk_test::callTool(*server, 1, "failing_job"));
  const std::string thrownId = taskIdOf(tsk_test::callTool(*server, 2, "failing_job", JsonValue::parse(R"({"throw":true})")));
  REQUIRE(store->awaitTerminal(toolErrorId).task.status == TaskStatus::kCompleted);
  REQUIRE(store->awaitTerminal(thrownId).task.status == TaskStatus::kCompleted);

  const JsonValue toolError = getTask(*server, toolErrorId);
  REQUIRE(toolError["status"].as<std::string>() == "completed");
  REQUIRE(toolError["result"]["isError"].as<bool>());
  REQUIRE_FALSE(toolError.contains("error"));
  REQUIRE(firstText(getTask(*server, thrownId)["result"]) == "Tool execution failed: disk full");
}

// ---------------------------------------------------------------------------
// TSK-12, TSK-13, TSK-14, TSK-15 in-task input
// ---------------------------------------------------------------------------

namespace
{

/// Tool whose work asks for a name and greets.
auto greetTool() -> mcp::server::ToolHandler
{
  return [](const ToolCallContext &) -> CallToolResult
  {
    return CallToolResult::runAsTask(
      [](ToolTaskContext &task) -> CallToolResult
      {
        mcp::mrtr::InputRequests requests;
        requests.emplace("name", tsk_test::nameElicitation());
        const auto answers = task.requestInput(std::move(requests), std::string("Waiting for a name"));
        if (!answers.has_value())
        {
          return CallToolResult::text("no input");
        }
        return CallToolResult::text("Hello, " + answers->at("name")["content"]["name"].as<std::string>() + "!");
      });
  };
}

/// Static-policy handler: asks for @p firstKey in its first multi round-trip
/// round and for @p secondKey in its second, carrying the first answer in
/// requestState, then greets both names.
auto sameKeyTwiceTool(std::string firstKey, std::string secondKey) -> mcp::server::ToolHandler
{
  return [firstKey, secondKey](const ToolCallContext &call) -> CallToolResult
  {
    const auto askFor = [](const std::string &key, std::string state) -> CallToolResult
    {
      CallToolResult result;
      mcp::mrtr::InputRequiredResult required;
      required.inputRequests = mcp::mrtr::InputRequests {};
      required.inputRequests->emplace(key, tsk_test::nameElicitation());
      required.requestState = std::move(state);
      result.inputRequired = std::move(required);
      return result;
    };

    const std::string secondRound = "round-2:";
    if (!call.inputResponses.has_value())
    {
      return askFor(firstKey, "round-1");
    }
    if (call.requestState == std::optional<std::string>("round-1"))
    {
      return askFor(secondKey, secondRound + call.inputResponses->at(firstKey)["content"]["name"].as<std::string>());
    }
    return CallToolResult::text(call.requestState.value().substr(secondRound.size()) + " " + call.inputResponses->at(secondKey)["content"]["name"].as<std::string>());
  };
}

}  // namespace

TEST_CASE("TSK-12: task work asks the client for input and receives the answer", "[ext][ext_tasks][TSK-P-120]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));
  REQUIRE(getTask(*server, taskId)["statusMessage"].as<std::string>() == "Waiting for a name");

  JsonValue answers = JsonValue::object();
  answers["name"] = tsk_test::acceptedName("Luca");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answers)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "Hello, Luca!");
}

TEST_CASE("TSK-12: an inline context sends no input request", "[ext][ext_tasks][TSK-N-120]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  const JsonValue result =
    tsk_test::successResult(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), /*declareTasks=*/false, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(firstText(result) == "no input");
  REQUIRE(store->surfacedInputRequests().empty());
  REQUIRE(store->createdTaskIds().empty());
}

TEST_CASE("TSK-13: every input round uses keys new to the task", "[ext][ext_tasks][TSK-P-130]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "two_rounds",
                         [](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [](ToolTaskContext &task) -> CallToolResult
                             {
                               mcp::mrtr::InputRequests first;
                               first.emplace("first-name", tsk_test::nameElicitation());
                               const auto firstAnswer = task.requestInput(std::move(first));
                               mcp::mrtr::InputRequests second;
                               second.emplace("last-name", tsk_test::nameElicitation());
                               const auto secondAnswer = task.requestInput(std::move(second));
                               if (!firstAnswer.has_value() || !secondAnswer.has_value())
                               {
                                 return CallToolResult::errorText("missing");
                               }
                               return CallToolResult::text(firstAnswer->at("first-name")["content"]["name"].as<std::string>() + " "
                                                           + secondAnswer->at("last-name")["content"]["name"].as<std::string>());
                             });
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "two_rounds", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));
  JsonValue firstAnswer = JsonValue::object();
  firstAnswer["first-name"] = tsk_test::acceptedName("Ada");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, firstAnswer)));

  REQUIRE(store->waitForSurfaced(2));
  JsonValue secondAnswer = JsonValue::object();
  secondAnswer["last-name"] = tsk_test::acceptedName("Lovelace");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, secondAnswer)));

  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "Ada Lovelace");
  const std::vector<JsonValue> surfaced = store->surfacedInputRequests();
  REQUIRE(surfaced.size() == 2);
  REQUIRE(surfaced[0].contains("first-name"));
  REQUIRE(surfaced[1].contains("last-name"));

  // Keys the SDK issues itself: a static task tool whose handler asks for
  // the same key in two multi round-trip rounds. Every round's keys must be
  // new to the task (a reused key fails the task with -32602), and the
  // handler still sees its own key.
  const auto staticStore = std::make_shared<ObservedTaskStore>();
  const auto staticServer = tsk_test::makeServer(staticStore);
  tsk_test::registerTool(*staticServer, "same_key_twice", sameKeyTwiceTool("name", "name"), std::string("required"));
  const std::string staticTaskId = taskIdOf(tsk_test::callTool(*staticServer, 2, "same_key_twice", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(staticStore->waitForSurfaced(1));
  const std::string firstKey = staticStore->surfacedInputRequests()[0].object_range().begin()->key();
  JsonValue firstStaticAnswer = JsonValue::object();
  firstStaticAnswer[firstKey] = tsk_test::acceptedName("Ada");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*staticServer, staticTaskId, firstStaticAnswer)));

  REQUIRE(staticStore->waitForSurfaced(2));
  const std::string secondKey = staticStore->surfacedInputRequests()[1].object_range().begin()->key();
  REQUIRE(firstKey == "name");
  REQUIRE(secondKey != firstKey);
  JsonValue secondStaticAnswer = JsonValue::object();
  secondStaticAnswer[secondKey] = tsk_test::acceptedName("Lovelace");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*staticServer, staticTaskId, secondStaticAnswer)));
  REQUIRE(staticStore->awaitTerminal(staticTaskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*staticServer, staticTaskId)["result"]) == "Ada Lovelace");
}

TEST_CASE("TSK-13: reusing an input key in the same task is refused", "[ext][ext_tasks][TSK-N-130]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "reuses_key",
                         [](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [](ToolTaskContext &task) -> CallToolResult
                             {
                               mcp::mrtr::InputRequests first;
                               first.emplace("name", tsk_test::nameElicitation());
                               static_cast<void>(task.requestInput(std::move(first)));
                               mcp::mrtr::InputRequests again;
                               again.emplace("name", tsk_test::nameElicitation());
                               static_cast<void>(task.requestInput(std::move(again)));
                               return CallToolResult::text("unreachable");
                             });
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "reuses_key", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));
  JsonValue answer = JsonValue::object();
  answer["name"] = tsk_test::acceptedName("Ada");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answer)));

  const mcp::util::TaskTerminalResult terminal = store->awaitTerminal(taskId);
  REQUIRE(terminal.task.status == TaskStatus::kFailed);
  REQUIRE(terminal.errorPayload.value().code == kInvalidParams);
  REQUIRE(store->surfacedInputRequests().size() == 1);
}

TEST_CASE("TSK-14: input kinds the client declared are sent", "[ext][ext_tasks][TSK-P-140]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());
  tsk_test::registerTool(*server,
                         "mrtr_greet",
                         [](const ToolCallContext &) -> CallToolResult
                         {
                           CallToolResult result;
                           mcp::mrtr::InputRequiredResult required;
                           required.inputRequests = mcp::mrtr::InputRequests {};
                           required.inputRequests->emplace("name", tsk_test::nameElicitation());
                           result.inputRequired = std::move(required);
                           return result;
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));
  REQUIRE(store->surfacedInputRequests().size() == 1);

  const JsonValue mrtr = tsk_test::successResult(tsk_test::callTool(*server, 2, "mrtr_greet", JsonValue::object(), false, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(mrtr["resultType"].as<std::string>() == "input_required");
  REQUIRE(mrtr["inputRequests"].contains("name"));

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCancelled);
}

TEST_CASE("TSK-14: undeclared input kinds are never sent and the error names a ClientCapabilities object", "[ext][ext_tasks][TSK-N-140]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const JsonValue samplingRequest =
    JsonValue::parse(R"({"method":"sampling/createMessage","params":{"messages":[{"role":"user","content":{"type":"text","text":"hi"}}],"maxTokens":10}})");
  const auto supported = std::make_shared<std::atomic<bool>>(true);
  tsk_test::registerTool(*server,
                         "needs_sampling",
                         [samplingRequest, supported](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [samplingRequest, supported](ToolTaskContext &task) -> CallToolResult
                             {
                               supported->store(task.supportsInputRequest(samplingRequest));
                               mcp::mrtr::InputRequests requests;
                               requests.emplace("draft", samplingRequest);
                               static_cast<void>(task.requestInput(std::move(requests)));
                               return CallToolResult::text("unreachable");
                             });
                         });
  tsk_test::registerTool(*server,
                         "mrtr_sampling",
                         [samplingRequest](const ToolCallContext &) -> CallToolResult
                         {
                           CallToolResult result;
                           mcp::mrtr::InputRequiredResult required;
                           required.inputRequests = mcp::mrtr::InputRequests {};
                           required.inputRequests->emplace("draft", samplingRequest);
                           result.inputRequired = std::move(required);
                           return result;
                         });

  // Elicitation is declared, sampling is not.
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "needs_sampling", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  const mcp::util::TaskTerminalResult terminal = store->awaitTerminal(taskId);
  REQUIRE(terminal.task.status == TaskStatus::kFailed);
  REQUIRE(terminal.errorPayload.value().code == kMissingCapability);
  REQUIRE(terminal.errorPayload->data.value()["requiredCapabilities"]["sampling"] == JsonValue::object());
  REQUIRE_FALSE(supported->load());
  REQUIRE(store->surfacedInputRequests().empty());

  // The multi round-trip path reports the same ClientCapabilities object.
  const mcp::JsonRpcError mrtrError =
    tsk_test::errorOf(tsk_test::callTool(*server, 2, "mrtr_sampling", JsonValue::object(), false, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(mrtrError.code == kMissingCapability);
  REQUIRE(mrtrError.data.value()["requiredCapabilities"].is_object());
  REQUIRE(mrtrError.data.value()["requiredCapabilities"]["sampling"] == JsonValue::object());
}

TEST_CASE("TSK-15: tasks/update acknowledges and accepts a partial answer", "[ext][ext_tasks][TSK-P-150]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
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

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "two_questions", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  JsonValue partial = JsonValue::object();
  partial["a"] = tsk_test::acceptedName("Ada");
  const JsonValue ack = tsk_test::successResult(updateTask(*server, taskId, partial));
  REQUIRE(ack["resultType"].as<std::string>() == "complete");
  REQUIRE(tasksValidator().validateInstance(ack, "UpdateTaskResult").valid);

  const JsonValue stillWaiting = getTask(*server, taskId);
  REQUIRE(stillWaiting["status"].as<std::string>() == "input_required");
  REQUIRE_FALSE(stillWaiting["inputRequests"].contains("a"));
  REQUIRE(stillWaiting["inputRequests"].contains("b"));

  JsonValue rest = JsonValue::object();
  rest["b"] = tsk_test::acceptedName("Bob");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, rest)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "2");
}

TEST_CASE("TSK-15: stale or unknown keys are ignored and an unknown task is refused", "[ext][ext_tasks][TSK-N-150]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  JsonValue ghost = JsonValue::object();
  ghost["ghost"] = tsk_test::acceptedName("Nobody");
  REQUIRE(tsk_test::successResult(updateTask(*server, taskId, ghost))["resultType"].as<std::string>() == "complete");
  const JsonValue unchanged = getTask(*server, taskId);
  REQUIRE(unchanged["status"].as<std::string>() == "input_required");
  REQUIRE(unchanged["inputRequests"].contains("name"));

  REQUIRE(tsk_test::errorOf(updateTask(*server, "no-such-task", ghost)).code == kInvalidParams);

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCancelled);
}

// ---------------------------------------------------------------------------
// TSK-16, TSK-17 cancellation
// ---------------------------------------------------------------------------

TEST_CASE("TSK-16: tasks/cancel acknowledges, signals the work and is idempotent", "[ext][ext_tasks][TSK-P-160]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto started = std::make_shared<tsk_test::Gate>();
  const auto observedCancel = std::make_shared<std::promise<bool>>();
  tsk_test::registerTool(*server,
                         "slow_compute",
                         [started, observedCancel](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [started, observedCancel](ToolTaskContext &task) -> CallToolResult
                             {
                               started->open();
                               observedCancel->set_value(task.waitForCancellation(tsk_test::kBoundedWait) && task.isCancelled());
                               return CallToolResult::text("stopped");
                             });
                         });
  tsk_test::registerTool(*server, "fast_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow_compute"));
  REQUIRE(started->wait());
  const JsonValue ack = tsk_test::successResult(tsk_test::taskRequest(*server, 2, "tasks/cancel", taskId));
  REQUIRE(ack["resultType"].as<std::string>() == "complete");
  REQUIRE(tasksValidator().validateInstance(ack, "CancelTaskResult").valid);

  std::future<bool> signal = observedCancel->get_future();
  REQUIRE(signal.wait_for(tsk_test::kBoundedWait) == std::future_status::ready);
  REQUIRE(signal.get());
  REQUIRE(getTask(*server, taskId)["status"].as<std::string>() == "cancelled");

  // Cancelling a terminal task is acknowledged again (cancelled or completed).
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId)));
  const std::string finishedId = taskIdOf(tsk_test::callTool(*server, 4, "fast_task"));
  REQUIRE(store->awaitTerminal(finishedId).task.status == TaskStatus::kCompleted);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 5, "tasks/cancel", finishedId)));
  REQUIRE(getTask(*server, finishedId)["status"].as<std::string>() == "completed");
}

TEST_CASE("TSK-16: cancel of an unknown or foreign task is refused and legacy keeps -32602", "[ext][ext_tasks][TSK-N-160]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 1, "tasks/cancel", "no-such-task")).code == kInvalidParams);

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 2, "slow", JsonValue::object(), true, std::string("alice")));
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId, std::string("mallory"))).code == kInvalidParams);
  REQUIRE(getTask(*server, taskId, std::string("alice"))["status"].as<std::string>() == "working");
  gate->open();
  REQUIRE(store->awaitTerminal(taskId, std::string("alice")).task.status == TaskStatus::kCompleted);

  // 2025-11-25: cancelling a terminal task stays an error.
  mcp::util::TaskReceiver receiver(std::make_shared<mcp::util::InMemoryTaskStore>());
  mcp::util::TaskAugmentationRequest augmentation;
  augmentation.requested = true;
  const std::string legacyId = receiver.createTask({}, augmentation).task.taskId;
  REQUIRE(receiver.cancelTask({}, legacyId).error == mcp::util::TaskStoreError::kNone);
  mcp::jsonrpc::Request legacyCancel;
  legacyCancel.id = std::int64_t {9};
  legacyCancel.method = "tasks/cancel";
  legacyCancel.params = JsonValue::object();
  (*legacyCancel.params)["taskId"] = legacyId;
  REQUIRE(tsk_test::errorOf(receiver.handleTasksCancelRequest({}, legacyCancel)).code == kInvalidParams);
}

TEST_CASE("TSK-17: notifications/cancelled never cancels a task", "[ext][ext_tasks][TSK-N-170]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 41, "slow"));
  mcp::jsonrpc::Notification cancelled;
  cancelled.method = "notifications/cancelled";
  cancelled.params = JsonValue::object();
  (*cancelled.params)["requestId"] = 41;
  server->handleNotification({}, cancelled);

  REQUIRE(getTask(*server, taskId)["status"].as<std::string>() == "working");
  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-17: tasks/cancel is what cancels a task: the work observes the signal", "[ext][ext_tasks][TSK-P-170]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server,
                         "cancellable",
                         [](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask([](ToolTaskContext &task) -> CallToolResult
                                                            { return CallToolResult::text(task.waitForCancellation(tsk_test::kBoundedWait) ? "stopped" : "finished"); });
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 42, "cancellable"));
  mcp::jsonrpc::Notification cancelled;
  cancelled.method = "notifications/cancelled";
  cancelled.params = JsonValue::object();
  (*cancelled.params)["requestId"] = 42;
  server->handleNotification({}, cancelled);
  REQUIRE(getTask(*server, taskId)["status"].as<std::string>() == "working");

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 43, "tasks/cancel", taskId)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCancelled);
  REQUIRE(getTask(*server, taskId)["status"].as<std::string>() == "cancelled");
}

// ---------------------------------------------------------------------------
// TSK-18, TSK-19, TSK-20 task subscriptions (in-process stream)
// ---------------------------------------------------------------------------

TEST_CASE("TSK-18: the acknowledgment lists the caller's tasks and notifications/tasks follow every change", "[ext][ext_tasks][TSK-P-181]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow", JsonValue::object(), true, std::string("alice")));
  const auto sink = std::make_shared<RecordingSink>();
  const auto opened = openTaskSubscription(*server, 50, {taskId}, std::string("alice"), sink);
  REQUIRE_FALSE(opened.first.has_value());
  REQUIRE(acknowledgedTaskIds(opened.second) == std::vector<std::string> {taskId});

  gate->open();
  REQUIRE(store->awaitTerminal(taskId, std::string("alice")).task.status == TaskStatus::kCompleted);
  REQUIRE(sink->waitForTaskStatus("completed"));
  REQUIRE(sink->taskStatuses() == std::vector<std::string> {"completed"});
}

TEST_CASE("TSK-18: tasks of another caller or unknown ids are left out of the acknowledgment", "[ext][ext_tasks][TSK-N-181]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow", JsonValue::object(), true, std::string("alice")));
  const auto sink = std::make_shared<RecordingSink>();
  const auto opened = openTaskSubscription(*server, 51, {taskId, "no-such-task"}, std::string("mallory"), sink);
  REQUIRE_FALSE(opened.first.has_value());
  REQUIRE(acknowledgedTaskIds(opened.second).empty());

  // The owner's subscription observes the change; the same fan-out skips
  // the other caller's stream.
  const auto ownerSink = std::make_shared<RecordingSink>();
  REQUIRE_FALSE(openTaskSubscription(*server, 52, {taskId}, std::string("alice"), ownerSink).first.has_value());
  gate->open();
  REQUIRE(store->awaitTerminal(taskId, std::string("alice")).task.status == TaskStatus::kCompleted);
  REQUIRE(ownerSink->waitForTaskStatus("completed"));
  REQUIRE(sink->taskStatuses().empty());
}

TEST_CASE("TSK-19: a task subscription without the declaration is refused with -32021", "[ext][ext_tasks][TSK-N-190]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto sink = std::make_shared<RecordingSink>();
  const auto opened = openTaskSubscription(*server, 52, {"any"}, std::nullopt, sink, /*declareTasks=*/false);
  REQUIRE(opened.first.has_value());
  REQUIRE(tsk_test::errorOf(*opened.first).code == kMissingCapability);
  REQUIRE(opened.second.empty());
  REQUIRE(server->subscriptionRegistry()->activeCount() == 0);
}

TEST_CASE("TSK-20: no progress or log notifications reach a task stream", "[ext][ext_tasks][TSK-N-200]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(
    store,
    true,
    [](mcp::server::ServerConfiguration &configuration) -> void
    {
      configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
        mcp::lifecycle::session::LoggingCapability {}, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
      configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
    });
  const auto gate = std::make_shared<tsk_test::Gate>();
  const std::weak_ptr<mcp::server::Server> weakServer = server;
  tsk_test::registerTool(*server,
                         "chatty",
                         [gate, weakServer](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [gate, weakServer](ToolTaskContext &task) -> CallToolResult
                             {
                               gate->wait();
                               if (const auto owner = weakServer.lock())
                               {
                                 static_cast<void>(owner->emitLogMessage(task.requestContext(), mcp::server::LogLevel::kError, JsonValue("working hard")));
                               }
                               return CallToolResult::text("done");
                             });
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "chatty"));
  const auto sink = std::make_shared<RecordingSink>();
  REQUIRE_FALSE(openTaskSubscription(*server, 53, {taskId}, std::nullopt, sink).first.has_value());
  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(sink->waitForTaskStatus("completed"));

  // The log message was emitted before completion: had it reached the
  // stream, it would precede the completed notification.
  REQUIRE(sink->methods() == std::vector<std::string> {"notifications/tasks"});
  REQUIRE(sink->taskStatuses() == std::vector<std::string> {"completed"});
}

TEST_CASE("TSK-20: a task stream carries notifications/tasks for each status change", "[ext][ext_tasks][TSK-P-200]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server,
                         "greet_later",
                         [gate](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [gate](ToolTaskContext &task) -> CallToolResult
                             {
                               gate->wait();
                               mcp::mrtr::InputRequests requests;
                               requests.emplace("name", tsk_test::nameElicitation());
                               return CallToolResult::text(task.requestInput(std::move(requests)).has_value() ? "answered" : "no input");
                             });
                         });

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet_later", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  const auto sink = std::make_shared<RecordingSink>();
  REQUIRE_FALSE(openTaskSubscription(*server, 54, {taskId}, std::nullopt, sink).first.has_value());
  gate->open();
  REQUIRE(sink->waitForTaskStatus("input_required"));
  JsonValue answers = JsonValue::object();
  answers["name"] = tsk_test::acceptedName("Ada");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answers)));
  REQUIRE(sink->waitForTaskStatus("completed"));

  const std::vector<std::string> statuses = sink->taskStatuses();
  REQUIRE(statuses.front() == "input_required");
  REQUIRE(std::find(statuses.begin(), statuses.end(), "working") != statuses.end());
  REQUIRE(statuses.back() == "completed");
  for (const std::string &method : sink->methods())
  {
    REQUIRE(method == "notifications/tasks");
  }
}

// ---------------------------------------------------------------------------
// TSK-22, TSK-23, TSK-25, TSK-27
// ---------------------------------------------------------------------------

TEST_CASE("TSK-22: tasks/result and tasks/list do not exist for 2026-07-28 peers", "[ext][ext_tasks][TSK-N-220]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  for (const std::string method : {"tasks/result", "tasks/list"})
  {
    REQUIRE(tsk_test::errorOf(server->handleRequest({}, tsk_test::modernRequest(1, method, JsonValue::object())).get()).code
            == static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound));
  }
}

TEST_CASE("TSK-22: legacy (2025-11-25) sessions keep tasks/list and tasks/result", "[ext][ext_tasks][TSK-P-220]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store,
                                           true,
                                           [](mcp::server::ServerConfiguration &configuration) -> void
                                           {
                                             mcp::lifecycle::session::TasksCapability tasks;
                                             tasks.list = true;
                                             tasks.cancel = true;
                                             configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
                                               std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, tasks, std::nullopt);
                                             configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
                                           });

  mcp::jsonrpc::Request initialize;
  initialize.id = std::int64_t {2};
  initialize.method = "initialize";
  initialize.params = JsonValue::parse(R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"legacy","version":"1.0.0"}})");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest({}, initialize).get()));
  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification({}, initialized);

  mcp::jsonrpc::Request list;
  list.id = std::int64_t {3};
  list.method = "tasks/list";
  list.params = JsonValue::object();
  REQUIRE(tsk_test::successResult(server->handleRequest({}, list).get())["tasks"].is_array());

  // tasks/result exists for the legacy session: an unknown task is -32602,
  // not -32601.
  mcp::jsonrpc::Request result;
  result.id = std::int64_t {4};
  result.method = "tasks/result";
  result.params = JsonValue::parse(R"({"taskId":"no-such-task"})");
  REQUIRE(tsk_test::errorOf(server->handleRequest({}, result).get()).code == kInvalidParams);
}

TEST_CASE("TSK-23: task ids are long random identifiers bound to the creating caller", "[ext][ext_tasks][TSK-P-230]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "quick", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));

  std::set<std::string> ids;
  for (std::int64_t id = 1; id <= 16; ++id)
  {
    const std::string taskId = taskIdOf(tsk_test::callTool(*server, id, "quick", JsonValue::object(), true, std::string("alice")));
    REQUIRE(taskId.size() == 48);
    REQUIRE(taskId.find_first_not_of("0123456789abcdef") == std::string::npos);
    ids.insert(taskId);
    REQUIRE(store->awaitTerminal(taskId, std::string("alice")).task.status == TaskStatus::kCompleted);
    REQUIRE(getTask(*server, taskId, std::string("alice"))["status"].as<std::string>() == "completed");
  }
  REQUIRE(ids.size() == 16);
}

TEST_CASE("TSK-23: another caller cannot read, update or cancel the task", "[ext][ext_tasks][TSK-N-230]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::string("alice"), tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  JsonValue answer = JsonValue::object();
  answer["name"] = tsk_test::acceptedName("Mallory");
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 2, "tasks/get", taskId, std::string("mallory"))).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(updateTask(*server, taskId, answer, std::string("mallory"))).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId, std::string("mallory"))).code == kInvalidParams);

  const JsonValue untouched = getTask(*server, taskId, std::string("alice"));
  REQUIRE(untouched["status"].as<std::string>() == "input_required");
  REQUIRE(untouched["inputRequests"].contains("name"));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 4, "tasks/cancel", taskId, std::string("alice"))));
  REQUIRE(store->awaitTerminal(taskId, std::string("alice")).task.status == TaskStatus::kCancelled);
}

namespace
{

/// Asks for a name over multi round-trip input, then runs as a task.
auto mrtrThenTaskTool(const std::shared_ptr<ObservedTaskStore> &store, const std::shared_ptr<std::size_t> &tasksBeforeTaskDecision) -> mcp::server::ToolHandler
{
  return [store, tasksBeforeTaskDecision](const ToolCallContext &call) -> CallToolResult
  {
    if (!call.inputResponses.has_value())
    {
      CallToolResult result;
      mcp::mrtr::InputRequiredResult required;
      required.inputRequests = mcp::mrtr::InputRequests {};
      required.inputRequests->emplace("name", tsk_test::nameElicitation());
      result.inputRequired = std::move(required);
      return result;
    }

    *tasksBeforeTaskDecision = store->createdTaskIds().size();
    const std::string name = call.inputResponses->at("name")["content"]["name"].as<std::string>();
    return CallToolResult::runAsTask([name](ToolTaskContext &) -> CallToolResult { return CallToolResult::text("Hello, " + name + "!"); });
  };
}

}  // namespace

TEST_CASE("TSK-25: multi round-trip input is resolved before the task is created", "[ext][ext_tasks][TSK-P-250]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto tasksBeforeDecision = std::make_shared<std::size_t>(99);
  tsk_test::registerTool(*server, "confirm_greet", mrtrThenTaskTool(store, tasksBeforeDecision));

  const JsonValue firstRound =
    tsk_test::successResult(tsk_test::callTool(*server, 1, "confirm_greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(firstRound["resultType"].as<std::string>() == "input_required");

  JsonValue retryParams = JsonValue::object();
  retryParams["name"] = "confirm_greet";
  retryParams["arguments"] = JsonValue::object();
  retryParams["inputResponses"] = JsonValue::object();
  retryParams["inputResponses"]["name"] = tsk_test::acceptedName("Luca");
  const mcp::jsonrpc::Response retried = server->handleRequest({}, tsk_test::modernRequest(2, "tools/call", retryParams, true, tsk_test::elicitationCapabilities())).get();
  const std::string taskId = taskIdOf(retried);
  REQUIRE(*tasksBeforeDecision == 0);
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "Hello, Luca!");
}

TEST_CASE("TSK-25: no task exists while the multi round-trip input is outstanding", "[ext][ext_tasks][TSK-N-250]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto tasksBeforeDecision = std::make_shared<std::size_t>(0);
  tsk_test::registerTool(*server, "confirm_greet", mrtrThenTaskTool(store, tasksBeforeDecision));

  const JsonValue firstRound =
    tsk_test::successResult(tsk_test::callTool(*server, 1, "confirm_greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(firstRound["resultType"].as<std::string>() == "input_required");
  REQUIRE_FALSE(firstRound.contains("taskId"));
  REQUIRE(store->createdTaskIds().empty());
}

TEST_CASE("TSK-27: tools/list for a 2026-07-28 peer matches that revision's Tool schema", "[ext][ext_tasks][TSK-P-270]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "policy_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("optional"));

  const JsonValue listed = tsk_test::successResult(server->handleRequest({}, tsk_test::modernRequest(1, "tools/list", JsonValue::object(), false)).get());
  REQUIRE(listed["tools"].size() == 1);
  REQUIRE(listed["tools"][0]["name"].as<std::string>() == "policy_task");
  const mcp::schema::Validator modern = mcp::schema::Validator::loadPinnedMcpSchemaForRevision(mcp::sdk::kProtocolVersion20260728);
  REQUIRE(modern.validateInstance(listed["tools"][0], "Tool").valid);
}

TEST_CASE("TSK-27: execution is omitted for 2026-07-28 peers and kept for legacy peers", "[ext][ext_tasks][TSK-N-270]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "policy_task", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("optional"));

  const JsonValue modern = tsk_test::successResult(server->handleRequest({}, tsk_test::modernRequest(1, "tools/list", JsonValue::object(), false)).get());
  REQUIRE_FALSE(modern["tools"][0].contains("execution"));

  // Legacy session: initialize, initialized, tools/list.
  mcp::jsonrpc::Request initialize;
  initialize.id = std::int64_t {2};
  initialize.method = "initialize";
  initialize.params = JsonValue::parse(R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"legacy","version":"1.0.0"}})");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest({}, initialize).get()));
  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification({}, initialized);

  mcp::jsonrpc::Request legacyList;
  legacyList.id = std::int64_t {3};
  legacyList.method = "tools/list";
  legacyList.params = JsonValue::object();
  const JsonValue legacy = tsk_test::successResult(server->handleRequest({}, legacyList).get());
  REQUIRE(legacy["tools"][0]["execution"]["taskSupport"].as<std::string>() == "optional");
}

// ---------------------------------------------------------------------------
// Review fixes
// ---------------------------------------------------------------------------

TEST_CASE("TSK-13: a handler key containing ':' never collides with an SDK round prefix", "[ext][ext_tasks][TSK-N-132]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  // Round one asks for "1:name"; round two for "name", which the SDK would
  // naively prefix to "1:name" again.
  tsk_test::registerTool(*server, "colon_keys", sameKeyTwiceTool("1:name", "name"), std::string("required"));
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "colon_keys", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));

  REQUIRE(store->waitForSurfaced(1));
  JsonValue first = JsonValue::object();
  first["1:name"] = tsk_test::acceptedName("Ada");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, first)));

  REQUIRE(store->waitForSurfaced(2));
  const std::string secondKey = store->surfacedInputRequests()[1].object_range().begin()->key();
  REQUIRE(secondKey != "1:name");
  JsonValue second = JsonValue::object();
  second[secondKey] = tsk_test::acceptedName("Lovelace");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, second)));

  const mcp::util::TaskTerminalResult terminal = store->awaitTerminal(taskId);
  REQUIRE(terminal.task.status == TaskStatus::kCompleted);
  REQUIRE_FALSE(terminal.errorPayload.has_value());
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "Ada Lovelace");
}

TEST_CASE("TSK-06: a static task tool refuses invalid arguments before any task exists", "[ext][ext_tasks][TSK-N-061]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto runs = std::make_shared<std::atomic<int>>(0);
  mcp::server::ToolDefinition definition;
  definition.name = "typed_job";
  definition.inputSchema = JsonValue::parse(R"({"type":"object","properties":{"count":{"type":"integer"}},"required":["count"]})");
  definition.execution = JsonValue::parse(R"({"taskSupport":"required"})");
  server->registerTool(definition,
                       [runs](const ToolCallContext &) -> CallToolResult
                       {
                         ++*runs;
                         return CallToolResult::text("counted");
                       });

  const JsonValue refused = tsk_test::successResult(tsk_test::callTool(*server, 1, "typed_job", JsonValue::parse(R"({"count":"many"})")));
  REQUIRE(refused["isError"].as<bool>());
  REQUIRE(firstText(refused).find("Tool input validation failed for 'typed_job'") != std::string::npos);
  REQUIRE_FALSE(refused.contains("taskId"));
  REQUIRE(store->createdTaskIds().empty());
  REQUIRE(runs->load() == 0);

  // Control: valid arguments become a task.
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 2, "typed_job", JsonValue::parse(R"({"count":3})")));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(runs->load() == 1);
}

TEST_CASE("F1-08: tasks treat a non-object or unknown-revision declaration as absent", "[ext][ext_framework][F1-N-082]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server, "slow", gatedTaskTool(gate));
  tsk_test::registerTool(*server, "task_only", [](const ToolCallContext &) -> CallToolResult { return CallToolResult::text("done"); }, std::string("required"));
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow"));

  std::int64_t id = 10;
  for (const JsonValue &declaration : {JsonValue(true), JsonValue::parse(R"({"revision":"9"})")})
  {
    JsonValue capabilities = JsonValue::object();
    capabilities["extensions"] = JsonValue::object();
    capabilities["extensions"][std::string(mcp::util::kTasksExtensionId)] = declaration;

    REQUIRE(tsk_test::errorOf(tsk_test::callTool(*server, ++id, "task_only", JsonValue::object(), false, std::nullopt, capabilities)).code == kMissingCapability);

    JsonValue getParams = JsonValue::object();
    getParams["taskId"] = taskId;
    REQUIRE(tsk_test::errorOf(server->handleRequest({}, tsk_test::modernRequest(++id, "tasks/get", getParams, false, capabilities)).get()).code == kMissingCapability);

    JsonValue listenParams = JsonValue::object();
    listenParams["notifications"] = JsonValue::object();
    listenParams["notifications"]["taskIds"] = JsonValue::array();
    listenParams["notifications"]["taskIds"].push_back(taskId);
    std::vector<mcp::jsonrpc::Message> ack;
    const std::optional<mcp::jsonrpc::Response> refused = server->openSubscriptionStream({},
                                                                                         tsk_test::modernRequest(++id, "subscriptions/listen", listenParams, false, capabilities),
                                                                                         std::make_shared<RecordingSink>(),
                                                                                         ack,
                                                                                         [](const std::optional<mcp::jsonrpc::Response> &) -> void {});
    REQUIRE(refused.has_value());
    REQUIRE(tsk_test::errorOf(*refused).code == kMissingCapability);
    REQUIRE(ack.empty());
  }

  REQUIRE(store->createdTaskIds().size() == 1);
  REQUIRE(server->subscriptionRegistry()->activeCount() == 0);
  gate->open();
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
}

TEST_CASE("TSK-18: a tasks/update that applies nothing notifies no subscriber", "[ext][ext_tasks][TSK-N-183]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  // The tool asks for input only after the subscription is open, so the
  // input_required notification is observed before the update under test.
  const auto gate = std::make_shared<tsk_test::Gate>();
  tsk_test::registerTool(*server,
                         "greet",
                         [gate](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [gate](ToolTaskContext &task) -> CallToolResult
                             {
                               gate->wait();
                               mcp::mrtr::InputRequests requests;
                               requests.emplace("name", tsk_test::nameElicitation());
                               const auto answers = task.requestInput(std::move(requests));
                               return CallToolResult::text(answers.has_value() ? "answered" : "no input");
                             });
                         });
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::string("alice"), tsk_test::elicitationCapabilities()));
  const auto sink = std::make_shared<RecordingSink>();
  REQUIRE_FALSE(openTaskSubscription(*server, 60, {taskId}, std::string("alice"), sink).first.has_value());
  gate->open();
  REQUIRE(sink->waitForTaskStatus("input_required"));
  const std::vector<std::string> beforeGhost = sink->taskStatuses();

  // Keys that are not outstanding change nothing, so nothing is pushed (the
  // fan-out of an update runs before its acknowledgment returns).
  JsonValue ghost = JsonValue::object();
  ghost["ghost"] = tsk_test::acceptedName("Nobody");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, ghost, std::string("alice"))));
  REQUIRE(sink->taskStatuses() == beforeGhost);

  // Control: an answer that applies is pushed, through to completion.
  JsonValue answer = JsonValue::object();
  answer["name"] = tsk_test::acceptedName("Luca");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answer, std::string("alice"))));
  REQUIRE(sink->waitForTaskStatus("completed"));

  // A finished task: a repeated update applies nothing and pushes nothing.
  const std::size_t before = sink->taskStatuses().size();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answer, std::string("alice"))));
  REQUIRE(sink->taskStatuses().size() == before);
}

TEST_CASE("TSK-15: tasks/update ignores keys that are not outstanding whatever their value", "[ext][ext_tasks][TSK-P-152]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  JsonValue mixed = JsonValue::object();
  mixed["unknown-key"] = JsonValue::parse(R"({"ignored":true})");
  mixed["name"] = tsk_test::acceptedName("Luca");
  const JsonValue ack = tsk_test::successResult(updateTask(*server, taskId, mixed));
  REQUIRE(ack["resultType"].as<std::string>() == "complete");
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCompleted);
  REQUIRE(firstText(getTask(*server, taskId)["result"]) == "Hello, Luca!");
}

TEST_CASE("TSK-15: an outstanding key answered with something that is not an InputResponse is refused and applies nothing", "[ext][ext_tasks][TSK-N-152]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));

  JsonValue malformed = JsonValue::object();
  malformed["name"] = JsonValue::parse(R"({"ignored":true})");
  REQUIRE(tsk_test::errorOf(updateTask(*server, taskId, malformed)).code == kInvalidParams);
  const JsonValue unchanged = getTask(*server, taskId);
  REQUIRE(unchanged["status"].as<std::string>() == "input_required");
  REQUIRE(unchanged["inputRequests"].contains("name"));

  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 3, "tasks/cancel", taskId)));
  REQUIRE(store->awaitTerminal(taskId).task.status == TaskStatus::kCancelled);
}

TEST_CASE("Server::stop cancels and joins blocking modern task workers before returning", "[ext][ext_tasks][teardown][TSK-P-461]")
{
  struct WorkerStates
  {
    std::promise<void> cancelWaiterEntered;
    std::promise<void> inputWaiterEntered;
    std::atomic<bool> cancelWaiterObservedCancel {false};
    std::atomic<bool> cancelWaiterExited {false};
    std::atomic<bool> inputWaiterReturnedNullopt {false};
    std::atomic<bool> inputWaiterExited {false};
  };
  const auto states = std::make_shared<WorkerStates>();

  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);

  tsk_test::registerTool(*server,
                         "long-wait",
                         [states](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [states](ToolTaskContext &task) -> CallToolResult
                             {
                               states->cancelWaiterEntered.set_value();
                               const bool cancelled = task.waitForCancellation(std::chrono::seconds {10});
                               states->cancelWaiterObservedCancel.store(cancelled && task.isCancelled());
                               states->cancelWaiterExited.store(true);
                               return CallToolResult::text(cancelled ? "cancelled" : "timeout");
                             });
                         });
  tsk_test::registerTool(*server,
                         "input-wait",
                         [states](const ToolCallContext &) -> CallToolResult
                         {
                           return CallToolResult::runAsTask(
                             [states](ToolTaskContext &task) -> CallToolResult
                             {
                               states->inputWaiterEntered.set_value();
                               mcp::mrtr::InputRequests requests;
                               requests.emplace("name", tsk_test::nameElicitation());
                               const auto answers = task.requestInput(std::move(requests));
                               states->inputWaiterReturnedNullopt.store(!answers.has_value());
                               states->inputWaiterExited.store(true);
                               return CallToolResult::text(answers.has_value() ? "answered" : "cancelled");
                             });
                         });

  const std::string cancelTaskId = taskIdOf(tsk_test::callTool(*server, 1, "long-wait"));
  const std::string inputTaskId = taskIdOf(tsk_test::callTool(*server, 2, "input-wait", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));

  struct CleanupGuard
  {
    std::shared_ptr<mcp::server::Server> server;
    std::string cancelTaskId;
    std::string inputTaskId;
    ~CleanupGuard()
    {
      static_cast<void>(tsk_test::taskRequest(*server, 9901, "tasks/cancel", cancelTaskId));
      static_cast<void>(tsk_test::taskRequest(*server, 9902, "tasks/cancel", inputTaskId));
    }
  } cleanup {server, cancelTaskId, inputTaskId};

  REQUIRE(states->cancelWaiterEntered.get_future().wait_for(tsk_test::kBoundedWait) == std::future_status::ready);
  REQUIRE(states->inputWaiterEntered.get_future().wait_for(tsk_test::kBoundedWait) == std::future_status::ready);
  REQUIRE(store->waitForStatus(inputTaskId, TaskStatus::kInputRequired));

  // stop() must cancel both tasks and join both workers before returning.
  server->stop();

  REQUIRE(states->cancelWaiterExited.load());
  REQUIRE(states->cancelWaiterObservedCancel.load());
  REQUIRE(states->inputWaiterExited.load());
  REQUIRE(states->inputWaiterReturnedNullopt.load());
}

TEST_CASE("TSK-20: sub-second metadata and input updates within the same lastUpdatedAt second are all delivered", "[ext][ext_tasks][TSK-P-464]")
{
  // Fixed clock guarantees every mutation occurs within the exact same
  // 1-second ISO-8601 lastUpdatedAt timestamp.
  const auto fixedNow = std::chrono::system_clock::time_point {std::chrono::seconds {1785232800}};
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.clock = [fixedNow]() -> std::chrono::system_clock::time_point { return fixedNow; };

  SECTION("InMemoryTaskStore delivers sub-second statusMessage, ttl, pollInterval, repeated value, and inputRequests updates")
  {
    auto store = std::make_shared<mcp::util::InMemoryTaskStore>(storeOptions);
    mcp::util::TaskReceiver receiver(store);

    std::vector<mcp::util::Task> observed;
    receiver.setStatusObserver([&observed](const mcp::jsonrpc::RequestContext &, const mcp::util::Task &task) -> void { observed.push_back(task); });

    mcp::jsonrpc::RequestContext context;
    const mcp::util::CreateTaskResult created = receiver.createTask(context, mcp::util::TaskCreateOptions {});
    const std::string taskId = created.task.taskId;

    mcp::util::TaskMetadataUpdate msg1;
    msg1.statusMessage = std::optional<std::string> {"step 1"};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, msg1).error == mcp::util::TaskStoreError::kNone);

    mcp::util::TaskMetadataUpdate ttlUpdate;
    ttlUpdate.ttl = std::optional<std::int64_t> {30000};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, ttlUpdate).error == mcp::util::TaskStoreError::kNone);

    mcp::util::TaskMetadataUpdate pollUpdate;
    pollUpdate.pollInterval = std::optional<std::int64_t> {250};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, pollUpdate).error == mcp::util::TaskStoreError::kNone);

    mcp::util::TaskMetadataUpdate msg2;
    msg2.statusMessage = std::optional<std::string> {"step 2"};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, msg2).error == mcp::util::TaskStoreError::kNone);

    JsonValue requests = JsonValue::object();
    requests["name"] = tsk_test::nameElicitation();
    REQUIRE(receiver.requestTaskInput(context, taskId, std::move(requests), std::nullopt, std::string("waiting")).error == mcp::util::TaskStoreError::kNone);

    REQUIRE(observed.size() == 5);
    REQUIRE(observed[0].statusMessage == std::optional<std::string> {"step 1"});
    REQUIRE(observed[1].ttl == std::optional<std::int64_t> {30000});
    REQUIRE(observed[2].pollInterval == std::optional<std::int64_t> {250});
    REQUIRE(observed[3].statusMessage == std::optional<std::string> {"step 2"});
    REQUIRE(observed[4].status == TaskStatus::kInputRequired);
    REQUIRE(observed[4].inputRequests.has_value());
    REQUIRE(observed[4].inputRequests->contains("name"));
    // All five happened in the exact same lastUpdatedAt second.
    for (std::size_t index = 1; index < observed.size(); ++index)
    {
      REQUIRE(observed[index].lastUpdatedAt == observed[0].lastUpdatedAt);
    }
  }

  SECTION("Custom TaskStore leaving revision at default zero still delivers sub-second ttl and pollInterval updates")
  {
    class ZeroRevisionStore final : public mcp::util::TaskStore
    {
    public:
      explicit ZeroRevisionStore(mcp::util::InMemoryTaskStoreOptions opts)
        : inner_(std::move(opts))
      {
      }

      auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return strip(inner_.createTask(std::move(options))); }
      auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.getTask(taskId, authContext));
      }
      auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner_.listTasks(authContext); }
      auto updateTaskStatus(std::string_view taskId, TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
        -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.updateTaskStatus(taskId, status, std::move(statusMessage), authContext));
      }
      auto setTaskResult(std::string_view taskId,
                         TaskStatus terminalStatus,
                         std::optional<std::string> statusMessage,
                         JsonValue result,
                         const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext));
      }
      auto setTaskError(std::string_view taskId,
                        TaskStatus terminalStatus,
                        std::optional<std::string> statusMessage,
                        mcp::JsonRpcError error,
                        const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext));
      }
      auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
        -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext));
      }
      auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
      {
        return inner_.waitForTaskTerminal(taskId, authContext);
      }
      auto updateTaskMetadata(std::string_view taskId, const mcp::util::TaskMetadataUpdate &update, const std::optional<std::string> &authContext)
        -> mcp::util::TaskRecordResult override
      {
        return strip(inner_.updateTaskMetadata(taskId, update, authContext));
      }

    private:
      static auto strip(mcp::util::TaskRecordResult res) -> mcp::util::TaskRecordResult
      {
        mcp::util::TaskRecordResult plain;
        plain.error = res.error;
        plain.errorMessage = std::move(res.errorMessage);
        plain.task = std::move(res.task);
        return plain;
      }

      mcp::util::InMemoryTaskStore inner_;
    };

    auto store = std::make_shared<ZeroRevisionStore>(storeOptions);
    mcp::util::TaskReceiver receiver(store);

    std::vector<mcp::util::Task> observed;
    receiver.setStatusObserver([&observed](const mcp::jsonrpc::RequestContext &, const mcp::util::Task &task) -> void { observed.push_back(task); });

    mcp::jsonrpc::RequestContext context;
    const std::string taskId = receiver.createTask(context, mcp::util::TaskCreateOptions {}).task.taskId;

    mcp::util::TaskMetadataUpdate ttlUpdate;
    ttlUpdate.ttl = std::optional<std::int64_t> {45000};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, ttlUpdate).error == mcp::util::TaskStoreError::kNone);

    mcp::util::TaskMetadataUpdate pollUpdate;
    pollUpdate.pollInterval = std::optional<std::int64_t> {750};
    REQUIRE(receiver.updateTaskMetadata(context, taskId, pollUpdate).error == mcp::util::TaskStoreError::kNone);

    REQUIRE(observed.size() == 2);
    REQUIRE(observed[0].ttl == std::optional<std::int64_t> {45000});
    REQUIRE(observed[1].pollInterval == std::optional<std::int64_t> {750});
  }
}

TEST_CASE("TSK-23: authenticated principals cannot reach anonymous tasks and anonymous callers cannot reach authenticated tasks", "[ext][ext_tasks][TSK-N-465]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  // 1. Task created without an auth context (anonymous).
  const std::string anonTaskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(anonTaskId, TaskStatus::kInputRequired));

  // Authenticated principal "alice" must NOT read, list, update, subscribe to, or cancel it.
  JsonValue answer = JsonValue::object();
  answer["name"] = tsk_test::acceptedName("Alice");
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 2, "tasks/get", anonTaskId, std::string("alice"))).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(updateTask(*server, anonTaskId, answer, std::string("alice"))).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 3, "tasks/cancel", anonTaskId, std::string("alice"))).code == kInvalidParams);
  REQUIRE(store->listTasks(std::string("alice")).empty());

  const auto aliceSink = std::make_shared<RecordingSink>();
  const auto aliceSub = openTaskSubscription(*server, 4, {anonTaskId}, std::string("alice"), aliceSink);
  REQUIRE_FALSE(aliceSub.first.has_value());
  REQUIRE(acknowledgedTaskIds(aliceSub.second).empty());

  // 2. Task created by authenticated principal "alice".
  const std::string aliceTaskId = taskIdOf(tsk_test::callTool(*server, 5, "greet", JsonValue::object(), true, std::string("alice"), tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(aliceTaskId, TaskStatus::kInputRequired));

  // Anonymous caller (no auth context) must NOT read, list, update, subscribe to, or cancel it.
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 6, "tasks/get", aliceTaskId, std::nullopt)).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(updateTask(*server, aliceTaskId, answer, std::nullopt)).code == kInvalidParams);
  REQUIRE(tsk_test::errorOf(tsk_test::taskRequest(*server, 7, "tasks/cancel", aliceTaskId, std::nullopt)).code == kInvalidParams);
  const auto anonListed = store->listTasks(std::nullopt);
  REQUIRE(anonListed.size() == 1);
  REQUIRE(anonListed.front().taskId == anonTaskId);

  const auto anonSink = std::make_shared<RecordingSink>();
  const auto anonSub = openTaskSubscription(*server, 8, {aliceTaskId}, std::nullopt, anonSink);
  REQUIRE_FALSE(anonSub.first.has_value());
  REQUIRE(acknowledgedTaskIds(anonSub.second).empty());

  // Both tasks remained completely untouched; owners can still cancel them.
  REQUIRE(getTask(*server, anonTaskId, std::nullopt)["status"].as<std::string>() == "input_required");
  REQUIRE(getTask(*server, aliceTaskId, std::string("alice"))["status"].as<std::string>() == "input_required");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 9, "tasks/cancel", anonTaskId, std::nullopt)));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 10, "tasks/cancel", aliceTaskId, std::string("alice"))));
  REQUIRE(store->awaitTerminal(anonTaskId, std::nullopt).task.status == TaskStatus::kCancelled);
  REQUIRE(store->awaitTerminal(aliceTaskId, std::string("alice")).task.status == TaskStatus::kCancelled);
  REQUIRE(aliceSink->taskStatuses().empty());
  REQUIRE(anonSink->taskStatuses().empty());
}

TEST_CASE("TSK-23: anonymous callers can read, update, subscribe to, and cancel their own anonymous tasks", "[ext][ext_tasks][TSK-P-465]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  tsk_test::registerTool(*server, "greet", greetTool());

  // Anonymous create, get, list, subscribe, and update (stdio parity: no authContext on either side).
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kInputRequired));
  REQUIRE(getTask(*server, taskId, std::nullopt)["status"].as<std::string>() == "input_required");
  const auto listed = store->listTasks(std::nullopt);
  REQUIRE(listed.size() == 1);
  REQUIRE(listed.front().taskId == taskId);

  const auto sink = std::make_shared<RecordingSink>();
  const auto sub = openTaskSubscription(*server, 2, {taskId}, std::nullopt, sink);
  REQUIRE_FALSE(sub.first.has_value());
  REQUIRE(acknowledgedTaskIds(sub.second) == std::vector<std::string> {taskId});

  JsonValue answer = JsonValue::object();
  answer["name"] = tsk_test::acceptedName("StdioUser");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(updateTask(*server, taskId, answer, std::nullopt)));
  REQUIRE(store->awaitTerminal(taskId, std::nullopt).task.status == TaskStatus::kCompleted);
  REQUIRE(sink->waitForTaskStatus("completed"));

  // Anonymous cancel also works on an anonymous task.
  const std::string cancelId = taskIdOf(tsk_test::callTool(*server, 3, "greet", JsonValue::object(), true, std::nullopt, tsk_test::elicitationCapabilities()));
  REQUIRE(store->waitForStatus(cancelId, TaskStatus::kInputRequired));
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(tsk_test::taskRequest(*server, 4, "tasks/cancel", cancelId, std::nullopt)));
  REQUIRE(store->awaitTerminal(cancelId, std::nullopt).task.status == TaskStatus::kCancelled);
}
TEST_CASE("Server::stop reports throwing onCancel callbacks and closeAll exceptions while still joining all workers", "[ext][ext_tasks][TSK-P-782]")
{
  SECTION("Throwing onCancel callback is reported, later onCancel callbacks still run, and worker is joined")
  {
    struct SharedState
    {
      std::promise<void> callbacksInstalled;
      std::promise<void> workerRelease;
      std::shared_future<void> workerReleaseFuture = workerRelease.get_future().share();
      std::once_flag releaseOnce;
      std::atomic<bool> secondCallbackRan {false};
      std::atomic<bool> workerExited {false};
      std::mutex reporterMutex;
      std::vector<std::string> reportedMessages;

      auto release() -> void
      {
        std::call_once(releaseOnce, [this]() -> void { workerRelease.set_value(); });
      }
    };
    const auto state = std::make_shared<SharedState>();
    struct ReleaseGuard
    {
      std::shared_ptr<SharedState> state;
      ~ReleaseGuard() { state->release(); }
    } releaseGuard {state};

    const auto store = std::make_shared<ObservedTaskStore>();
    mcp::server::ServerConfiguration config;
    config.capabilities = mcp::lifecycle::session::ServerCapabilities(
      std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, mcp::lifecycle::session::TasksCapability {}, std::nullopt);
    config.taskStore = store;
    config.sessionOptions.errorReporter = [state](const mcp::sdk::ErrorEvent &event) -> void
    {
      const std::scoped_lock lock(state->reporterMutex);
      state->reportedMessages.push_back(std::string(event.message()));
    };
    auto server = mcp::server::Server::create(std::move(config));

    tsk_test::registerTool(*server,
                           "throwing-cancel",
                           [state](const ToolCallContext &) -> CallToolResult
                           {
                             return CallToolResult::runAsTask(
                               [state](ToolTaskContext &task) -> CallToolResult
                               {
                                 task.onCancel([]() -> void { throw std::runtime_error("onCancel boom"); });
                                 task.onCancel(
                                   [state]() -> void
                                   {
                                     state->secondCallbackRan.store(true);
                                     state->release();
                                   });
                                 state->callbacksInstalled.set_value();
                                 static_cast<void>(state->workerReleaseFuture.wait_for(tsk_test::kBoundedWait));
                                 state->workerExited.store(true);
                                 return CallToolResult::text("done");
                               });
                           });

    const std::string taskId = taskIdOf(tsk_test::callTool(*server, 7821, "throwing-cancel"));
    REQUIRE_FALSE(taskId.empty());
    REQUIRE(state->callbacksInstalled.get_future().wait_for(tsk_test::kBoundedWait) == std::future_status::ready);

    bool stopThrew = false;
    try
    {
      server->stop();
    }
    catch (...)
    {
      stopThrew = true;
    }

    REQUIRE_FALSE(stopThrew);
    REQUIRE(state->secondCallbackRan.load());
    REQUIRE(state->workerExited.load());

    {
      const std::scoped_lock lock(state->reporterMutex);
      const bool sawBoom =
        std::any_of(state->reportedMessages.begin(), state->reportedMessages.end(), [](const std::string &msg) -> bool { return msg.find("onCancel boom") != std::string::npos; });
      REQUIRE(sawBoom);
    }

    // A second stop() must not deadlock on poisoned joiningThreadIds.
    std::future<void> secondStop = std::async(std::launch::async, [&server]() -> void { server->stop(); });
    REQUIRE(secondStop.wait_for(tsk_test::kBoundedWait) == std::future_status::ready);
    secondStop.get();
  }

  SECTION("Throwing subscription sink during closeAll is reported and does not skip cancelling or joining workers")
  {
    struct ThrowingSink final : public mcp::server::SubscriptionSink
    {
      auto write(const mcp::jsonrpc::Message &) -> bool override { throw std::runtime_error("sink close boom"); }
    };

    struct SharedState
    {
      std::promise<void> workerEntered;
      std::atomic<bool> observedCancel {false};
      std::atomic<bool> workerExited {false};
      std::mutex reporterMutex;
      std::vector<std::string> reportedMessages;
    };
    const auto state = std::make_shared<SharedState>();

    const auto store = std::make_shared<ObservedTaskStore>();
    mcp::server::ServerConfiguration config;
    config.capabilities = mcp::lifecycle::session::ServerCapabilities(
      std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, mcp::lifecycle::session::TasksCapability {}, std::nullopt);
    config.taskStore = store;
    config.sessionOptions.errorReporter = [state](const mcp::sdk::ErrorEvent &event) -> void
    {
      const std::scoped_lock lock(state->reporterMutex);
      state->reportedMessages.push_back(std::string(event.message()));
    };
    auto server = mcp::server::Server::create(std::move(config));

    tsk_test::registerTool(*server,
                           "wait-cancel",
                           [state](const ToolCallContext &) -> CallToolResult
                           {
                             return CallToolResult::runAsTask(
                               [state](ToolTaskContext &task) -> CallToolResult
                               {
                                 state->workerEntered.set_value();
                                 state->observedCancel.store(task.waitForCancellation(tsk_test::kBoundedWait));
                                 state->workerExited.store(true);
                                 return CallToolResult::text("done");
                               });
                           });

    const std::string taskId = taskIdOf(tsk_test::callTool(*server, 7822, "wait-cancel"));
    REQUIRE(state->workerEntered.get_future().wait_for(tsk_test::kBoundedWait) == std::future_status::ready);

    const auto throwingSink = std::make_shared<ThrowingSink>();
    JsonValue listenParams = JsonValue::object();
    listenParams["notifications"] = JsonValue::object();
    listenParams["notifications"]["taskIds"] = JsonValue::array();
    listenParams["notifications"]["taskIds"].push_back(taskId);
    std::vector<mcp::jsonrpc::Message> ackOut;
    const std::optional<mcp::jsonrpc::Response> subErr = server->openSubscriptionStream(
      {}, tsk_test::modernRequest(7823, "subscriptions/listen", std::move(listenParams), true), throwingSink, ackOut, [](const std::optional<mcp::jsonrpc::Response> &) -> void {});
    REQUIRE_FALSE(subErr.has_value());
    REQUIRE(server->subscriptionRegistry()->activate(mcp::jsonrpc::RequestId {std::int64_t {7823}}));

    bool stopThrew = false;
    try
    {
      server->stop();
    }
    catch (...)
    {
      stopThrew = true;
    }

    REQUIRE_FALSE(stopThrew);
    REQUIRE(state->observedCancel.load());
    REQUIRE(state->workerExited.load());
    {
      const std::scoped_lock lock(state->reporterMutex);
      const bool sawBoom = std::any_of(
        state->reportedMessages.begin(), state->reportedMessages.end(), [](const std::string &msg) -> bool { return msg.find("sink close boom") != std::string::npos; });
      REQUIRE(sawBoom);
    }
  }
}

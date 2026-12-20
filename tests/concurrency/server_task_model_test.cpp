// SRV task-execution scenarios (plan section 8.9 acceptance; package CM).
//
// Task work runs as scope-tracked work on the handler executor of the
// server's runtime: no thread per task, stop() from a task work function
// returns and waits for no frame that is not itself stopping, and a task
// started after stop() is refused and ends cancelled. The negotiated state of
// the session may be read while initialize is handled.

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
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/util/all.hpp>

#include "ext_tasks_test_support.hpp"

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Response;
using mcp::server::CallToolResult;
using mcp::server::Server;
using mcp::server::ToolCallContext;
using mcp::server::ToolTaskContext;
using mcp::util::TaskStatus;
using tsk_test::ObservedTaskStore;

constexpr int kTaskCount = 500;

auto taskIdOf(const Response &response) -> std::string
{
  const JsonValue result = tsk_test::successResult(response);
  REQUIRE(result["resultType"].as<std::string>() == "task");
  return result["taskId"].as<std::string>();
}

/// Spins until @p predicate holds or @p limit runs out.
auto waitUntil(const std::function<bool()> &predicate, std::chrono::milliseconds limit) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

/// A one-shot gate with a caller-chosen timeout, for work that must outlast
/// a cancel without the gate ever being opened.
class TimedGate
{
public:
  explicit TimedGate(std::chrono::milliseconds timeout)
    : timeout_(timeout)
  {
  }

  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    condition_.notify_all();
  }

  /// True when the gate was opened; false when @p timeout ran out first.
  auto wait() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, timeout_, [this]() -> bool { return open_; });
  }

private:
  std::chrono::milliseconds timeout_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool open_ = false;
};

/// Lets the task works of two requests meet before either proceeds: the
/// second request's task is created while the first work waits here, so the
/// first work cannot stop the server before the second task exists.
class MeetingBarrier
{
public:
  /// Arrives and waits for the other party; false when the wait ran out.
  auto arrive() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    if (arrived_ == kPartyCount)
    {
      condition_.notify_all();
    }
    return condition_.wait_for(lock, std::chrono::seconds(10), [this]() -> bool { return arrived_ == kPartyCount; });
  }

private:
  static constexpr int kPartyCount = 2;
  std::mutex mutex_;
  std::condition_variable condition_;
  int arrived_ = 0;
};

/// The bound of the plan's starting values: the runtime defaults to
/// max(4, hardware_concurrency) handler threads, plus a margin. A thread per
/// task would put kTaskCount distinct threads past it.
auto taskWorkThreadBound() -> std::size_t
{
  const auto hardware = std::thread::hardware_concurrency();
  return static_cast<std::size_t>(std::max<std::size_t>(4, hardware)) + 16;
}

auto taskCallParams(const std::string &tool, JsonValue arguments = JsonValue::object()) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["name"] = tool;
  params["arguments"] = std::move(arguments);
  return params;
}

}  // namespace

TEST_CASE("server: 500 concurrent task-augmented tools/call requests run with no thread beyond the runtime's", "[concurrency][cm][CM-P-122]")
{
  // The store's cap is per auth context; these requests share one, and the
  // scenario needs all kTaskCount tasks alive at once.
  mcp::util::InMemoryTaskStoreOptions storeOptions;
  storeOptions.maxActiveTasksPerAuthContext = static_cast<std::size_t>(kTaskCount) + 100;
  const auto store = std::make_shared<ObservedTaskStore>(storeOptions);
  const auto server = tsk_test::makeServer(store);

  std::mutex idsMutex;
  std::set<std::thread::id> workThreads;

  tsk_test::registerTool(
    *server,
    "gated",
    [&idsMutex, &workThreads](const ToolCallContext &) -> CallToolResult
    {
      return CallToolResult::runAsTask(
        [&idsMutex, &workThreads](ToolTaskContext &) -> CallToolResult
        {
          {
            const std::scoped_lock lock(idsMutex);
            workThreads.insert(std::this_thread::get_id());
          }
          return CallToolResult::text("done");
        });
    },
    std::string("required"));

  // The work of a task that blocks would take the handler thread it runs on
  // with it, and the requests themselves are served by that pool too, so the
  // work here is short and the concurrency comes from the firing threads. A
  // thread per task shows in the identities below whatever the durations:
  // every task ever ran on a thread of its own.
  std::mutex futuresMutex;
  std::vector<std::future<Response>> futures;
  std::vector<std::thread> fireThreads;
  for (int t = 0; t < 4; ++t)
  {
    fireThreads.emplace_back(
      [&server, &futures, &futuresMutex, t]() -> void
      {
        for (std::int64_t id = t; id < kTaskCount; id += 4)
        {
          auto future = server->handleRequest({}, tsk_test::modernRequest(id, "tools/call", taskCallParams("gated")));
          const std::scoped_lock lock(futuresMutex);
          futures.push_back(std::move(future));
        }
      });
  }
  for (std::thread &fireThread : fireThreads)
  {
    fireThread.join();
  }
  for (std::future<Response> &future : futures)
  {
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(future.get()));
  }
  REQUIRE(store->waitForCreated(kTaskCount));

  const auto distinctThreads = [&]() -> std::size_t
  {
    const std::scoped_lock lock(idsMutex);
    return workThreads.size();
  };

  for (const std::string &taskId : store->createdTaskIds())
  {
    REQUIRE(store->waitForStatus(taskId, TaskStatus::kCompleted));
  }

  INFO("task work ran on " << distinctThreads() << " threads in total; the bound is " << taskWorkThreadBound());
  REQUIRE(distinctThreads() <= taskWorkThreadBound());
}

TEST_CASE("server: stop() from a task work function returns, ends the task, and waits for no frame that is not stopping", "[concurrency][cm][CM-P-123]")
{
  // One task whose work stops the server: the stop returns although its own
  // frame is still on the stack, and the task it cancels ends cancelled.
  {
    const auto store = std::make_shared<ObservedTaskStore>();
    const auto server = tsk_test::makeServer(store);
    std::weak_ptr<Server> weakServer = server;
    std::atomic<bool> stopReturned {false};

    tsk_test::registerTool(
      *server,
      "stopping",
      [weakServer, &stopReturned](const ToolCallContext &) -> CallToolResult
      {
        return CallToolResult::runAsTask(
          [weakServer, &stopReturned](ToolTaskContext &) -> CallToolResult
          {
            if (const auto stopped = weakServer.lock())
            {
              stopped->stop();
            }
            stopReturned.store(true);
            return CallToolResult::text("done");
          });
      },
      std::string("required"));

    const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "stopping"));
    REQUIRE(waitUntil([&]() -> bool { return stopReturned.load(); }, std::chrono::seconds(10)));
    REQUIRE(store->waitForStatus(taskId, TaskStatus::kCancelled));
  }

  // Two tasks that stop at the same time: neither waits for the other, both
  // return, and both tasks end cancelled. The barrier holds the first work
  // until the second task exists, so neither stop can refuse the other task.
  {
    const auto store = std::make_shared<ObservedTaskStore>();
    const auto server = tsk_test::makeServer(store);
    std::weak_ptr<Server> weakServer = server;
    std::atomic<int> stopsReturned {0};
    std::mutex idsMutex;
    std::vector<std::string> taskIds;
    const auto meeting = std::make_shared<MeetingBarrier>();

    tsk_test::registerTool(
      *server,
      "stopping_pair",
      [weakServer, &stopsReturned, &idsMutex, &taskIds, meeting](const ToolCallContext &) -> CallToolResult
      {
        return CallToolResult::runAsTask(
          [weakServer, &stopsReturned, &idsMutex, &taskIds, meeting](ToolTaskContext &task) -> CallToolResult
          {
            {
              const std::scoped_lock lock(idsMutex);
              taskIds.push_back(task.taskId());
            }
            static_cast<void>(meeting->arrive());
            if (const auto stopped = weakServer.lock())
            {
              stopped->stop();
            }
            ++stopsReturned;
            return CallToolResult::text("done");
          });
      },
      std::string("required"));

    std::vector<std::future<Response>> futures;
    for (std::int64_t id = 0; id < 2; ++id)
    {
      futures.push_back(server->handleRequest({}, tsk_test::modernRequest(id, "tools/call", taskCallParams("stopping_pair"))));
    }
    for (std::future<Response> &future : futures)
    {
      REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(future.get()));
    }
    REQUIRE(waitUntil([&]() -> bool { return stopsReturned.load() == 2; }, std::chrono::seconds(10)));
    {
      const std::scoped_lock lock(idsMutex);
      REQUIRE(taskIds.size() == 2);
      for (const std::string &taskId : taskIds)
      {
        REQUIRE(store->waitForStatus(taskId, TaskStatus::kCancelled));
      }
    }
  }

  // A stop from one task work waits for the frame of a peer task that is not
  // itself stopping: the stopping call returns only once the peer's work has
  // finished. The peer is woken by the cancel and then held on a gate that is
  // never opened, so its frame outlasts the cancel by the gate's timeout. The
  // peer's request is answered before the stopping request is fired, so the
  // peer's task exists when the stop cancels it.
  {
    const auto store = std::make_shared<ObservedTaskStore>();
    const auto server = tsk_test::makeServer(store);
    std::weak_ptr<Server> weakServer = server;
    const auto peerGate = std::make_shared<TimedGate>(std::chrono::milliseconds(500));
    std::atomic<bool> peerWorkFinished {false};
    std::atomic<bool> stoppingWorkReturned {false};

    tsk_test::registerTool(
      *server,
      "peer_and_stopper",
      [weakServer, peerGate, &peerWorkFinished, &stoppingWorkReturned](const ToolCallContext &call) -> CallToolResult
      {
        const bool stopper = call.arguments.contains("stopper") && call.arguments["stopper"].as<bool>();
        if (stopper)
        {
          return CallToolResult::runAsTask(
            [weakServer, &stoppingWorkReturned](ToolTaskContext &) -> CallToolResult
            {
              if (const auto stopped = weakServer.lock())
              {
                stopped->stop();
              }
              stoppingWorkReturned.store(true);
              return CallToolResult::text("stopped");
            });
        }
        return CallToolResult::runAsTask(
          [peerGate, &peerWorkFinished](ToolTaskContext &task) -> CallToolResult
          {
            static_cast<void>(task.waitForCancellation(std::chrono::milliseconds(5000)));
            static_cast<void>(peerGate->wait());
            peerWorkFinished.store(true);
            return CallToolResult::text("peer");
          });
      },
      std::string("required"));

    std::future<Response> peerFuture = server->handleRequest({}, tsk_test::modernRequest(1, "tools/call", taskCallParams("peer_and_stopper")));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(peerFuture.get()));

    std::future<Response> stopperFuture =
      server->handleRequest({}, tsk_test::modernRequest(2, "tools/call", taskCallParams("peer_and_stopper", JsonValue::parse("{\"stopper\":true}"))));
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(stopperFuture.get()));

    // The stopping work's return is the observable: it comes back only once
    // the peer's frame has ended, which needs the peer's gate timeout.
    REQUIRE(waitUntil([&]() -> bool { return stoppingWorkReturned.load(); }, std::chrono::seconds(10)));
    REQUIRE(peerWorkFinished.load());
  }
}

TEST_CASE("server: a task-augmented tools/call after stop() is refused and its task ends cancelled", "[concurrency][cm][CM-P-124]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  const auto server = tsk_test::makeServer(store);
  std::atomic<int> worksRun {0};

  tsk_test::registerTool(
    *server,
    "after_stop",
    [&worksRun](const ToolCallContext &) -> CallToolResult
    {
      return CallToolResult::runAsTask(
        [&worksRun](ToolTaskContext &) -> CallToolResult
        {
          ++worksRun;
          return CallToolResult::text("done");
        });
    },
    std::string("required"));

  server->stop();

  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "after_stop"));
  REQUIRE(store->waitForStatus(taskId, TaskStatus::kCancelled));
  REQUIRE(worksRun.load() == 0);
}

TEST_CASE("server: tasks/result for a running task parks no thread while it waits", "[concurrency][cm][CM-P-125]")
{
  const auto store = std::make_shared<ObservedTaskStore>();
  // tasks/result exists only for legacy (2025-11-25) sessions: the blocking
  // result method was removed from the 2026-07-28 revision, so the legacy
  // tasks capability must be present for the method to be served.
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
  const auto gate = std::make_shared<tsk_test::Gate>();

  tsk_test::registerTool(
    *server,
    "slow_task",
    [gate](const ToolCallContext &) -> CallToolResult
    {
      return CallToolResult::runAsTask(
        [gate](ToolTaskContext &) -> CallToolResult
        {
          gate->wait();
          return CallToolResult::text("slow done");
        });
    },
    std::string("required"));

  // A legacy session, so the legacy tasks/result dispatch is served.
  mcp::jsonrpc::Request initialize;
  initialize.id = std::int64_t {0};
  initialize.method = "initialize";
  initialize.params = JsonValue::parse(R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"legacy","version":"1.0.0"}})");
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(server->handleRequest({}, initialize).get()));
  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server->handleNotification({}, initialized);

  // The task's work blocks on the gate, so the task is not terminal. Task
  // creation goes through the stateless modern tools/call path.
  const std::string taskId = taskIdOf(tsk_test::callTool(*server, 1, "slow_task"));

  // tasks/result goes out on a thread of its own: the call returns while the
  // task is still running, and the answer arrives once the task is terminal.
  // The old handler waited on the task store's condition variable inside the
  // call, so the call did not return until the task ended.
  std::atomic<bool> callReturned {false};
  std::future<Response> resultFuture;
  std::thread fireThread(
    [&]()
    {
      mcp::jsonrpc::Request resultRequest;
      resultRequest.id = std::int64_t {2};
      resultRequest.method = "tasks/result";
      resultRequest.params = JsonValue::object();
      (*resultRequest.params)["taskId"] = taskId;
      resultFuture = server->handleRequest({}, resultRequest);
      callReturned.store(true);
    });

  const bool callReturnedInTime = waitUntil([&]() -> bool { return callReturned.load(); }, std::chrono::seconds(5));

  // Unblock the task work and reap the firing thread even when the wait timed
  // out, so a failing run does not leave a blocked thread joinable.
  gate->open();
  fireThread.join();

  REQUIRE(callReturnedInTime);

  const Response resultResponse = std::move(resultFuture.get());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(resultResponse));
  const JsonValue result = tsk_test::successResult(resultResponse);
  REQUIRE(result["content"][0]["text"].as<std::string>() == "slow done");
}

namespace
{

constexpr auto kBound = std::chrono::seconds(10);
constexpr std::size_t kReadsAfterInitialize = 100;

auto legacyInitializeRequest() -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request initialize;
  initialize.id = std::int64_t {0};
  initialize.method = "initialize";
  initialize.params = JsonValue::parse(R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"legacy","version":"1.0.0"}})");
  return initialize;
}

}  // namespace

TEST_CASE("server: session accessors are safe during initialize", "[concurrency][cm][CM-P-146]")
{
  const auto server = tsk_test::makeServer(std::make_shared<ObservedTaskStore>(), false);
  server->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Message &) -> void {});
  server->start();
  const std::shared_ptr<mcp::lifecycle::Session> session = server->session();

  // Reads every accessor of the negotiated state, over and over, while initialize is handled.
  // Each value it sees is whole: the empty one, or the negotiated one.
  const std::string_view negotiatedVersion = mcp::sdk::kProtocolVersion20251125;
  std::atomic<bool> stopReading {false};
  std::atomic<std::size_t> reads {0};
  std::atomic<bool> whole {true};
  std::thread reader(
    [&session, &stopReading, &reads, &whole, negotiatedVersion]() -> void
    {
      while (!stopReading.load())
      {
        const std::optional<mcp::lifecycle::session::NegotiatedParameters> &parameters = session->negotiatedParameters();
        const std::optional<std::string_view> version = session->negotiatedProtocolVersion();
        static_cast<void>(session->state());
        static_cast<void>(session->canSendRequest("sampling/createMessage"));
        static_cast<void>(session->canHandleRequest("tools/call"));

        const bool allWhole = (!parameters.has_value() || parameters->protocolVersion() == negotiatedVersion) && (!version.has_value() || *version == negotiatedVersion);
        if (!allWhole)
        {
          whole.store(false);
        }
        reads.fetch_add(1);
      }
    });

  const bool readerStarted = waitUntil([&reads]() -> bool { return reads.load() > 0; }, kBound);
  std::future<Response> initialized = server->handleRequest({}, legacyInitializeRequest());
  const bool answered = initialized.wait_for(kBound) == std::future_status::ready && std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get());
  const std::size_t readsAtAnswer = reads.load();
  const bool readAfterwards = waitUntil([&reads, readsAtAnswer]() -> bool { return reads.load() > readsAtAnswer + kReadsAfterInitialize; }, kBound);
  stopReading.store(true);
  reader.join();
  server->stop();

  REQUIRE(readerStarted);
  REQUIRE(answered);
  CHECK(readAfterwards);
  CHECK(whole.load());
  CHECK(session->negotiatedProtocolVersion() == std::optional<std::string_view>(negotiatedVersion));
}
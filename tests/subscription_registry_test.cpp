#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_registry.hpp>

// NOLINTBEGIN(readability-function-cognitive-complexity)

namespace
{

constexpr std::string_view kMetaKey {"_meta", sizeof("_meta") - 1};
constexpr std::string_view kSubscriptionIdKey {"io.modelcontextprotocol/subscriptionId", sizeof("io.modelcontextprotocol/subscriptionId") - 1};

/// Captures every message a subscription stream delivers.
class RecordingSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const mcp::jsonrpc::Message &message) -> bool override
  {
    if (!open)
    {
      return false;
    }
    messages.push_back(message);
    return true;
  }

  auto closeRecording() -> void { open = false; }

  std::vector<mcp::jsonrpc::Message> messages;
  bool open = true;
};

auto makeFilter(bool tools = false, bool prompts = false, bool resources = false, std::vector<std::string> resourceUris = {}, std::vector<std::string> taskIds = {})
  -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = tools;
  filter.promptsListChanged = prompts;
  filter.resourcesListChanged = resources;
  filter.resourceSubscriptions = std::move(resourceUris);
  filter.taskIds = std::move(taskIds);
  return filter;
}

auto makeSupported(bool tools = true, bool prompts = true, bool resources = true, bool resourceSubscribe = true) -> mcp::server::SubscriptionFilter
{
  return makeFilter(tools, prompts, resources, resourceSubscribe ? std::vector<std::string> {"marker"} : std::vector<std::string> {});
}

auto notificationMethod(const mcp::jsonrpc::Message &message) -> std::string
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(message));
  return std::get<mcp::jsonrpc::Notification>(message).method;
}

auto notificationParams(const mcp::jsonrpc::Message &message) -> mcp::jsonrpc::JsonValue
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(message));
  const auto &params = std::get<mcp::jsonrpc::Notification>(message).params;
  REQUIRE(params.has_value());
  return *params;
}

auto subscriptionIdOf(const mcp::jsonrpc::JsonValue &params) -> mcp::jsonrpc::JsonValue
{
  REQUIRE(params.is_object());
  REQUIRE(params.contains(kMetaKey));
  const auto &meta = params[kMetaKey];
  REQUIRE(meta.is_object());
  REQUIRE(meta.contains(kSubscriptionIdKey));
  return meta[kSubscriptionIdKey];
}

auto hasIntegerId(const mcp::jsonrpc::JsonValue &value, std::int64_t expected) -> bool
{
  return value.is_int64() && value.as<std::int64_t>() == expected;
}

}  // namespace

TEST_CASE("Parse subscription filter from JSON params", "[subscriptions][filter]")
{
  std::string error;
  const auto filter = mcp::server::parseSubscriptionFilter(
    mcp::jsonrpc::JsonValue::parse(R"({"toolsListChanged":true,"promptsListChanged":false,"resourceSubscriptions":["file:///a.txt","file:///b.txt"]})"), error);
  REQUIRE(filter.has_value());
  REQUIRE(filter->toolsListChanged);
  REQUIRE_FALSE(filter->promptsListChanged);
  REQUIRE_FALSE(filter->resourcesListChanged);
  REQUIRE(filter->resourceSubscriptions == std::vector<std::string> {"file:///a.txt", "file:///b.txt"});
}

TEST_CASE("Parse rejects malformed subscription filters", "[subscriptions][filter]")
{
  std::string error;

  // Non-object
  REQUIRE_FALSE(mcp::server::parseSubscriptionFilter(mcp::jsonrpc::JsonValue::parse(R"("toolsListChanged")"), error).has_value());

  // resourceSubscriptions not an array
  REQUIRE_FALSE(mcp::server::parseSubscriptionFilter(mcp::jsonrpc::JsonValue::parse(R"({"resourceSubscriptions":"file:///a.txt"})"), error).has_value());

  // resourceSubscriptions entry not a string
  REQUIRE_FALSE(mcp::server::parseSubscriptionFilter(mcp::jsonrpc::JsonValue::parse(R"({"resourceSubscriptions":[42]})"), error).has_value());
}

TEST_CASE("Serialize filter emits only opted-in members", "[subscriptions][filter]")
{
  const auto json = mcp::server::subscriptionFilterToJson(makeFilter(true, false, true, {"file:///a.txt"}));
  REQUIRE(json.is_object());
  REQUIRE(json.contains("toolsListChanged"));
  REQUIRE_FALSE(json.contains("promptsListChanged"));
  REQUIRE(json.contains("resourcesListChanged"));
  REQUIRE(json["resourceSubscriptions"].size() == 1);
  REQUIRE(json["resourceSubscriptions"][0].as<std::string>() == "file:///a.txt");
}

TEST_CASE("Intersection honors only server-supported types", "[subscriptions][filter]")
{
  const auto requested = makeFilter(true, true, true, {"file:///a.txt"});
  const auto supported = makeSupported(false, true, false, false);
  const auto honored = mcp::server::intersectSubscriptionFilters(requested, supported);

  REQUIRE_FALSE(honored.toolsListChanged);
  REQUIRE(honored.promptsListChanged);
  REQUIRE_FALSE(honored.resourcesListChanged);
  // resources.subscribe capability not advertised: requested URIs are dropped
  REQUIRE(honored.resourceSubscriptions.empty());
}

TEST_CASE("Open publishes acknowledgment as first message with subscriptionId", "[subscriptions][registry]")
{
  // The completion state is declared before the registry: locals are destroyed in
  // reverse declaration order, and the registry destructor completes open
  // subscriptions (plan G-39), so its completion call must not outlive the
  // objects the completion captures.
  std::optional<mcp::jsonrpc::Response> completionResult;
  std::optional<std::string> completionCalled;
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId id = std::int64_t {7};
  const auto error = registry.open(id,
                                   makeFilter(true, false, false),
                                   makeSupported(),
                                   sink,
                                   ackOut,
                                   [&completionResult, &completionCalled](std::optional<mcp::jsonrpc::Response> response) -> void
                                   {
                                     completionResult = std::move(response);
                                     completionCalled = "called";
                                   });
  REQUIRE_FALSE(error.has_value());
  REQUIRE(ackOut.size() == 1);

  const auto &ack = ackOut.front();
  REQUIRE(notificationMethod(ack) == "notifications/subscriptions/acknowledged");
  const auto params = notificationParams(ack);
  REQUIRE(hasIntegerId(subscriptionIdOf(params), 7));
  REQUIRE(params["notifications"].contains("toolsListChanged"));
  REQUIRE_FALSE(params["notifications"].contains("promptsListChanged"));

  // Pending: no sink writes before activation, completion not called, and —
  // critically — fan-out in the pre-creation window buffers rather than
  // writing or cancelling (a transport that has not yet created the stream
  // would otherwise be misread as a client disconnect).
  REQUIRE(registry.activeCount() == 1);
  REQUIRE_FALSE(registry.isActive(id));
  REQUIRE(static_cast<std::size_t>(registry.notifyToolsListChanged()) == 0);
  REQUIRE(sink->messages.empty());
  REQUIRE(registry.activeCount() == 1);
  REQUIRE_FALSE(registry.isActive(id));
  REQUIRE(!completionCalled.has_value());

  // Activation drains the buffered notification in order, then enables direct delivery.
  REQUIRE(registry.activate(id));
  REQUIRE(sink->messages.size() == 1);
  REQUIRE(static_cast<std::size_t>(registry.notifyToolsListChanged()) == 1);
  REQUIRE(sink->messages.size() == 2);
}

TEST_CASE("Activation enables per-type deliveries with stamped subscriptionId", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;

  auto toolsSink = std::make_shared<RecordingSink>();
  auto allSink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId toolsId = std::int64_t {1};
  const mcp::jsonrpc::RequestId allId {"listen-all"};

  REQUIRE_FALSE(registry.open(toolsId, makeFilter(true, false, false), makeSupported(), toolsSink, ackOut, {}).has_value());
  REQUIRE_FALSE(registry.open(allId, makeFilter(true, true, true, {"file:///a.txt"}), makeSupported(), allSink, ackOut, {}).has_value());

  REQUIRE(registry.activate(toolsId));
  REQUIRE(registry.activate(allId));
  REQUIRE(registry.isActive(toolsId));
  REQUIRE(registry.isActive(allId));

  // tools/list_changed reaches both opted-in subscriptions and only them
  REQUIRE(static_cast<std::size_t>(registry.notifyToolsListChanged()) == 2);
  REQUIRE(static_cast<std::size_t>(registry.notifyPromptsListChanged()) == 1);
  REQUIRE(static_cast<std::size_t>(registry.notifyResourcesListChanged()) == 1);
  REQUIRE(static_cast<std::size_t>(registry.notifyResourceUpdated("file:///a.txt")) == 1);
  REQUIRE(static_cast<std::size_t>(registry.notifyResourceUpdated("file:///unknown.txt")) == 0);

  REQUIRE(toolsSink->messages.size() == 1);
  REQUIRE(notificationMethod(toolsSink->messages.front()) == "notifications/tools/list_changed");
  REQUIRE(hasIntegerId(subscriptionIdOf(notificationParams(toolsSink->messages.front())), 1));

  REQUIRE(allSink->messages.size() == 4);
  REQUIRE(notificationMethod(allSink->messages[0]) == "notifications/tools/list_changed");
  REQUIRE(notificationMethod(allSink->messages[1]) == "notifications/prompts/list_changed");
  REQUIRE(notificationMethod(allSink->messages[2]) == "notifications/resources/list_changed");
  REQUIRE(notificationMethod(allSink->messages[3]) == "notifications/resources/updated");

  const auto updatedParams = notificationParams(allSink->messages[3]);
  REQUIRE(updatedParams["uri"].as<std::string>() == "file:///a.txt");
  REQUIRE(subscriptionIdOf(updatedParams).as<std::string>() == "listen-all");
}

TEST_CASE("Graceful close sends cancelled then final result and completes with response", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;
  std::optional<mcp::jsonrpc::Response> completionResult;

  const mcp::jsonrpc::RequestId id = std::int64_t {3};
  REQUIRE_FALSE(registry
                  .open(id,
                        makeFilter(true, false, false),
                        makeSupported(),
                        sink,
                        ackOut,
                        [&completionResult](std::optional<mcp::jsonrpc::Response> response) -> void { completionResult = std::move(response); })
                  .has_value());
  REQUIRE(registry.activate(id));

  REQUIRE(registry.close(id));
  REQUIRE_FALSE(registry.isActive(id));
  REQUIRE(registry.activeCount() == 0);

  REQUIRE(sink->messages.size() == 2);

  // First: notifications/cancelled referencing the listen request id
  REQUIRE(notificationMethod(sink->messages[0]) == "notifications/cancelled");
  const auto cancelledParams = notificationParams(sink->messages[0]);
  REQUIRE(hasIntegerId(cancelledParams["requestId"], 3));

  // Then: final empty result carrying resultType and subscriptionId
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(sink->messages[1]));
  const auto &finalResponse = std::get<mcp::jsonrpc::SuccessResponse>(sink->messages[1]);
  REQUIRE(std::holds_alternative<std::int64_t>(finalResponse.id));
  REQUIRE(std::get<std::int64_t>(finalResponse.id) == 3);
  REQUIRE(finalResponse.result["resultType"].as<std::string>() == "complete");
  REQUIRE(hasIntegerId(finalResponse.result[kMetaKey][kSubscriptionIdKey], 3));

  REQUIRE(completionResult.has_value());
  REQUIRE(completionResult->index() == 0);  // SuccessResponse

  // Closing an unknown id is a no-op
  REQUIRE_FALSE(registry.close(std::int64_t {99}));
}

TEST_CASE("Client cancel writes nothing and completes with nullopt", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;
  std::optional<jsoncons::json> gotResponse;
  int completionCalls = 0;

  const mcp::jsonrpc::RequestId id {"stream-1"};
  REQUIRE_FALSE(registry
                  .open(id,
                        makeFilter(false, true, false),
                        makeSupported(),
                        sink,
                        ackOut,
                        [&gotResponse, &completionCalls](std::optional<mcp::jsonrpc::Response> response) -> void
                        {
                          ++completionCalls;
                          gotResponse = response.has_value() ? response->index() == 0 ? jsoncons::json("success") : jsoncons::json("error") : jsoncons::json(nullptr);
                        })
                  .has_value());
  REQUIRE(registry.activate(id));

  REQUIRE(registry.cancel(id));
  REQUIRE_FALSE(registry.isActive(id));
  REQUIRE(registry.activeCount() == 0);
  REQUIRE(sink->messages.empty());
  REQUIRE(completionCalls == 1);
  REQUIRE(gotResponse->is_null());

  // Cancelling an unknown id is a no-op
  REQUIRE_FALSE(registry.cancel(std::int64_t {77}));
}

TEST_CASE("CloseAll tears down every subscription", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId first {std::int64_t {1}};
  const mcp::jsonrpc::RequestId second {std::int64_t {2}};
  const mcp::jsonrpc::RequestId third {"text-id"};

  REQUIRE_FALSE(registry.open(first, makeFilter(true, false, false), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {}).has_value());
  REQUIRE_FALSE(registry.open(second, makeFilter(true, false, false), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {}).has_value());
  REQUIRE_FALSE(registry.open(third, makeFilter(true, false, false), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {}).has_value());

  REQUIRE(registry.activeCount() == 3);
  REQUIRE(registry.closeAll() == 3);
  REQUIRE(registry.activeCount() == 0);
  REQUIRE(registry.closeAll() == 0);
}

TEST_CASE("Duplicate subscription id is rejected", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId id {std::int64_t {5}};
  REQUIRE_FALSE(registry.open(id, makeFilter(true, false, false), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {}).has_value());
  const auto duplicate = registry.open(id, makeFilter(true, false, false), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {});
  REQUIRE(duplicate.has_value());
  REQUIRE(duplicate->index() == 1);  // ErrorResponse
}

TEST_CASE("Empty or invalid filters are rejected; null sink is rejected", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  std::vector<mcp::jsonrpc::Message> ackOut;

  const auto emptyFilter = registry.open(std::int64_t {1}, makeFilter(), makeSupported(), std::make_shared<RecordingSink>(), ackOut, {});
  REQUIRE(emptyFilter.has_value());

  const auto nullSink = registry.open(std::int64_t {2}, makeFilter(true, false, false), makeSupported(), nullptr, ackOut, {});
  REQUIRE(nullSink.has_value());
  REQUIRE(registry.activeCount() == 0);
}

TEST_CASE("Closed streams drop deliveries and trigger cancellation", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId id {std::int64_t {9}};
  REQUIRE_FALSE(registry.open(id, makeFilter(true, false, false), makeSupported(), sink, ackOut, {}).has_value());
  REQUIRE(registry.activate(id));

  // Transport-level abort: sink refuses further writes (stream closed).
  sink->closeRecording();
  REQUIRE(static_cast<std::size_t>(registry.notifyToolsListChanged()) == 1);  // delivery attempted
  REQUIRE(sink->messages.empty());  // but dropped

  // The failed write is treated as client disconnect: the subscription is
  // cancelled (no response is sent) and must not linger.
  REQUIRE_FALSE(registry.isActive(id));
  REQUIRE(registry.activeCount() == 0);
  REQUIRE_FALSE(registry.cancel(id));  // already cancelled
}

TEST_CASE("Same id can be re-issued after cancel (reconnect re-issues listen)", "[subscriptions][registry]")
{
  mcp::server::SubscriptionRegistry registry;
  std::vector<mcp::jsonrpc::Message> ackOut;

  auto firstSink = std::make_shared<RecordingSink>();
  auto secondSink = std::make_shared<RecordingSink>();

  const mcp::jsonrpc::RequestId id {std::int64_t {11}};
  REQUIRE_FALSE(registry.open(id, makeFilter(true, false, false), makeSupported(), firstSink, ackOut, {}).has_value());
  REQUIRE(registry.activate(id));
  REQUIRE(registry.cancel(id));

  // Re-issued listen with the same JSON-RPC id must succeed (no Last-Event-ID resume state).
  REQUIRE_FALSE(registry.open(id, makeFilter(false, true, false), makeSupported(), secondSink, ackOut, {}).has_value());
  REQUIRE(registry.activate(id));
  REQUIRE(static_cast<std::size_t>(registry.notifyPromptsListChanged()) == 1);
  REQUIRE(firstSink->messages.empty());
  REQUIRE(secondSink->messages.size() == 1);
  REQUIRE(notificationMethod(secondSink->messages.front()) == "notifications/prompts/list_changed");
}

TEST_CASE("Parse and serialize taskIds filter", "[subscriptions][filter]")
{
  std::string error;
  const auto filter = mcp::server::parseSubscriptionFilter(mcp::jsonrpc::JsonValue::parse(R"({"toolsListChanged":true,"taskIds":["task-1","task-2"]})"), error);
  REQUIRE(filter.has_value());
  REQUIRE(filter->toolsListChanged);
  REQUIRE(filter->taskIds == std::vector<std::string> {"task-1", "task-2"});

  const auto json = mcp::server::subscriptionFilterToJson(*filter);
  REQUIRE(json["taskIds"].size() == 2);
  REQUIRE(json["taskIds"][1].as<std::string>() == "task-2");

  // Non-array taskIds is rejected
  REQUIRE_FALSE(mcp::server::parseSubscriptionFilter(mcp::jsonrpc::JsonValue::parse(R"({"taskIds":42})"), error).has_value());
}

TEST_CASE("Task notifications deliver only to subscriptions watching the task id", "[subscriptions][registry][tasks]")
{
  mcp::server::SubscriptionRegistry registry;
  auto taskSink = std::make_shared<RecordingSink>();
  auto otherSink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId taskSub {std::int64_t {21}};
  const mcp::jsonrpc::RequestId toolsSub {"tools-only"};

  // taskIds honored when the supported marker is present (server emits task status)
  REQUIRE_FALSE(registry.open(taskSub, makeFilter(false, false, false, {}, {"task-1", "task-2"}), makeSupported(), taskSink, ackOut, {}).has_value());
  REQUIRE_FALSE(registry.open(toolsSub, makeFilter(true, false, false), makeSupported(), otherSink, ackOut, {}).has_value());
  REQUIRE(registry.activate(taskSub));
  REQUIRE(registry.activate(toolsSub));

  const jsoncons::json taskState = jsoncons::json::parse(R"({"taskId":"task-1","status":"working"})");
  REQUIRE(static_cast<std::size_t>(registry.notifyTaskUpdated("task-1", taskState)) == 1);
  REQUIRE(static_cast<std::size_t>(registry.notifyTaskUpdated("task-3", taskState)) == 0);

  REQUIRE(taskSink->messages.size() == 1);
  REQUIRE(notificationMethod(taskSink->messages.front()) == "notifications/tasks");
  const auto params = notificationParams(taskSink->messages.front());
  REQUIRE(params["taskId"].as<std::string>() == "task-1");
  REQUIRE(hasIntegerId(subscriptionIdOf(params), 21));
  REQUIRE(otherSink->messages.empty());
}

TEST_CASE("Task ids are honored after the extension gate", "[subscriptions][registry][tasks]")
{
  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<RecordingSink>();
  std::vector<mcp::jsonrpc::Message> ackOut;

  const mcp::jsonrpc::RequestId id {std::int64_t {22}};
  REQUIRE_FALSE(registry.open(id, makeFilter(false, false, false, {}, {"task-1"}), makeSupported(), sink, ackOut, {}).has_value());

  // Server::openSubscriptionStream performs the tasks-extension capability
  // gate before the registry sees the filter, so accepted task ids are echoed.
  REQUIRE(ackOut.size() == 1);
  const auto ackParams = notificationParams(ackOut.front());
  REQUIRE(ackParams["notifications"].contains("taskIds"));

  REQUIRE(registry.activate(id));
  REQUIRE(static_cast<std::size_t>(registry.notifyTaskUpdated("task-1", jsoncons::json::parse(R"({"taskId":"task-1"})"))) == 1);
  REQUIRE(sink->messages.size() == 1);
}

TEST_CASE("SubscriptionRegistry overflow in pending or activating state ends with an error response and leaves no zombie", "[subscriptions][registry][F1-N-784]")
{
  constexpr std::size_t kOverflowCount = 4097;

  SECTION("Overflow while pending rejects activateIfIdle and answers with an error on activate")
  {
    mcp::server::SubscriptionRegistry registry;
    auto sink = std::make_shared<RecordingSink>();
    std::vector<mcp::jsonrpc::Message> ackOut;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;

    const mcp::jsonrpc::RequestId id {std::int64_t {7841}};
    REQUIRE_FALSE(registry
                    .open(id,
                          makeFilter(true, false, false),
                          makeSupported(),
                          sink,
                          ackOut,
                          [&completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                          {
                            completionCalled = true;
                            completionResponse = resp;
                          })
                    .has_value());

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(registry.notifyToolsListChanged());
    }

    // Must not silently become active or look idle on stream-open.
    REQUIRE_FALSE(registry.activateIfIdle(id));
    REQUIRE_FALSE(registry.activate(id));
    REQUIRE(registry.activeCount() == 0);
    REQUIRE_FALSE(registry.isActive(id));

    REQUIRE(completionCalled);
    REQUIRE(completionResponse.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*completionResponse));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(*completionResponse).id == id);

    REQUIRE(sink->messages.size() == 1);
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(sink->messages.front()));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(sink->messages.front()).id == id);

    // No further deliveries after overflow.
    REQUIRE(registry.notifyToolsListChanged() == 0);
    REQUIRE(sink->messages.size() == 1);
  }

  SECTION("Overflow while activating stops draining and ends with an error response")
  {
    struct GatedOverflowSink final : public mcp::server::SubscriptionSink
    {
      auto write(const mcp::jsonrpc::Message &message) -> bool override
      {
        bool pauseNow = false;
        {
          const std::scoped_lock lock(mutex);
          messages.push_back(message);
          if (!firstEntered)
          {
            firstEntered = true;
            pauseNow = true;
          }
        }
        cv.notify_all();

        if (pauseNow)
        {
          std::unique_lock<std::mutex> lock(mutex);
          cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return released; });
        }
        return true;
      }

      auto waitFirstEntered() -> bool
      {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return firstEntered; });
      }

      auto release() -> void
      {
        {
          const std::scoped_lock lock(mutex);
          released = true;
        }
        cv.notify_all();
      }

      mutable std::mutex mutex;
      std::condition_variable cv;
      bool firstEntered = false;
      bool released = false;
      std::vector<mcp::jsonrpc::Message> messages;
    };

    mcp::server::SubscriptionRegistry registry;
    auto sink = std::make_shared<GatedOverflowSink>();
    struct ReleaseGuard
    {
      std::shared_ptr<GatedOverflowSink> sink;
      ~ReleaseGuard() { sink->release(); }
    } guard {sink};

    std::mutex completionMutex;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;
    std::vector<mcp::jsonrpc::Message> ackOut;

    const mcp::jsonrpc::RequestId id {std::int64_t {7842}};
    REQUIRE_FALSE(registry
                    .open(id,
                          makeFilter(true, false, false),
                          makeSupported(),
                          sink,
                          ackOut,
                          [&completionMutex, &completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                          {
                            const std::scoped_lock lock(completionMutex);
                            completionCalled = true;
                            completionResponse = resp;
                          })
                    .has_value());

    static_cast<void>(registry.notifyToolsListChanged());
    static_cast<void>(registry.notifyToolsListChanged());

    std::future<bool> activateFuture = std::async(std::launch::async, [&registry, id]() -> bool { return registry.activate(id); });
    REQUIRE(sink->waitFirstEntered());

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(registry.notifyToolsListChanged());
    }

    sink->release();
    REQUIRE(activateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    REQUIRE_FALSE(activateFuture.get());

    REQUIRE(registry.activeCount() == 0);
    REQUIRE_FALSE(registry.isActive(id));
    {
      const std::scoped_lock lock(completionMutex);
      REQUIRE(completionCalled);
      REQUIRE(completionResponse.has_value());
      REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*completionResponse));
    }
    {
      const std::scoped_lock lock(sink->mutex);
      REQUIRE_FALSE(sink->messages.empty());
      REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(sink->messages.back()));
      REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(sink->messages.back()).id == id);
    }
    REQUIRE(registry.notifyToolsListChanged() == 0);
  }
}

TEST_CASE("SubscriptionRegistry::close waits for in-progress drain so no buffered notification follows the final response", "[subscriptions][registry][F1-N-786]")
{
  struct DrainGateSink final : public mcp::server::SubscriptionSink
  {
    auto write(const mcp::jsonrpc::Message &message) -> bool override
    {
      bool pauseNow = false;
      {
        const std::scoped_lock lock(mutex);
        messages.push_back(message);
        if (!firstEntered)
        {
          firstEntered = true;
          pauseNow = true;
        }
      }
      cv.notify_all();

      if (pauseNow)
      {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return released; });
      }
      return true;
    }

    auto waitFirstEntered() -> bool
    {
      std::unique_lock<std::mutex> lock(mutex);
      return cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return firstEntered; });
    }

    auto release() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        released = true;
      }
      cv.notify_all();
    }

    mutable std::mutex mutex;
    std::condition_variable cv;
    bool firstEntered = false;
    bool released = false;
    std::vector<mcp::jsonrpc::Message> messages;
  };

  mcp::server::SubscriptionRegistry registry;
  auto sink = std::make_shared<DrainGateSink>();
  struct ReleaseGuard
  {
    std::shared_ptr<DrainGateSink> sink;
    ~ReleaseGuard() { sink->release(); }
  } guard {sink};

  std::vector<mcp::jsonrpc::Message> ackOut;
  const mcp::jsonrpc::RequestId id {std::int64_t {786}};
  REQUIRE_FALSE(registry.open(id, makeFilter(true, false, false), makeSupported(), sink, ackOut, {}).has_value());

  for (int i = 0; i < 5; ++i)
  {
    static_cast<void>(registry.notifyToolsListChanged());
  }

  std::future<bool> activateFuture = std::async(std::launch::async, [&registry, id]() -> bool { return registry.activate(id); });
  REQUIRE(sink->waitFirstEntered());

  std::future<bool> closeFuture = std::async(std::launch::async, [&registry, id]() -> bool { return registry.close(id); });

  // Wait deterministically until close() has marked the entry closed under lock.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {10};
  while (registry.isActive(id) && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::yield();
  }
  REQUIRE_FALSE(registry.isActive(id));

  // While drainPendingKey is still paused inside write(), close() must NOT have
  // written notifications/cancelled or the final response yet.
  {
    const std::scoped_lock lock(sink->mutex);
    REQUIRE(sink->messages.size() == 1);
  }

  sink->release();
  REQUIRE(activateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  REQUIRE(closeFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
  static_cast<void>(activateFuture.get());
  REQUIRE(closeFuture.get());

  const std::scoped_lock lock(sink->mutex);
  REQUIRE(sink->messages.size() >= 3);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(sink->messages.back()));
  REQUIRE(std::get<mcp::jsonrpc::SuccessResponse>(sink->messages.back()).id == id);
  const auto &beforeFinal = sink->messages[sink->messages.size() - 2];
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Notification>(beforeFinal));
  REQUIRE(std::get<mcp::jsonrpc::Notification>(beforeFinal).method == "notifications/cancelled");
}

TEST_CASE("SubscriptionRegistry close and closeAll end overflowed subscriptions with an error instead of normal completion", "[subscriptions][registry][F1-N-922]")
{
  constexpr std::size_t kOverflowCount = 4097;

  auto assertEndedWithOverflowErrorOnly = [](const std::vector<mcp::jsonrpc::Message> &messages,
                                             const mcp::jsonrpc::RequestId &expectedId,
                                             bool completionCalled,
                                             const std::optional<mcp::jsonrpc::Response> &completionResponse) -> void
  {
    REQUIRE(completionCalled);
    REQUIRE(completionResponse.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(*completionResponse));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(*completionResponse).id == expectedId);

    REQUIRE_FALSE(messages.empty());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(messages.back()));
    REQUIRE(std::get<mcp::jsonrpc::ErrorResponse>(messages.back()).id == expectedId);
    for (const mcp::jsonrpc::Message &msg : messages)
    {
      REQUIRE_FALSE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(msg));
      if (std::holds_alternative<mcp::jsonrpc::Notification>(msg))
      {
        REQUIRE(std::get<mcp::jsonrpc::Notification>(msg).method != "notifications/cancelled");
      }
    }
  };

  SECTION("close on overflowed pending subscription emits overflow error response")
  {
    mcp::server::SubscriptionRegistry registry;
    auto sink = std::make_shared<RecordingSink>();
    std::vector<mcp::jsonrpc::Message> ackOut;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;

    const mcp::jsonrpc::RequestId id {std::int64_t {9221}};
    REQUIRE_FALSE(registry
                    .open(id,
                          makeFilter(true, false, false),
                          makeSupported(),
                          sink,
                          ackOut,
                          [&completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                          {
                            completionCalled = true;
                            completionResponse = resp;
                          })
                    .has_value());

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(registry.notifyToolsListChanged());
    }

    REQUIRE(registry.close(id));
    REQUIRE(registry.activeCount() == 0);
    REQUIRE(sink->messages.size() == 1);
    assertEndedWithOverflowErrorOnly(sink->messages, id, completionCalled, completionResponse);
  }

  SECTION("closeAll on overflowed pending subscription emits overflow error response")
  {
    mcp::server::SubscriptionRegistry registry;
    auto sink = std::make_shared<RecordingSink>();
    std::vector<mcp::jsonrpc::Message> ackOut;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;

    const mcp::jsonrpc::RequestId id {std::int64_t {9222}};
    REQUIRE_FALSE(registry
                    .open(id,
                          makeFilter(true, false, false),
                          makeSupported(),
                          sink,
                          ackOut,
                          [&completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                          {
                            completionCalled = true;
                            completionResponse = resp;
                          })
                    .has_value());

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(registry.notifyToolsListChanged());
    }

    REQUIRE(registry.closeAll() == 1);
    REQUIRE(registry.activeCount() == 0);
    REQUIRE(sink->messages.size() == 1);
    assertEndedWithOverflowErrorOnly(sink->messages, id, completionCalled, completionResponse);
  }

  SECTION("close while draining subscription overflows during sink write emits overflow error instead of success")
  {
    struct DrainGateSink final : public mcp::server::SubscriptionSink
    {
      DrainGateSink(mcp::server::SubscriptionRegistry *registryIn, mcp::jsonrpc::RequestId idIn)
        : registry(registryIn)
        , id(std::move(idIn))
      {
      }

      auto write(const mcp::jsonrpc::Message &message) -> bool override
      {
        bool pauseNow = false;
        {
          const std::scoped_lock lock(mutex);
          messages.push_back(message);
          if (!firstEntered)
          {
            firstEntered = true;
            pauseNow = true;
          }
        }
        cv.notify_all();

        if (pauseNow)
        {
          bool shouldClose = false;
          {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return released; });
            shouldClose = triggerCloseOnResume;
          }
          if (shouldClose)
          {
            const bool closedNow = registry->close(id);
            const std::scoped_lock lock(mutex);
            closeReturned = closedNow;
          }
        }
        return true;
      }

      auto waitFirstEntered() -> bool
      {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds {10}, [this]() -> bool { return firstEntered; });
      }

      auto release(bool triggerClose) -> void
      {
        {
          const std::scoped_lock lock(mutex);
          triggerCloseOnResume = triggerClose;
          released = true;
        }
        cv.notify_all();
      }

      mcp::server::SubscriptionRegistry *registry = nullptr;
      mcp::jsonrpc::RequestId id;
      mutable std::mutex mutex;
      std::condition_variable cv;
      bool firstEntered = false;
      bool released = false;
      bool triggerCloseOnResume = false;
      bool closeReturned = false;
      std::vector<mcp::jsonrpc::Message> messages;
    };

    mcp::server::SubscriptionRegistry registry;
    const mcp::jsonrpc::RequestId id {std::int64_t {9223}};
    auto sink = std::make_shared<DrainGateSink>(&registry, id);
    struct ReleaseGuard
    {
      std::shared_ptr<DrainGateSink> sink;
      ~ReleaseGuard() { sink->release(false); }
    } guard {sink};

    std::mutex completionMutex;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;
    std::vector<mcp::jsonrpc::Message> ackOut;
    REQUIRE_FALSE(registry
                    .open(id,
                          makeFilter(true, false, false),
                          makeSupported(),
                          sink,
                          ackOut,
                          [&completionMutex, &completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                          {
                            const std::scoped_lock lock(completionMutex);
                            completionCalled = true;
                            completionResponse = resp;
                          })
                    .has_value());

    static_cast<void>(registry.notifyToolsListChanged());
    static_cast<void>(registry.notifyToolsListChanged());

    std::future<bool> activateFuture = std::async(std::launch::async, [&registry, id]() -> bool { return registry.activate(id); });
    REQUIRE(sink->waitFirstEntered());

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(registry.notifyToolsListChanged());
    }

    sink->release(true);
    REQUIRE(activateFuture.wait_for(std::chrono::seconds {10}) == std::future_status::ready);
    REQUIRE_FALSE(activateFuture.get());
    REQUIRE(registry.activeCount() == 0);

    const std::scoped_lock lock(sink->mutex, completionMutex);
    REQUIRE(sink->closeReturned);
    assertEndedWithOverflowErrorOnly(sink->messages, id, completionCalled, completionResponse);
  }

  SECTION("Server::stop ends an overflowed subscription with an overflow error response")
  {
    mcp::lifecycle::session::ToolsCapability toolsCapability;
    toolsCapability.listChanged = true;
    mcp::server::ServerConfiguration config;
    config.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
    auto server = mcp::server::Server::create(std::move(config));

    auto sink = std::make_shared<RecordingSink>();
    std::vector<mcp::jsonrpc::Message> ackOut;
    bool completionCalled = false;
    std::optional<mcp::jsonrpc::Response> completionResponse;

    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
    meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
    meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
    params["_meta"] = std::move(meta);
    params["notifications"] = mcp::jsonrpc::JsonValue::object();
    params["notifications"]["toolsListChanged"] = true;

    const mcp::jsonrpc::RequestId id {std::int64_t {9224}};
    mcp::jsonrpc::Request listenRequest;
    listenRequest.id = id;
    listenRequest.method = "subscriptions/listen";
    listenRequest.params = std::move(params);

    REQUIRE_FALSE(server
                    ->openSubscriptionStream(mcp::jsonrpc::RequestContext {},
                                             listenRequest,
                                             sink,
                                             ackOut,
                                             [&completionCalled, &completionResponse](const std::optional<mcp::jsonrpc::Response> &resp) -> void
                                             {
                                               completionCalled = true;
                                               completionResponse = resp;
                                             })
                    .has_value());
    REQUIRE(ackOut.size() == 1);

    for (std::size_t i = 0; i < kOverflowCount; ++i)
    {
      static_cast<void>(server->subscriptionRegistry()->notifyToolsListChanged());
    }

    server->stop();
    REQUIRE(server->subscriptionRegistry()->activeCount() == 0);
    REQUIRE(sink->messages.size() == 1);
    assertEndedWithOverflowErrorOnly(sink->messages, id, completionCalled, completionResponse);
  }
}

TEST_CASE("SubscriptionRegistry::activate does not deadlock when re-entered from SubscriptionSink::write on the draining thread", "[subscriptions][registry][F1-P-923]")
{
  struct ReentrantActivateSink final : public mcp::server::SubscriptionSink
  {
    ReentrantActivateSink(mcp::server::SubscriptionRegistry *registryIn, mcp::jsonrpc::RequestId idIn)
      : registry(registryIn)
      , id(std::move(idIn))
    {
    }

    auto write(const mcp::jsonrpc::Message &message) -> bool override
    {
      messages.push_back(message);
      if (!reentered)
      {
        reentered = true;
        nestedActivateReturned = registry->activate(id);
      }
      return true;
    }

    mcp::server::SubscriptionRegistry *registry = nullptr;
    mcp::jsonrpc::RequestId id;
    bool reentered = false;
    bool nestedActivateReturned = true;
    std::vector<mcp::jsonrpc::Message> messages;
  };

  mcp::server::SubscriptionRegistry registry;
  const mcp::jsonrpc::RequestId id {std::int64_t {9231}};
  auto sink = std::make_shared<ReentrantActivateSink>(&registry, id);
  std::vector<mcp::jsonrpc::Message> ackOut;
  REQUIRE_FALSE(registry.open(id, makeFilter(true, false, false), makeSupported(), sink, ackOut, {}).has_value());

  static_cast<void>(registry.notifyToolsListChanged());
  static_cast<void>(registry.notifyToolsListChanged());

  REQUIRE(registry.activate(id));
  REQUIRE(sink->reentered);
  // The re-entered activate defers to the drain in progress: it returns at
  // once (no deadlock) and reports that the entry will become deliverable.
  REQUIRE(sink->nestedActivateReturned);
  REQUIRE(registry.isActive(id));
  REQUIRE(sink->messages.size() == 2);

  REQUIRE(registry.notifyToolsListChanged() == 1);
  REQUIRE(sink->messages.size() == 3);
}
// NOLINTEND(readability-function-cognitive-complexity)

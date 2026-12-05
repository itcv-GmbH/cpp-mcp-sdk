// Regressions for the server subscription rows the T0 audits added to the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A; registry
// tests/extensions/registry/gap_server_subscriptions.json).
//
// Each case asserts the behaviour the plan wants after the fix (section 6).
// A case tagged [cm-prefix] does not pass on today's code.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_registry.hpp>
#include <mcp/server/subscription_sink.hpp>
#include <mcp/util/in_memory_task_store.hpp>

#include "cm_support.hpp"

#if !defined(_WIN32)
#  include <poll.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <mach-o/dyld.h>
#  endif
extern char **environ;  // NOLINT(readability-redundant-declaration) - POSIX: the environment passed to posix_spawn
#endif

// NOLINTBEGIN(readability-function-cognitive-complexity)

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::RequestId;
using mcp::server::SubscriptionRegistry;

/// Bound for an effect that must happen.
constexpr std::chrono::seconds kMustHappen {2};
/// Bound for releasing what a case parked; only reached when a case is already failing.
constexpr std::chrono::seconds kReleaseLimit {10};

auto isNotification(const Message &message, std::string_view method) -> bool
{
  const auto *notification = std::get_if<mcp::jsonrpc::Notification>(&message);
  return notification != nullptr && notification->method == method;
}

auto isSuccessFor(const Message &message, const RequestId &requestId) -> bool
{
  const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&message);
  return success != nullptr && success->id == requestId;
}

auto describe(const std::vector<Message> &messages) -> std::string
{
  std::ostringstream text;
  for (const Message &message : messages)
  {
    text << mcp::jsonrpc::serializeMessage(message) << '\n';
  }
  return text.str();
}

/// Index of the first message matching @p predicate, or messages.size().
auto indexOf(const std::vector<Message> &messages, const std::function<bool(const Message &)> &predicate) -> std::size_t
{
  for (std::size_t index = 0; index < messages.size(); ++index)
  {
    if (predicate(messages[index]))
    {
      return index;
    }
  }
  return messages.size();
}

/// Records every message it is given; any thread.
class RecordingSink final : public mcp::server::SubscriptionSink
{
public:
  auto write(const Message &message) -> bool override
  {
    const std::scoped_lock lock(mutex_);
    messages_.push_back(message);
    return true;
  }

  [[nodiscard]] auto messages() const -> std::vector<Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  mutable std::mutex mutex_;
  std::vector<Message> messages_;
};

/// Records every message; the first message that matches the gate parks its
/// writer until release() (a peer that stopped reading).
class GatedSink final : public mcp::server::SubscriptionSink
{
public:
  explicit GatedSink(std::function<bool(const Message &)> gate)
    : gate_(std::move(gate))
  {
  }

  auto write(const Message &message) -> bool override
  {
    std::unique_lock<std::mutex> lock(mutex_);
    messages_.push_back(message);
    if (parked_ || !gate_(message))
    {
      return true;
    }
    parked_ = true;
    condition_.notify_all();
    static_cast<void>(condition_.wait_for(lock, kReleaseLimit, [this]() -> bool { return released_; }));
    return true;
  }

  [[nodiscard]] auto waitParked(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, limit, [this]() -> bool { return parked_; });
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    condition_.notify_all();
  }

  [[nodiscard]] auto messages() const -> std::vector<Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  std::function<bool(const Message &)> gate_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool parked_ = false;
  bool released_ = false;
  std::vector<Message> messages_;
};

/// Releases a GatedSink when the case leaves, so a failed REQUIRE does not strand a parked writer.
class GateRelease
{
public:
  explicit GateRelease(std::shared_ptr<GatedSink> sink)
    : sink_(std::move(sink))
  {
  }
  GateRelease(const GateRelease &) = delete;
  auto operator=(const GateRelease &) -> GateRelease & = delete;
  GateRelease(GateRelease &&) = delete;
  auto operator=(GateRelease &&) -> GateRelease & = delete;
  ~GateRelease() { sink_->release(); }

private:
  std::shared_ptr<GatedSink> sink_;
};

/// Records every message. Its first write hands `work` to a second thread and
/// waits (bounded) for that thread to finish: a custom sink that delegates its
/// write and waits for the delegate.
class HandOffSink final : public mcp::server::SubscriptionSink
{
public:
  auto setWork(std::function<void()> work) -> void { work_ = std::move(work); }

  auto write(const Message &message) -> bool override
  {
    std::unique_lock<std::mutex> lock(mutex_);
    messages_.push_back(message);
    if (handedOff_)
    {
      return true;
    }
    handedOff_ = true;
    helper_ = std::thread(
      [this]() -> void
      {
        work_();
        {
          const std::scoped_lock helperLock(mutex_);
          helperDone_ = true;
        }
        condition_.notify_all();
      });
    helperDoneDuringWrite_ = condition_.wait_for(lock, kMustHappen, [this]() -> bool { return helperDone_; });
    return true;
  }

  /// True when the delegate finished while the write that waited for it was still in progress.
  [[nodiscard]] auto helperDoneDuringWrite() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return helperDoneDuringWrite_;
  }

  /// Waits (bounded) for the delegate and joins it; false when it is still running.
  [[nodiscard]] auto joinHelper(std::chrono::milliseconds limit) -> bool
  {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (!condition_.wait_for(lock, limit, [this]() -> bool { return helperDone_ || !handedOff_; }))
      {
        return false;
      }
    }
    if (helper_.joinable())
    {
      helper_.join();
    }
    return true;
  }

  [[nodiscard]] auto messages() const -> std::vector<Message>
  {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

private:
  std::function<void()> work_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool handedOff_ = false;
  bool helperDone_ = false;
  bool helperDoneDuringWrite_ = false;
  std::thread helper_;
  std::vector<Message> messages_;
};

/// Counts completion invocations; the callback owns the counter (shared_ptr copy).
auto countingCompletion(const std::shared_ptr<std::atomic<int>> &counter) -> SubscriptionRegistry::Completion
{
  return [counter](const std::optional<mcp::jsonrpc::Response> &) -> void { counter->fetch_add(1); };
}

auto toolsFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  return filter;
}

auto promptsFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.promptsListChanged = true;
  return filter;
}

auto supportedFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  filter.promptsListChanged = true;
  return filter;
}

/// A 2026-07-28 `subscriptions/listen` request opting in to tools/list_changed.
auto makeListenRequest(const RequestId &requestId) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = requestId;
  request.method = std::string(mcp::server::kSubscriptionsListenMethod);
  request.params = JsonValue::object();
  (*request.params)["_meta"] = JsonValue::object();
  (*request.params)["_meta"][std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  (*request.params)["_meta"][std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  (*request.params)["notifications"] = JsonValue::object();
  (*request.params)["notifications"]["toolsListChanged"] = true;
  return request;
}

auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability tools;
  tools.listChanged = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("gap-server-subscriptions", "1.0.0");
  return mcp::server::Server::create(std::move(configuration));
}

/// Legacy (2025-11-25) initialize handshake, so outbound requests pass the lifecycle gate.
auto initialize(mcp::server::Server &server) -> void
{
  mcp::jsonrpc::Request request;
  request.id = std::int64_t {1};
  request.method = "initialize";
  request.params = JsonValue::object();
  (*request.params)["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  (*request.params)["capabilities"] = JsonValue::object();
  (*request.params)["clientInfo"] = JsonValue::object();
  (*request.params)["clientInfo"]["name"] = "gap-server-subscriptions-client";
  (*request.params)["clientInfo"]["version"] = "1.0.0";
  const mcp::jsonrpc::Response response = server.handleRequest({}, request).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification({}, initialized);
}

struct OpenResult
{
  std::optional<mcp::jsonrpc::Response> error;
  std::vector<Message> ack;
};

/// Opens a listen the way the stdio runner does (openSubscriptionStream; the ack is the caller's to write).
auto openListen(mcp::server::Server &server, const RequestId &requestId, const std::shared_ptr<mcp::server::SubscriptionSink> &sink, SubscriptionRegistry::Completion completion)
  -> OpenResult
{
  OpenResult result;
  result.error = server.openSubscriptionStream({}, makeListenRequest(requestId), sink, result.ack, std::move(completion));
  return result;
}

/// Writes the ack and activates, as StdioServerRunner::Impl::handleListenRequest does after a successful open.
auto deliverAckAndActivate(mcp::server::Server &server, const RequestId &requestId, const OpenResult &opened, mcp::server::SubscriptionSink &sink) -> void
{
  for (const Message &ack : opened.ack)
  {
    static_cast<void>(sink.write(ack));
  }
  static_cast<void>(server.subscriptionRegistry()->activate(requestId));
}

auto isCancelledNotification(const Message &message) -> bool
{
  return isNotification(message, mcp::server::kCancelledNotificationMethod);
}

auto readFile(const std::filesystem::path &path) -> std::string
{
  std::ifstream input(path, std::ios::binary);
  REQUIRE(input.good());
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// The text of the documentation comment directly above @p declaration, with the
/// comment markers removed and every run of whitespace collapsed to one space.
auto docCommentBefore(const std::string &source, std::string_view declaration) -> std::string
{
  const std::size_t declarationAt = source.find(declaration);
  REQUIRE(declarationAt != std::string::npos);
  const std::size_t end = source.rfind("*/", declarationAt);
  REQUIRE(end != std::string::npos);
  const std::size_t begin = source.rfind("/**", end);
  REQUIRE(begin != std::string::npos);

  std::istringstream lines(source.substr(begin + 3, end - begin - 3));
  std::string normalized;
  std::string line;
  while (std::getline(lines, line))
  {
    std::size_t first = line.find_first_not_of(" \t");
    if (first != std::string::npos && line[first] == '*')
    {
      ++first;
    }
    std::istringstream words(first == std::string::npos ? std::string() : line.substr(first));
    std::string word;
    while (words >> word)
    {
      if (!normalized.empty())
      {
        normalized += ' ';
      }
      normalized += word;
    }
  }
  return normalized;
}

}  // namespace

// ---------------------------------------------------------------------------
// G-35: a Server never passes notifications/cancelled to its Router.
// Plan: an inbound notifications/cancelled reaches the Router like every other
// notification (inbound cancel marking, user handlers for the method), as well
// as the subscription registry.
// ---------------------------------------------------------------------------

TEST_CASE("server: a notifications/cancelled reaches the handler registered for that method", "[concurrency][gap][cm-prefix][GAP-P-801]")
{
  const std::shared_ptr<mcp::server::Server> server = makeServer();
  initialize(*server);

  struct Received
  {
    std::mutex mutex;
    std::promise<JsonValue> requestId;
    bool set = false;
  };
  const auto received = std::make_shared<Received>();
  server->registerNotificationHandler(std::string(mcp::server::kCancelledNotificationMethod),
                                      [received](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
                                      {
                                        const std::scoped_lock lock(received->mutex);
                                        if (!received->set && notification.params.has_value())
                                        {
                                          received->set = true;
                                          received->requestId.set_value((*notification.params)["requestId"]);
                                        }
                                      });
  std::future<JsonValue> handlerSaw = received->requestId.get_future();

  // A cancel for an inbound request id that is not a subscription.
  mcp::jsonrpc::Notification cancelled;
  cancelled.method = std::string(mcp::server::kCancelledNotificationMethod);
  cancelled.params = JsonValue::object();
  (*cancelled.params)["requestId"] = std::int64_t {41};
  server->handleNotification({}, cancelled);

  REQUIRE(handlerSaw.wait_for(kMustHappen) == std::future_status::ready);
  const JsonValue requestId = handlerSaw.get();
  CHECK(requestId.is_int64());
  CHECK(requestId.as<std::int64_t>() == 41);
  server->stop();
}

// ---------------------------------------------------------------------------
// G-38: Server::stop stalls in closeAll behind a blocked sink write.
// Plan (6.5): stop() closes the scope and cancels every pending operation
// before it waits; a write that is in progress does not hold back the
// cancellation of the other operations (outbound requests, tasks).
// ---------------------------------------------------------------------------

TEST_CASE("server: stop releases a pending outbound request while a subscription sink write is blocked", "[concurrency][gap][cm-prefix][GAP-P-802]")
{
  const std::shared_ptr<mcp::server::Server> server = makeServer();
  server->setOutboundMessageSender([](const mcp::jsonrpc::RequestContext &, Message) -> void {});
  initialize(*server);

  // The peer stops reading: the first notifications/cancelled written to the stream blocks.
  const auto sink = std::make_shared<GatedSink>(isCancelledNotification);
  const GateRelease gateRelease {sink};
  const RequestId listenId {std::int64_t {11}};
  const auto completions = std::make_shared<std::atomic<int>>(0);
  const OpenResult opened = openListen(*server, listenId, sink, countingCompletion(completions));
  REQUIRE_FALSE(opened.error.has_value());
  deliverAckAndActivate(*server, listenId, opened, *sink);

  mcp::jsonrpc::Request ping;
  ping.id = std::string("gap-ping-802");
  ping.method = "ping";
  std::future<mcp::jsonrpc::Response> pingAnswer = server->sendRequest({}, std::move(ping));
  REQUIRE(pingAnswer.wait_for(std::chrono::seconds {0}) == std::future_status::timeout);

  std::future<void> stopped = std::async(std::launch::async, [server]() -> void { server->stop(); });
  REQUIRE(sink->waitParked(kMustHappen));

  // stop() is parked in the subscription write; the outbound request must still be cancelled.
  const bool releasedWhileBlocked = pingAnswer.wait_for(kMustHappen) == std::future_status::ready;
  CHECK(releasedWhileBlocked);

  sink->release();
  REQUIRE(stopped.wait_for(kReleaseLimit) == std::future_status::ready);
  stopped.get();
  REQUIRE(pingAnswer.wait_for(kReleaseLimit) == std::future_status::ready);
  CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pingAnswer.get()));
  CHECK(completions->load() == 1);
}

// ---------------------------------------------------------------------------
// G-39: the registry has no stopped state.
// Plan (6.5, 6.6): after stop() no new operation starts; a request that comes
// in after close() is refused before anything is written. When stop() returns,
// no subscription is left open, and every completion has run exactly once.
// ---------------------------------------------------------------------------

TEST_CASE("server: a listen opened after stop registers no subscription", "[concurrency][gap][cm-prefix][GAP-N-801]")
{
  const std::shared_ptr<mcp::server::Server> server = makeServer();
  server->stop();

  const auto sink = std::make_shared<RecordingSink>();
  const RequestId listenId {std::int64_t {21}};
  const auto completions = std::make_shared<std::atomic<int>>(0);
  const OpenResult opened = openListen(*server, listenId, sink, countingCompletion(completions));

  CHECK(opened.error.has_value());
  CHECK(opened.ack.empty());
  CHECK(server->subscriptionRegistry()->activeCount() == 0);
}

TEST_CASE("server: a listen opened while stop is closing subscriptions is not left open", "[concurrency][gap][cm-prefix][GAP-N-802]")
{
  const std::shared_ptr<mcp::server::Server> server = makeServer();

  // Subscription A: its graceful close parks stop() inside closeAll.
  const auto sinkA = std::make_shared<GatedSink>(isCancelledNotification);
  const GateRelease gateRelease {sinkA};
  const RequestId idA {std::int64_t {31}};
  const auto completionsA = std::make_shared<std::atomic<int>>(0);
  const OpenResult openedA = openListen(*server, idA, sinkA, countingCompletion(completionsA));
  REQUIRE_FALSE(openedA.error.has_value());
  deliverAckAndActivate(*server, idA, openedA, *sinkA);

  std::future<void> stopped = std::async(std::launch::async, [server]() -> void { server->stop(); });
  REQUIRE(sinkA->waitParked(kMustHappen));

  // Subscription B arrives while stop() is closing A.
  const auto sinkB = std::make_shared<RecordingSink>();
  const RequestId idB {std::int64_t {32}};
  const auto completionsB = std::make_shared<std::atomic<int>>(0);
  const OpenResult openedB = openListen(*server, idB, sinkB, countingCompletion(completionsB));
  if (!openedB.error.has_value())
  {
    deliverAckAndActivate(*server, idB, openedB, *sinkB);
  }

  sinkA->release();
  REQUIRE(stopped.wait_for(kReleaseLimit) == std::future_status::ready);
  stopped.get();

  INFO("B opened: " << (openedB.error.has_value() ? "refused" : "yes") << "\nB stream:\n" << describe(sinkB->messages()));
  CHECK(server->subscriptionRegistry()->activeCount() == 0);
  CHECK(completionsB->load() == (openedB.error.has_value() ? 0 : 1));
  CHECK(completionsA->load() == 1);
}

TEST_CASE("registry: destroying the registry completes each open subscription exactly once", "[concurrency][gap][cm-prefix][GAP-P-803]")
{
  auto registry = std::make_unique<SubscriptionRegistry>();
  const auto completions = std::make_shared<std::atomic<int>>(0);

  std::vector<Message> ack;
  const RequestId pendingId {std::int64_t {33}};
  REQUIRE_FALSE(registry->open(pendingId, toolsFilter(), supportedFilter(), std::make_shared<RecordingSink>(), ack, countingCompletion(completions)).has_value());
  const RequestId activeId {std::int64_t {34}};
  REQUIRE_FALSE(registry->open(activeId, toolsFilter(), supportedFilter(), std::make_shared<RecordingSink>(), ack, countingCompletion(completions)).has_value());
  REQUIRE(registry->activate(activeId));

  registry.reset();

  CHECK(completions->load() == 2);
}

// ---------------------------------------------------------------------------
// G-40: close() is not ordered against deliveries already in flight.
// Plan (6.4, 6.8): stream bookkeeping and output are serialised on the
// session's strand. On one subscription stream the ack comes first and the
// final response comes last; nothing for that subscription follows it.
// ---------------------------------------------------------------------------

TEST_CASE("registry: a notification snapshotted before close is not written after the final response", "[concurrency][gap][cm-prefix][GAP-N-803]")
{
  SubscriptionRegistry registry;

  // Subscription 1 is ordered first in the fan-out; its write parks the notifying thread.
  const auto sinkFirst = std::make_shared<GatedSink>([](const Message &message) -> bool { return isNotification(message, mcp::server::kToolsListChangedNotificationMethod); });
  const GateRelease gateRelease {sinkFirst};
  const auto sinkSecond = std::make_shared<RecordingSink>();
  const RequestId firstId {std::int64_t {1}};
  const RequestId secondId {std::int64_t {2}};
  const auto completions = std::make_shared<std::atomic<int>>(0);
  std::vector<Message> ack;
  REQUIRE_FALSE(registry.open(firstId, toolsFilter(), supportedFilter(), sinkFirst, ack, countingCompletion(completions)).has_value());
  REQUIRE_FALSE(registry.open(secondId, toolsFilter(), supportedFilter(), sinkSecond, ack, countingCompletion(completions)).has_value());
  REQUIRE(registry.activate(firstId));
  REQUIRE(registry.activate(secondId));

  // The notifier has taken its snapshot (both subscriptions) and is writing to the first.
  std::future<std::size_t> notified = std::async(std::launch::async, [&registry]() -> std::size_t { return registry.notifyToolsListChanged(); });
  REQUIRE(sinkFirst->waitParked(kMustHappen));

  // Subscription 2 is closed meanwhile: cancelled, then the final response.
  REQUIRE(registry.close(secondId));

  sinkFirst->release();
  REQUIRE(notified.wait_for(kReleaseLimit) == std::future_status::ready);
  static_cast<void>(notified.get());

  const std::vector<Message> stream = sinkSecond->messages();
  INFO("subscription 2 stream:\n" << describe(stream));
  const std::size_t finalAt = indexOf(stream, [&secondId](const Message &message) -> bool { return isSuccessFor(message, secondId); });
  REQUIRE(finalAt < stream.size());
  CHECK(finalAt + 1 == stream.size());
}

TEST_CASE("server: stop between open and the ack write does not put the final response ahead of the ack", "[concurrency][gap][cm-prefix][GAP-N-804]")
{
  const std::shared_ptr<mcp::server::Server> server = makeServer();
  const auto sink = std::make_shared<RecordingSink>();
  const RequestId listenId {std::int64_t {41}};
  const auto completions = std::make_shared<std::atomic<int>>(0);

  // The input loop has opened the listen (StdioServerRunner: openSubscriptionStream) ...
  const OpenResult opened = openListen(*server, listenId, sink, countingCompletion(completions));
  REQUIRE_FALSE(opened.error.has_value());
  REQUIRE(opened.ack.size() == 1);

  // ... another thread stops the server before the input loop writes the ack ...
  std::thread stopper([server]() -> void { server->stop(); });
  stopper.join();

  // ... and the input loop then writes the ack and activates.
  deliverAckAndActivate(*server, listenId, opened, *sink);

  const std::vector<Message> stream = sink->messages();
  INFO("stream:\n" << describe(stream));
  const std::size_t ackAt = indexOf(stream, [](const Message &message) -> bool { return isNotification(message, mcp::server::kSubscriptionsAcknowledgedNotificationMethod); });
  const std::size_t finalAt = indexOf(stream, [&listenId](const Message &message) -> bool { return isSuccessFor(message, listenId); });
  REQUIRE(ackAt < stream.size());
  CHECK(ackAt == 0);
  CHECK((finalAt == stream.size() || finalAt > ackAt));
}

// ---------------------------------------------------------------------------
// G-42: the registry decides drain re-entrancy by thread id.
// Plan (M2, M4, 6.5): registry state lives on the strand and user code (a
// custom sink) runs off it; close and activate are legal from every thread and
// do not wait for a user write that is in progress.
// ---------------------------------------------------------------------------

TEST_CASE("registry: close called from a thread a sink write waits on returns while that write is in progress", "[concurrency][gap][cm-prefix][GAP-P-804]")
{
  SubscriptionRegistry registry;
  const auto sink = std::make_shared<HandOffSink>();
  const RequestId listenId {std::int64_t {42}};
  const auto completions = std::make_shared<std::atomic<int>>(0);
  std::vector<Message> ack;
  REQUIRE_FALSE(registry.open(listenId, toolsFilter(), supportedFilter(), sink, ack, countingCompletion(completions)).has_value());
  // One notification is buffered, so activate() drains it through the sink.
  static_cast<void>(registry.notifyToolsListChanged());

  const auto closed = std::make_shared<std::atomic<bool>>(false);
  sink->setWork([&registry, listenId, closed]() -> void { closed->store(registry.close(listenId)); });

  const bool activateReturned = cm_support::completesWithin(kReleaseLimit, [&registry, listenId]() -> void { static_cast<void>(registry.activate(listenId)); });
  if (!activateReturned)
  {
    cm_support::failAndAbandon("GAP-P-804: activate() did not return after the sink write gave up waiting");
  }
  if (!sink->joinHelper(kReleaseLimit))
  {
    cm_support::failAndAbandon("GAP-P-804: close() on the delegate thread did not return after the drain ended");
  }

  CHECK(sink->helperDoneDuringWrite());
  CHECK(closed->load());
  CHECK(completions->load() == 1);

  const std::vector<Message> stream = sink->messages();
  INFO("stream:\n" << describe(stream));
  REQUIRE(stream.size() == 3);
  CHECK(isNotification(stream[0], mcp::server::kToolsListChangedNotificationMethod));
  CHECK(isCancelledNotification(stream[1]));
  CHECK(isSuccessFor(stream[2], listenId));
}

TEST_CASE("registry: activate called from a thread a sink write waits on returns while that write is in progress", "[concurrency][gap][cm-prefix][GAP-P-805]")
{
  SubscriptionRegistry registry;
  const auto sink = std::make_shared<HandOffSink>();
  const RequestId listenId {std::int64_t {43}};
  const auto completions = std::make_shared<std::atomic<int>>(0);
  std::vector<Message> ack;
  REQUIRE_FALSE(registry.open(listenId, toolsFilter(), supportedFilter(), sink, ack, countingCompletion(completions)).has_value());
  static_cast<void>(registry.notifyToolsListChanged());

  const auto activated = std::make_shared<std::atomic<bool>>(false);
  sink->setWork([&registry, listenId, activated]() -> void { activated->store(registry.activate(listenId)); });

  const bool activateReturned = cm_support::completesWithin(kReleaseLimit, [&registry, listenId]() -> void { static_cast<void>(registry.activate(listenId)); });
  if (!activateReturned)
  {
    cm_support::failAndAbandon("GAP-P-805: activate() did not return after the sink write gave up waiting");
  }
  if (!sink->joinHelper(kReleaseLimit))
  {
    cm_support::failAndAbandon("GAP-P-805: activate() on the delegate thread did not return after the drain ended");
  }

  CHECK(sink->helperDoneDuringWrite());
  CHECK(activated->load());
  CHECK(registry.isActive(listenId));

  static_cast<void>(registry.notifyToolsListChanged());
  const std::vector<Message> stream = sink->messages();
  INFO("stream:\n" << describe(stream));
  REQUIRE(stream.size() == 2);
  CHECK(isNotification(stream[0], mcp::server::kToolsListChangedNotificationMethod));
  CHECK(isNotification(stream[1], mcp::server::kToolsListChangedNotificationMethod));
  CHECK(completions->load() == 0);
  REQUIRE(registry.close(listenId));
}

// ---------------------------------------------------------------------------
// G-44 (SubscriptionRegistry half): the class documentation lost text and
// contains a sentence fragment. The fact the lost text stated: notifications
// reach only the subscriptions that opted in to them, stamped with
// io.modelcontextprotocol/subscriptionId in params._meta.
// ---------------------------------------------------------------------------

TEST_CASE("registry: the SubscriptionRegistry class documentation has no sentence fragment", "[concurrency][gap][cm-prefix][GAP-N-805]")
{
  const std::string header = readFile(std::filesystem::path(MCP_TEST_SOURCE_ROOT) / "include" / "mcp" / "server" / "subscription_registry.hpp");
  const std::string doc = docCommentBefore(header, "class MCP_SDK_EXPORT SubscriptionRegistry");
  INFO("class documentation: " << doc);

  // The behaviour the lost sentence described.
  SubscriptionRegistry registry;
  const auto toolsSink = std::make_shared<RecordingSink>();
  const auto promptsSink = std::make_shared<RecordingSink>();
  const RequestId toolsId {std::int64_t {51}};
  const RequestId promptsId {std::int64_t {52}};
  std::vector<Message> ack;
  REQUIRE_FALSE(registry.open(toolsId, toolsFilter(), supportedFilter(), toolsSink, ack, {}).has_value());
  REQUIRE_FALSE(registry.open(promptsId, promptsFilter(), supportedFilter(), promptsSink, ack, {}).has_value());
  REQUIRE(registry.activate(toolsId));
  REQUIRE(registry.activate(promptsId));
  static_cast<void>(registry.notifyToolsListChanged());

  const std::vector<Message> toolsStream = toolsSink->messages();
  REQUIRE(toolsStream.size() == 1);
  REQUIRE(isNotification(toolsStream[0], mcp::server::kToolsListChangedNotificationMethod));
  const JsonValue &params = *std::get<mcp::jsonrpc::Notification>(toolsStream[0]).params;
  REQUIRE(params.contains("_meta"));
  REQUIRE(params["_meta"].contains(mcp::server::kSubscriptionIdMetaKey));
  CHECK(params["_meta"][mcp::server::kSubscriptionIdMetaKey].as<std::int64_t>() == 51);
  CHECK(promptsSink->messages().empty());

  // The stale text: a sentence that starts in the middle ("... deliverable. explicitly opted in to, ...").
  CHECK(doc.find(". explicitly opted in to") == std::string::npos);
}

// ---------------------------------------------------------------------------
// G-71: the process-wide compiled-schema cache is a function-local static that
// static destruction destroys while SDK threads may still validate.
// Plan (6.2): threads belong to the Runtime and the process default is joined
// at exit; no SDK thread runs against an object static destruction has already
// destroyed. A validation that an SDK task worker performs while the process
// exits still validates.
//
// The case runs this executable again with the hidden child case below. The
// child registers an atexit handler before anything compiles a schema, so the
// handler runs after the cache's destructor ([basic.start.term]/3). It leaves
// the task worker of a never-destroyed Server parked in its tool handler and
// returns from the case; the process exits. The handler releases the worker,
// which validates the tool's structured output against the tool's output
// schema, and reports what the task store recorded. The worker's own wait has
// a fallback bound only so that a fix that joins the worker at exit does not
// hang; today the handler releases it long before that bound.
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
namespace
{

constexpr std::string_view kChildValidated = "GAP-P-806-CHILD: validated";

/// State of the child process. Deliberately never destroyed: it must outlive static destruction.
struct ExitValidationState
{
  std::mutex mutex;
  std::condition_variable condition;
  bool setupComplete = false;
  bool handlerEntered = false;
  bool released = false;
  std::string reported;
  std::shared_ptr<mcp::util::InMemoryTaskStore> store;
  std::shared_ptr<mcp::server::Server> server;
  std::string taskId;
};

ExitValidationState *exitValidationState = nullptr;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - leaked on purpose, see above

auto writeStderr(std::string_view text) -> void
{
  // The result is read only because glibc marks write() warn_unused_result; a failed write at process exit cannot be reported anywhere.
  if (::write(STDERR_FILENO, text.data(), text.size()) < 0)
  {
    return;
  }
}

/// atexit handler of the child; registered before the cache exists, so it runs after the cache's destructor.
auto releaseWorkerAndReport() -> void
{
  ExitValidationState &state = *exitValidationState;
  {
    const std::scoped_lock lock(state.mutex);
    if (!state.setupComplete)
    {
      writeStderr("GAP-P-806-CHILD: setup did not complete\n");
      std::_Exit(4);
    }
    state.released = true;
  }
  state.condition.notify_all();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
  mcp::util::TaskRecordResult record;
  while (true)
  {
    record = state.store->getTask(state.taskId, std::nullopt);
    if ((record.error == mcp::util::TaskStoreError::kNone && mcp::util::isTerminalTaskStatus(record.task.status)) || std::chrono::steady_clock::now() >= deadline)
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
  }

  const bool completed = record.error == mcp::util::TaskStoreError::kNone && record.task.status == mcp::util::TaskStatus::kCompleted && record.task.result.has_value();
  const bool validated = completed && record.task.result->contains("structuredContent") && (*record.task.result)["structuredContent"].contains("answer")
    && (*record.task.result)["structuredContent"]["answer"].as<std::int64_t>() == 42 && !(record.task.result->contains("isError") && (*record.task.result)["isError"].as<bool>());
  if (validated)
  {
    writeStderr(std::string(kChildValidated) + "\n");
    std::_Exit(0);
  }

  std::string details = "GAP-P-806-CHILD: not validated; task status ";
  details += record.error == mcp::util::TaskStoreError::kNone ? std::string(mcp::util::toString(record.task.status)) : std::string("unknown");
  if (record.task.result.has_value())
  {
    std::string result;
    record.task.result->dump(result);
    details += "; result " + result;
  }
  {
    const std::scoped_lock lock(state.mutex);
    details += "; reported errors: [" + state.reported + "]\n";
  }
  writeStderr(details);
  std::_Exit(3);
}

auto currentExecutablePath() -> std::string
{
#  if defined(__APPLE__)
  std::uint32_t size = 0;
  static_cast<void>(_NSGetExecutablePath(nullptr, &size));
  std::string path(size, '\0');
  REQUIRE(_NSGetExecutablePath(path.data(), &size) == 0);
  path.resize(std::strlen(path.c_str()));
  return path;
#  else
  std::error_code error;
  const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
  REQUIRE_FALSE(error);
  return path.string();
#  endif
}

struct ChildOutcome
{
  bool finished = false;
  int status = 0;
  std::string output;
};

/// Runs `executable filter` with stdout and stderr captured; kills it after @p limit.
auto runChild(const std::string &executable, const std::string &filter, std::chrono::seconds limit) -> ChildOutcome
{
  std::array<int, 2> pipeEnds {-1, -1};
  REQUIRE(::pipe(pipeEnds.data()) == 0);
  posix_spawn_file_actions_t actions;
  REQUIRE(posix_spawn_file_actions_init(&actions) == 0);
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDOUT_FILENO));
  static_cast<void>(posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDERR_FILENO));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[0]));
  static_cast<void>(posix_spawn_file_actions_addclose(&actions, pipeEnds[1]));

  std::string program = executable;
  std::string argument = filter;
  std::array<char *, 3> argv {program.data(), argument.data(), nullptr};
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  static_cast<void>(posix_spawn_file_actions_destroy(&actions));
  static_cast<void>(::close(pipeEnds[1]));
  if (spawned != 0)
  {
    static_cast<void>(::close(pipeEnds[0]));
  }
  REQUIRE(spawned == 0);

  ChildOutcome outcome;
  const auto deadline = std::chrono::steady_clock::now() + limit;
  std::array<char, 4096> buffer {};
  while (std::chrono::steady_clock::now() < deadline)
  {
    pollfd readable {pipeEnds[0], POLLIN, 0};
    if (::poll(&readable, 1, 100) <= 0)
    {
      continue;
    }
    const ssize_t count = ::read(pipeEnds[0], buffer.data(), buffer.size());
    if (count <= 0)
    {
      break;
    }
    outcome.output.append(buffer.data(), static_cast<std::size_t>(count));
  }
  static_cast<void>(::close(pipeEnds[0]));

  while (true)
  {
    const pid_t waited = ::waitpid(pid, &outcome.status, WNOHANG);
    if (waited == pid)
    {
      outcome.finished = true;
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline)
    {
      static_cast<void>(::kill(pid, SIGKILL));
      static_cast<void>(::waitpid(pid, &outcome.status, 0));
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
  }
  return outcome;
}

}  // namespace

// Child process of GAP-P-806; hidden, it runs only when GAP-P-806 selects it.
TEST_CASE("schema: exit validation child process of GAP-P-806", "[.][gap-exit-validation-child]")
{
  exitValidationState = new ExitValidationState();  // NOLINT(cppcoreguidelines-owning-memory) - outlives static destruction on purpose
  // Before anything compiles a schema: the handler then runs after the cache's destructor.
  REQUIRE(std::atexit(&releaseWorkerAndReport) == 0);
  ExitValidationState &state = *exitValidationState;
  state.store = std::make_shared<mcp::util::InMemoryTaskStore>();

  mcp::lifecycle::session::ToolsCapability tools;
  mcp::lifecycle::session::TasksCapability tasks;
  tasks.list = true;
  tasks.cancel = true;
  tasks.toolsCall = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("gap-exit-validation", "1.0.0");
  configuration.taskStore = state.store;
  configuration.sessionOptions.errorReporter = [](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(exitValidationState->mutex);
    exitValidationState->reported += std::string(event.component()) + ": " + std::string(event.message()) + "; ";
  };
  state.server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition definition;
  definition.name = "gap-exit-validation";
  definition.description = "Validates its structured output while the process exits";
  definition.inputSchema = JsonValue::object();
  definition.inputSchema["type"] = "object";
  JsonValue outputSchema = JsonValue::object();
  outputSchema["type"] = "object";
  outputSchema["properties"] = JsonValue::object();
  outputSchema["properties"]["answer"] = JsonValue::object();
  outputSchema["properties"]["answer"]["type"] = "integer";
  outputSchema["required"] = JsonValue::array();
  outputSchema["required"].push_back("answer");
  definition.outputSchema = std::move(outputSchema);
  definition.execution = JsonValue::object();
  (*definition.execution)["taskSupport"] = "optional";
  state.server->registerTool(std::move(definition),
                             [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               ExitValidationState &worker = *exitValidationState;
                               {
                                 std::unique_lock<std::mutex> lock(worker.mutex);
                                 worker.handlerEntered = true;
                                 worker.condition.notify_all();
                                 static_cast<void>(worker.condition.wait_for(lock, std::chrono::seconds {5}, [&worker]() -> bool { return worker.released; }));
                               }
                               mcp::server::CallToolResult result = mcp::server::CallToolResult::text("answer");
                               result.structuredContent = JsonValue::object();
                               (*result.structuredContent)["answer"] = std::int64_t {42};
                               return result;
                             });
  initialize(*state.server);

  mcp::jsonrpc::Request call;
  call.id = std::int64_t {806};
  call.method = "tools/call";
  call.params = JsonValue::object();
  (*call.params)["name"] = "gap-exit-validation";
  (*call.params)["arguments"] = JsonValue::object();
  (*call.params)["task"] = JsonValue::object();
  (*call.params)["task"]["ttl"] = std::int64_t {60000};
  const mcp::jsonrpc::Response created = state.server->handleRequest({}, call).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(created));
  const std::string taskId = std::get<mcp::jsonrpc::SuccessResponse>(created).result["task"]["taskId"].as<std::string>();

  std::unique_lock<std::mutex> lock(state.mutex);
  REQUIRE(state.condition.wait_for(lock, kMustHappen, [&state]() -> bool { return state.handlerEntered; }));
  state.taskId = taskId;
  state.setupComplete = true;
  // The case returns with the worker parked; Catch2's main returns and the process exits.
}
#endif

TEST_CASE("schema: an SDK task worker that validates its output while the process exits still validates it", "[concurrency][gap][cm-prefix][GAP-P-806]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  const ChildOutcome child = runChild(currentExecutablePath(), "[gap-exit-validation-child]", std::chrono::seconds {60});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK(WIFEXITED(child.status));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
  CHECK(child.output.find(kChildValidated) != std::string::npos);
#endif
}

// NOLINTEND(readability-function-cognitive-complexity)

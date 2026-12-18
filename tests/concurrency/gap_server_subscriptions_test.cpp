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

#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/validator.hpp>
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

TEST_CASE("server: a notifications/cancelled reaches the handler registered for that method", "[concurrency][gap][GAP-P-801]")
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

TEST_CASE("server: stop releases a pending outbound request while a subscription sink write is blocked", "[concurrency][gap][GAP-P-802]")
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

TEST_CASE("server: a listen opened after stop registers no subscription", "[concurrency][gap][GAP-N-801]")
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

TEST_CASE("server: a listen opened while stop is closing subscriptions is not left open", "[concurrency][gap][GAP-N-802]")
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

TEST_CASE("registry: destroying the registry completes each open subscription exactly once", "[concurrency][gap][GAP-P-803]")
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

TEST_CASE("registry: a notification snapshotted before close is not written after the final response", "[concurrency][gap][GAP-N-803]")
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

TEST_CASE("server: stop between open and the ack write does not put the final response ahead of the ack", "[concurrency][gap][GAP-N-804]")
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

TEST_CASE("registry: close called from a thread a sink write waits on returns while that write is in progress", "[concurrency][gap][GAP-P-804]")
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

TEST_CASE("registry: activate called from a thread a sink write waits on returns while that write is in progress", "[concurrency][gap][GAP-P-805]")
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
// The process-wide compiled-schema cache outlives every thread that can
// validate: a validation that an SDK task worker performs while the process
// exits still validates.
//
// The case runs this executable again with the hidden child case below. The
// child registers an atexit handler before it creates a Server or compiles a
// schema, so every static object those create is destroyed before the handler
// runs ([basic.start.term]). It leaves the task worker of a never-destroyed
// Server parked in its tool handler and returns from the case; the process
// exits. The worker validates the tool's structured output against the tool's
// output schema during exit: either static destruction joins it and its own
// wait ends at its bound, or the handler releases it. The handler reports what
// the task store recorded.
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

/// atexit handler of the child; registered before the Server and the schema cache exist, so it runs after every static object they create is destroyed.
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
  // Before anything creates the Server or compiles a schema: the handler then runs after every static object they create is destroyed.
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

TEST_CASE("schema: an SDK task worker that validates its output while the process exits still validates it", "[concurrency][gap][GAP-P-806]")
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

// ---------------------------------------------------------------------------
// The statics a schema compile reads and the process-wide validators outlive
// the shared runtime's workers: a task worker that, while the process exits,
// parses a request whose schema nothing compiled before gets correct results.
//
// The child process obtains the shared runtime first and registers its atexit
// handler next, so the handler runs before the runtime's holder is destroyed
// and after every static object created later is destroyed
// ([basic.start.term]). The child then parses one message, which creates the
// process-wide validator of the legacy MCP schema; the compiled schema of
// completion/complete does not exist yet. It also compiles the first schema
// with a plain-name fragment reference and the first schema whose compile fails
// with a conversion error: the schema library's statics that these read must
// exist since before the handler was registered. The handler releases a task
// worker of the shared runtime parked in its tool handler; the worker parses a
// valid and an invalid completion/complete request, which compiles that schema
// and validates with that validator, compiles another schema with a plain-name
// fragment and the failing schema again, and reports what it saw.
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
namespace
{

constexpr std::string_view kExitCompileChildValidated = "EXIT-COMPILE-CHILD: validated";

/// State of the child process. Deliberately never destroyed: it must outlive static destruction.
struct ExitCompileState
{
  std::mutex mutex;
  std::condition_variable condition;
  bool setupComplete = false;
  bool handlerEntered = false;
  bool released = false;
  bool workerDone = false;
  /// The diagnostic of the compile of nonArrayRequiredSchema() before exit.
  std::string conversionDiagnostic;
  /// Empty when the worker saw the expected results; otherwise what it saw.
  std::string workerOutcome;
  std::shared_ptr<mcp::util::InMemoryTaskStore> store;
  std::shared_ptr<mcp::server::Server> server;
};

ExitCompileState *exitCompileState = nullptr;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - leaked on purpose, see above

auto makeCompleteRequestText(bool withReference) -> std::string
{
  JsonValue request = JsonValue::object();
  request["jsonrpc"] = "2.0";
  request["id"] = std::int64_t {807};
  request["method"] = "completion/complete";
  request["params"] = JsonValue::object();
  if (withReference)
  {
    request["params"]["ref"] = JsonValue::object();
    request["params"]["ref"]["type"] = "ref/prompt";
    request["params"]["ref"]["name"] = "exit-compile";
  }
  request["params"]["argument"] = JsonValue::object();
  request["params"]["argument"]["name"] = "language";
  request["params"]["argument"]["value"] = "c";
  std::string text;
  request.dump(text);
  return text;
}

/// Runs on the released task worker. Returns an empty string when the valid request parses and the one without params.ref is refused by the schema.
auto parseCompletionRequests() -> std::string
{
  try
  {
    const Message accepted = mcp::jsonrpc::parseMessage(makeCompleteRequestText(true));
    const auto *request = std::get_if<mcp::jsonrpc::Request>(&accepted);
    if (request == nullptr || request->method != "completion/complete")
    {
      return "the valid request did not parse as a completion/complete request";
    }
  }
  catch (const std::exception &error)
  {
    return std::string("the valid request was refused: ") + error.what();
  }

  try
  {
    static_cast<void>(mcp::jsonrpc::parseMessage(makeCompleteRequestText(false)));
    return "the request without params.ref was accepted";
  }
  catch (const mcp::jsonrpc::MessageValidationError &error)
  {
    const std::string message = error.what();
    if (message.find("MCP schema validation failed") == std::string::npos)
    {
      return "the request without params.ref was refused for another reason: " + message;
    }
  }
  return {};
}

/// An object schema whose property @p property refers by the plain-name fragment "#anchor" (a
/// fragment that is not a JSON pointer) to a string schema.
auto anchoredStringSchema(const std::string &property, const std::string &anchor) -> JsonValue
{
  JsonValue schema = JsonValue::object();
  schema["$schema"] = "https://json-schema.org/draft/2020-12/schema";
  schema["$defs"] = JsonValue::object();
  schema["$defs"]["text"] = JsonValue::object();
  schema["$defs"]["text"]["$anchor"] = anchor;
  schema["$defs"]["text"]["type"] = "string";
  schema["type"] = "object";
  schema["properties"] = JsonValue::object();
  schema["properties"][property] = JsonValue::object();
  schema["properties"][property]["$ref"] = "#" + anchor;
  return schema;
}

/// A schema whose "required" is not an array: its compile fails with a conversion error. A failed
/// compile is never cached, so each validation against it compiles it again.
auto nonArrayRequiredSchema() -> JsonValue
{
  JsonValue schema = JsonValue::object();
  schema["required"] = "x";
  return schema;
}

/// An object whose property @p property holds @p value.
auto objectWith(const std::string &property, const JsonValue &value) -> JsonValue
{
  JsonValue object = JsonValue::object();
  object[property] = value;
  return object;
}

/// Runs on the released task worker. Returns an empty string when a schema with a plain-name fragment
/// that nothing compiled before validates correctly and the failing compile gives @p conversionDiagnostic.
auto compileFragmentAndConversionSchemas(const std::string &conversionDiagnostic) -> std::string
{
  const JsonValue schema = anchoredStringSchema("during", "duringExit");
  const mcp::schema::ValidationResult wrongType = mcp::schema::Validator::validateInstanceAgainstSchema(schema, objectWith("during", JsonValue(std::int64_t {1})));
  const std::string wrongTypeDiagnostics = mcp::schema::formatDiagnostics(wrongType);
  if (wrongType.valid || wrongTypeDiagnostics.find("/during") == std::string::npos || wrongTypeDiagnostics.find("Schema compilation") != std::string::npos)
  {
    return "the schema with a plain-name fragment did not refuse a number: " + wrongTypeDiagnostics;
  }
  const mcp::schema::ValidationResult text = mcp::schema::Validator::validateInstanceAgainstSchema(schema, objectWith("during", JsonValue("text")));
  if (!text.valid)
  {
    return "the schema with a plain-name fragment refused a string: " + mcp::schema::formatDiagnostics(text);
  }

  const mcp::schema::ValidationResult conversion = mcp::schema::Validator::validateInstanceAgainstSchema(nonArrayRequiredSchema(), JsonValue::object());
  if (conversion.valid || conversion.diagnostics.size() != 1 || conversion.diagnostics.front().message != conversionDiagnostic)
  {
    return "the failing compile gave " + mcp::schema::formatDiagnostics(conversion) + " instead of " + conversionDiagnostic;
  }
  return {};
}

/// atexit handler of the child; registered after the shared runtime exists and before any schema use.
auto releaseCompilingWorkerAndReport() -> void
{
  ExitCompileState &state = *exitCompileState;
  std::unique_lock<std::mutex> lock(state.mutex);
  if (!state.setupComplete)
  {
    writeStderr("EXIT-COMPILE-CHILD: setup did not complete\n");
    std::_Exit(4);
  }
  state.released = true;
  state.condition.notify_all();
  if (!state.condition.wait_for(lock, kReleaseLimit, [&state]() -> bool { return state.workerDone; }))
  {
    writeStderr("EXIT-COMPILE-CHILD: the worker did not report\n");
    std::_Exit(5);
  }
  if (state.workerOutcome.empty())
  {
    writeStderr(std::string(kExitCompileChildValidated) + "\n");
    std::_Exit(0);
  }
  writeStderr("EXIT-COMPILE-CHILD: " + state.workerOutcome + "\n");
  std::_Exit(3);
}

}  // namespace

// Child process of the case below; hidden, it runs only when that case selects it.
TEST_CASE("schema: exit compile child process", "[.][gap-exit-compile-child]")
{
  exitCompileState = new ExitCompileState();  // NOLINT(cppcoreguidelines-owning-memory) - outlives static destruction on purpose
  // The shared runtime first: its holder is destroyed after the handler, so the handler releases a worker whose runtime is still running.
  REQUIRE(mcp::runtime::Runtime::shared() != nullptr);
  // Before any schema use: a static object that a validation creates from here on is destroyed before the handler runs, unless it is never destroyed.
  REQUIRE(std::atexit(&releaseCompilingWorkerAndReport) == 0);
  ExitCompileState &state = *exitCompileState;
  state.store = std::make_shared<mcp::util::InMemoryTaskStore>();

  mcp::lifecycle::session::ToolsCapability tools;
  mcp::lifecycle::session::TasksCapability tasks;
  tasks.toolsCall = true;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("gap-exit-compile", "1.0.0");
  configuration.taskStore = state.store;
  state.server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition definition;
  definition.name = "gap-exit-compile";
  definition.description = "Parses completion/complete requests while the process exits";
  definition.inputSchema = JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.execution = JsonValue::object();
  (*definition.execution)["taskSupport"] = "optional";
  state.server->registerTool(std::move(definition),
                             [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                             {
                               ExitCompileState &worker = *exitCompileState;
                               bool released = false;
                               {
                                 std::unique_lock<std::mutex> lock(worker.mutex);
                                 worker.handlerEntered = true;
                                 worker.condition.notify_all();
                                 released = worker.condition.wait_for(lock, kReleaseLimit, [&worker]() -> bool { return worker.released; });
                               }
                               std::string outcome = released ? parseCompletionRequests() : std::string("the atexit handler did not release the worker");
                               if (outcome.empty())
                               {
                                 outcome = compileFragmentAndConversionSchemas(worker.conversionDiagnostic);
                               }
                               {
                                 const std::scoped_lock lock(worker.mutex);
                                 worker.workerOutcome = std::move(outcome);
                                 worker.workerDone = true;
                               }
                               worker.condition.notify_all();
                               return mcp::server::CallToolResult::text("parsed");
                             });
  initialize(*state.server);
  // Creates the process-wide validator of the legacy MCP schema; completion/complete stays uncompiled.
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Request>(mcp::jsonrpc::parseMessage(R"({"jsonrpc":"2.0","id":1,"method":"ping"})")));
  // The first schema with a plain-name fragment and the first failing compile with a conversion error.
  REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(anchoredStringSchema("before", "beforeExit"), objectWith("before", JsonValue(std::int64_t {1}))).valid);
  const mcp::schema::ValidationResult conversion = mcp::schema::Validator::validateInstanceAgainstSchema(nonArrayRequiredSchema(), JsonValue::object());
  REQUIRE_FALSE(conversion.valid);
  REQUIRE(conversion.diagnostics.size() == 1U);
  REQUIRE(conversion.diagnostics.front().message.rfind("Schema compilation failed: ", 0) == 0);
  state.conversionDiagnostic = conversion.diagnostics.front().message;

  mcp::jsonrpc::Request call;
  call.id = std::int64_t {807};
  call.method = "tools/call";
  call.params = JsonValue::object();
  (*call.params)["name"] = "gap-exit-compile";
  (*call.params)["arguments"] = JsonValue::object();
  (*call.params)["task"] = JsonValue::object();
  (*call.params)["task"]["ttl"] = std::int64_t {60000};
  const mcp::jsonrpc::Response created = state.server->handleRequest({}, call).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(created));

  std::unique_lock<std::mutex> lock(state.mutex);
  REQUIRE(state.condition.wait_for(lock, kMustHappen, [&state]() -> bool { return state.handlerEntered; }));
  state.setupComplete = true;
  // The case returns with the worker parked; Catch2's main returns and the process exits.
}
#endif

TEST_CASE("schema: a shared runtime worker that compiles a schema and validates with a process-wide validator while the process exits gets correct results", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  const ChildOutcome child = runChild(currentExecutablePath(), "[gap-exit-compile-child]", std::chrono::seconds {60});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK(WIFEXITED(child.status));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
  CHECK(child.output.find(kExitCompileChildValidated) != std::string::npos);
#endif
}

// ---------------------------------------------------------------------------
// A schema compile that starts while the process exits, once the statics a
// compile reads are destroyed, is refused with a diagnostic; a schema compiled
// before exit still validates, and so does a process-wide validator.
//
// Each child process below runs its exit-time code after those statics are
// destroyed ([basic.start.term]): an atexit handler registered before the
// first schema use, without and with a runtime; a worker of a runtime that a
// constant-initialized static shared_ptr holds; and a worker of a runtime that
// an application static constructed before main shuts down in its destructor.
// Before main returns, each child compiles a schema and parses a ping request.
// During exit it validates two instances against that schema, parses a ping
// request, and validates against schemas nothing compiled before: one with a
// required property, one with a plain-name fragment reference and one whose
// compile fails with a conversion error. Each of those compiles either succeeds
// (the statics still exist) or is refused with the documented diagnostic, and
// never reads a destroyed static.
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
namespace
{

constexpr std::string_view kLateCompileChildValidated = "LATE-COMPILE-CHILD: validated";
constexpr std::string_view kLateCompileRefusal = "Schema compilation is unavailable while the process exits";

/// State of the child process. Deliberately never destroyed: it must outlive static destruction.
struct LateCompileState
{
  std::mutex mutex;
  std::condition_variable condition;
  bool workerEntered = false;
  bool released = false;
};

LateCompileState *lateCompileState = nullptr;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - leaked on purpose, see above

/// Constant-initialized, so destroyed after every static object constructed at run time; the
/// destructor of its runtime joins the parked worker.
std::shared_ptr<mcp::runtime::Runtime> lateCompileGlobalRuntime;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - the case needs a static runtime

auto releaseLateCompileWorker() -> void
{
  {
    const std::scoped_lock lock(lateCompileState->mutex);
    lateCompileState->released = true;
  }
  lateCompileState->condition.notify_all();
}

/// An application static constructed before main, and so before the first runtime, whose
/// destructor releases the parked worker and shuts its runtime down, which joins the worker.
struct LateCompileApplication
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;

  LateCompileApplication() = default;
  LateCompileApplication(const LateCompileApplication &) = delete;
  auto operator=(const LateCompileApplication &) -> LateCompileApplication & = delete;
  LateCompileApplication(LateCompileApplication &&) = delete;
  auto operator=(LateCompileApplication &&) -> LateCompileApplication & = delete;

  ~LateCompileApplication()
  {
    if (runtime != nullptr)
    {
      releaseLateCompileWorker();
      runtime->shutdown();
    }
  }
};

LateCompileApplication lateCompileApplication;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) - the case needs an application static

/// An object schema that requires the string property @p property.
auto requiredStringSchema(const std::string &property) -> JsonValue
{
  JsonValue schema = JsonValue::object();
  schema["$schema"] = "https://json-schema.org/draft/2020-12/schema";
  schema["type"] = "object";
  schema["properties"] = JsonValue::object();
  schema["properties"][property] = JsonValue::object();
  schema["properties"][property]["type"] = "string";
  schema["required"] = JsonValue::array();
  schema["required"].push_back(property);
  return schema;
}

constexpr std::string_view kLatePingRequest = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";

/// Before exit: compiles the schema that requires "early" and the pinned definition of a ping request.
auto compileBeforeExit() -> void
{
  REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(requiredStringSchema("early"), JsonValue::object()).valid);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::Request>(mcp::jsonrpc::parseMessage(std::string(kLatePingRequest))));
}

/// How a compile during exit of a schema that nothing compiled before ended: "refused" with the
/// documented diagnostic, "compiled" when @p compiledCorrectly, otherwise empty.
auto lateCompileKind(const mcp::schema::ValidationResult &result, bool compiledCorrectly) -> std::string_view
{
  if (result.diagnostics.size() == 1 && result.diagnostics.front().message.find(kLateCompileRefusal) != std::string::npos)
  {
    return "refused";
  }
  return compiledCorrectly ? "compiled" : std::string_view {};
}

/// During exit. Returns the line to report: the marker when every result is the expected one.
auto validateDuringExit() -> std::string
{
  JsonValue early = JsonValue::object();
  early["early"] = "present";
  const mcp::schema::ValidationResult accepted = mcp::schema::Validator::validateInstanceAgainstSchema(requiredStringSchema("early"), early);
  if (!accepted.valid)
  {
    return "the compiled schema refused a valid instance: " + mcp::schema::formatDiagnostics(accepted);
  }
  const mcp::schema::ValidationResult missing = mcp::schema::Validator::validateInstanceAgainstSchema(requiredStringSchema("early"), JsonValue::object());
  const std::string missingDiagnostics = mcp::schema::formatDiagnostics(missing);
  if (missing.valid || missingDiagnostics.find("early") == std::string::npos || missingDiagnostics.find(kLateCompileRefusal) != std::string::npos)
  {
    return "the compiled schema did not report the missing property: " + missingDiagnostics;
  }

  try
  {
    if (!std::holds_alternative<mcp::jsonrpc::Request>(mcp::jsonrpc::parseMessage(std::string(kLatePingRequest))))
    {
      return "a ping request did not parse as a request";
    }
  }
  catch (const std::exception &error)
  {
    return std::string("a ping request was refused: ") + error.what();
  }

  const mcp::schema::ValidationResult late = mcp::schema::Validator::validateInstanceAgainstSchema(requiredStringSchema("late"), JsonValue::object());
  const std::string lateDiagnostics = mcp::schema::formatDiagnostics(late);
  if (late.valid)
  {
    return "the schema compiled during exit accepted an instance without its required property";
  }
  const std::string_view lateKind = lateCompileKind(late, lateDiagnostics.find("late") != std::string::npos && lateDiagnostics.find(kLateCompileRefusal) == std::string::npos);
  if (lateKind.empty())
  {
    return "the late compile gave neither a result nor the documented refusal: " + lateDiagnostics;
  }

  const mcp::schema::ValidationResult anchored =
    mcp::schema::Validator::validateInstanceAgainstSchema(anchoredStringSchema("late", "lateExit"), objectWith("late", JsonValue(std::int64_t {1})));
  const std::string anchoredDiagnostics = mcp::schema::formatDiagnostics(anchored);
  const std::string_view anchoredKind =
    lateCompileKind(anchored, !anchored.valid && anchoredDiagnostics.find("/late") != std::string::npos && anchoredDiagnostics.find("Schema compilation") == std::string::npos);
  if (anchoredKind.empty())
  {
    return "the late compile with a plain-name fragment gave neither a result nor the documented refusal: " + anchoredDiagnostics;
  }

  const mcp::schema::ValidationResult conversion = mcp::schema::Validator::validateInstanceAgainstSchema(nonArrayRequiredSchema(), JsonValue::object());
  const std::string_view conversionKind =
    lateCompileKind(conversion, conversion.diagnostics.size() == 1 && conversion.diagnostics.front().message.rfind("Schema compilation failed: ", 0) == 0);
  if (conversionKind.empty())
  {
    return "the late compile with a conversion error gave neither its failure nor the documented refusal: " + mcp::schema::formatDiagnostics(conversion);
  }

  return std::string(kLateCompileChildValidated) + "; late compiles: required property " + std::string(lateKind) + ", plain-name fragment " + std::string(anchoredKind)
    + ", conversion error " + std::string(conversionKind);
}

/// Writes the outcome of validateDuringExit(); ends the process at once with status 3 unless it is the marker.
auto reportLateCompile(const std::string &outcome) -> void
{
  if (outcome.rfind(kLateCompileChildValidated, 0) == 0)
  {
    writeStderr(outcome + "\n");
    return;
  }
  writeStderr("LATE-COMPILE-CHILD: " + outcome + "\n");
  std::_Exit(3);
}

/// atexit handler of the child.
auto validateInAtexitHandler() -> void
{
  reportLateCompile(validateDuringExit());
}

/// Parks a worker of @p runtime's blocking pool until releaseLateCompileWorker(); the released
/// worker validates and reports.
auto parkLateCompileWorker(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> void
{
  boost::asio::post(runtime->blockingExecutor(),
                    []() -> void
                    {
                      LateCompileState &state = *lateCompileState;
                      bool released = false;
                      {
                        std::unique_lock<std::mutex> lock(state.mutex);
                        state.workerEntered = true;
                        state.condition.notify_all();
                        released = state.condition.wait_for(lock, kReleaseLimit, [&state]() -> bool { return state.released; });
                      }
                      reportLateCompile(released ? validateDuringExit() : std::string("the worker was not released"));
                    });
  LateCompileState &state = *lateCompileState;
  std::unique_lock<std::mutex> lock(state.mutex);
  REQUIRE(state.condition.wait_for(lock, kMustHappen, [&state]() -> bool { return state.workerEntered; }));
}

auto expectLateCompileChild(const std::string &filter) -> void
{
  const ChildOutcome child = runChild(currentExecutablePath(), filter, std::chrono::seconds {60});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK(WIFEXITED(child.status));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
  CHECK(child.output.find(kLateCompileChildValidated) != std::string::npos);
}

}  // namespace

// Child processes of the cases below; hidden, each runs only when its case selects it.
TEST_CASE("schema: late compile child process, atexit handler before any schema use", "[.][gap-late-compile-atexit-child]")
{
  // Before any schema use: every static object a schema use creates is destroyed before the handler runs.
  REQUIRE(std::atexit(&validateInAtexitHandler) == 0);
  compileBeforeExit();
}

TEST_CASE("schema: late compile child process, atexit handler before the first runtime", "[.][gap-late-compile-atexit-runtime-child]")
{
  REQUIRE(std::atexit(&validateInAtexitHandler) == 0);
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  compileBeforeExit();
}

TEST_CASE("schema: late compile child process, runtime held by a static shared_ptr", "[.][gap-late-compile-global-runtime-child]")
{
  lateCompileState = new LateCompileState();  // NOLINT(cppcoreguidelines-owning-memory) - outlives static destruction on purpose
  // Before the first runtime: the handler runs after every static object the runtime and the schema uses create is destroyed.
  REQUIRE(std::atexit(&releaseLateCompileWorker) == 0);
  lateCompileGlobalRuntime = mcp::runtime::Runtime::create();
  compileBeforeExit();
  parkLateCompileWorker(lateCompileGlobalRuntime);
  // The case returns with the worker parked; the handler releases it and the runtime's destructor joins it.
}

TEST_CASE("schema: late compile child process, runtime held by an application static", "[.][gap-late-compile-application-static-child]")
{
  lateCompileState = new LateCompileState();  // NOLINT(cppcoreguidelines-owning-memory) - outlives static destruction on purpose
  lateCompileApplication.runtime = mcp::runtime::Runtime::create();
  compileBeforeExit();
  parkLateCompileWorker(lateCompileApplication.runtime);
  // The case returns with the worker parked; the application static's destructor releases and joins it.
}
#endif

TEST_CASE("schema: an atexit handler registered before any schema use validates with compiled schemas and gets a late compile refused or compiled", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  expectLateCompileChild("[gap-late-compile-atexit-child]");
#endif
}

TEST_CASE("schema: an atexit handler registered before the first runtime validates with compiled schemas and gets a late compile refused or compiled", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  expectLateCompileChild("[gap-late-compile-atexit-runtime-child]");
#endif
}

TEST_CASE("schema: a worker of a runtime that a static shared_ptr holds validates with compiled schemas during exit and gets a late compile refused or compiled",
          "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  expectLateCompileChild("[gap-late-compile-global-runtime-child]");
#endif
}

TEST_CASE("schema: a worker of a runtime that an application static shuts down validates with compiled schemas during exit and gets a late compile refused or compiled",
          "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  expectLateCompileChild("[gap-late-compile-application-static-child]");
#endif
}

// NOLINTEND(readability-function-cognitive-complexity)

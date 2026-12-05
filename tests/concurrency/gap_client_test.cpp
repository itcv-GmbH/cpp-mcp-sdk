// Regressions for the client rows the T0 audits added to the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): client
// subscriptions (G-36, G-37, G-41, G-43, G-44), the MRTR round (G-45) and
// client teardown (G-60, G-69, G-70).
//
// Each case asserts the behaviour of the plan's target model (section 6).
// A case tagged [cm-prefix] does not pass on today's code.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/client_subscription.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/mrtr/core_types.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/http_status_error.hpp>
#include <mcp/transport/transport.hpp>
#include <mcp/util/cancellation.hpp>

#include "cm_support.hpp"

#ifndef MCP_TEST_MATRIX_STDIO_SERVER_PATH
#  error "MCP_TEST_MATRIX_STDIO_SERVER_PATH must be defined by CMake."
#endif

#ifndef MCP_TEST_SOURCE_ROOT
#  error "MCP_TEST_SOURCE_ROOT must be defined by CMake."
#endif

namespace
{

using mcp::jsonrpc::JsonValue;

constexpr std::string_view kModernVersion = mcp::sdk::kProtocolVersion20260728;
constexpr std::string_view kListenMethod = "subscriptions/listen";
constexpr std::string_view kStreamMethod = "notifications/test/stream";
/// Bounded wait for an effect that must happen.
constexpr auto kMustHappen = std::chrono::seconds(5);
/// Bounded wait for a callback that a correct client delivers at once.
constexpr auto kPromptly = std::chrono::seconds(2);
/// How long a call that should wait for a running handler is given before the
/// handler is released anyway (see runningWhenReturned).
constexpr auto kHandlerGrace = std::chrono::seconds(1);

auto makeSuccess(const mcp::jsonrpc::RequestId &id, JsonValue result) -> mcp::jsonrpc::Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return mcp::jsonrpc::Response {std::move(response)};
}

auto makeDiscoverResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  result["supportedVersions"] = JsonValue::array();
  result["supportedVersions"].push_back(std::string(kModernVersion));
  JsonValue capabilities = JsonValue::object();
  capabilities["tools"] = JsonValue::object();
  capabilities["tools"]["listChanged"] = true;
  result["capabilities"] = std::move(capabilities);
  return result;
}

auto makeToolsListResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  result["tools"] = JsonValue::array();
  result["ttlMs"] = std::int64_t {0};
  result["cacheScope"] = "private";
  return result;
}

auto makeCompleteToolResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  JsonValue block = JsonValue::object();
  block["type"] = "text";
  block["text"] = "done";
  result["content"] = JsonValue::array();
  result["content"].push_back(std::move(block));
  return result;
}

enum class InputRequestsField : std::uint8_t
{
  kAbsent,
  kEmpty,
};

/// An `input_required` result. With kEmpty it carries an empty
/// `inputRequests` object, which makes the client consult its input fetcher.
auto makeInputRequiredResult(InputRequestsField inputRequests) -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeInputRequired);
  result["requestState"] = "round-state";
  if (inputRequests == InputRequestsField::kEmpty)
  {
    result["inputRequests"] = JsonValue::object();
  }
  return result;
}

auto isRetryAttempt(const mcp::jsonrpc::Request &request) -> bool
{
  return request.params.has_value() && request.params->is_object() && request.params->contains("requestState");
}

auto toolsFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  return filter;
}

auto listenParams() -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["notifications"] = mcp::server::subscriptionFilterToJson(toolsFilter());
  return params;
}

/// A notification on the stream of the listen request @p id.
auto makeStreamNotification(const mcp::jsonrpc::RequestId &id, std::string_view method) -> mcp::jsonrpc::Notification
{
  JsonValue meta = JsonValue::object();
  if (std::holds_alternative<std::int64_t>(id))
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::int64_t>(id);
  }
  else
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::string>(id);
  }

  JsonValue params = JsonValue::object();
  params["_meta"] = std::move(meta);
  if (method == mcp::server::kSubscriptionsAcknowledgedNotificationMethod)
  {
    params["notifications"] = mcp::server::subscriptionFilterToJson(toolsFilter());
  }

  mcp::jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = std::move(params);
  return notification;
}

/// In-process peer that plays a 2026-07-28 server for one Client.
///
/// It answers `server/discover` (unless the responder does), acknowledges or
/// ignores every `subscriptions/listen` (the stream then stays open) and asks
/// the responder for every other request. Requests and cancel notifications
/// are recorded. It holds a raw Client pointer so it also serves a Client
/// that no shared_ptr owns; every test destroys the Client first.
class ScriptedPeer final : public mcp::transport::Transport
{
public:
  using Responder = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;

  enum class ListenReply : std::uint8_t
  {
    kAcknowledge,
    kSilent,
  };

  enum class CancelSends : std::uint8_t
  {
    kDeliver,
    kFail,
  };

  auto bind(mcp::client::Client *client) -> void
  {
    const std::scoped_lock lock(mutex_);
    client_ = client;
  }

  auto setResponder(Responder responder) -> void
  {
    const std::scoped_lock lock(mutex_);
    responder_ = std::move(responder);
  }

  auto setListenReply(ListenReply reply) -> void
  {
    const std::scoped_lock lock(mutex_);
    listenReply_ = reply;
  }

  auto setCancelSends(CancelSends cancelSends) -> void
  {
    const std::scoped_lock lock(mutex_);
    cancelSends_ = cancelSends;
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  /// Also the ordering hook of waitForListenSendSettled(): today's client
  /// asks isRunning() on the listen's send thread once that send returned,
  /// after it has decided whether a follow-up cancel is due.
  auto isRunning() const noexcept -> bool override
  {
    if (listenSendReturned_.load() && std::this_thread::get_id() == listenSender_.load())
    {
      {
        const std::scoped_lock lock(mutex_);
        listenSendSettled_ = true;
      }
      changed_.notify_all();
    }
    return running_.load();
  }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (!running_.load())
    {
      throw std::runtime_error("ScriptedPeer is stopped");
    }

    if (const auto *notification = std::get_if<mcp::jsonrpc::Notification>(&message))
    {
      recordNotification(*notification);
      return;
    }

    const auto *request = std::get_if<mcp::jsonrpc::Request>(&message);
    if (request == nullptr)
    {
      return;
    }

    mcp::client::Client *client = nullptr;
    Responder responder;
    ListenReply listenReply = ListenReply::kAcknowledge;
    {
      const std::scoped_lock lock(mutex_);
      requests_.push_back(*request);
      client = client_;
      responder = responder_;
      listenReply = listenReply_;
      if (request->method == kListenMethod)
      {
        listenSendSettled_ = false;
      }
    }
    changed_.notify_all();

    if (request->method == kListenMethod)
    {
      listenSendReturned_.store(false);
      listenSender_.store(std::this_thread::get_id());
      if (listenReply == ListenReply::kAcknowledge && client != nullptr)
      {
        client->handleMessage(mcp::jsonrpc::RequestContext {},
                              mcp::jsonrpc::Message {makeStreamNotification(request->id, mcp::server::kSubscriptionsAcknowledgedNotificationMethod)});
      }
      listenSendReturned_.store(true);
      return;
    }

    std::optional<mcp::jsonrpc::Response> response;
    if (responder)
    {
      response = responder(*request);
    }
    if (!response.has_value() && request->method == "server/discover")
    {
      response = makeSuccess(request->id, makeDiscoverResult());
    }
    if (response.has_value() && client != nullptr)
    {
      std::visit([client](const auto &typed) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typed}); }, *response);
    }
  }

  /// Hands @p message to the client as if it had arrived from the wire. Safe
  /// on any thread (no Catch2 assertion here).
  auto deliver(const mcp::jsonrpc::Message &message) -> void
  {
    mcp::client::Client *client = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      client = client_;
    }
    if (client != nullptr)
    {
      client->handleMessage(mcp::jsonrpc::RequestContext {}, message);
    }
  }

  [[nodiscard]] auto cancelSent(const mcp::jsonrpc::RequestId &id) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    for (const mcp::jsonrpc::RequestId &cancelled : cancelledIds_)
    {
      if (cancelled == id)
      {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] auto failedCancelSends() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return failedCancelSends_;
  }

  [[nodiscard]] auto requestCount(std::string_view method) const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return countLocked(method);
  }

  [[nodiscard]] auto requestIds(std::string_view method) const -> std::vector<mcp::jsonrpc::RequestId>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<mcp::jsonrpc::RequestId> ids;
    for (const mcp::jsonrpc::Request &request : requests_)
    {
      if (request.method == method)
      {
        ids.push_back(request.id);
      }
    }
    return ids;
  }

  [[nodiscard]] auto waitForRequests(std::string_view method, std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, kMustHappen, [this, method, count]() -> bool { return countLocked(method) >= count; });
  }

  [[nodiscard]] auto lastListenId() const -> std::optional<mcp::jsonrpc::RequestId>
  {
    const std::scoped_lock lock(mutex_);
    std::optional<mcp::jsonrpc::RequestId> last;
    for (const mcp::jsonrpc::Request &request : requests_)
    {
      if (request.method == kListenMethod)
      {
        last = request.id;
      }
    }
    return last;
  }

  /// Waits (bounded) until the thread that sent the last listen request is
  /// past its send and past the client's follow-up-cancel decision. A cancel
  /// issued after that cannot be absorbed by today's cancel-during-send
  /// handling. Returns false when the hook did not fire (a client without a
  /// per-listen send thread never fires it).
  [[nodiscard]] auto waitForListenSendSettled() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, kPromptly, [this]() -> bool { return listenSendSettled_; });
  }

  /// Failed cancel sends that happened after the listen send had settled.
  [[nodiscard]] auto failedCancelSendsAfterSettle() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return failedCancelSendsAfterSettle_;
  }

private:
  auto recordNotification(const mcp::jsonrpc::Notification &notification) -> void
  {
    bool fail = false;
    {
      const std::scoped_lock lock(mutex_);
      if (notification.method == mcp::util::cancellation::kCancelledNotificationMethod)
      {
        if (cancelSends_ == CancelSends::kFail)
        {
          ++failedCancelSends_;
          if (listenSendSettled_)
          {
            ++failedCancelSendsAfterSettle_;
          }
          fail = true;
        }
        else if (const auto parsed = mcp::util::cancellation::parseCancelledNotification(notification); parsed.has_value())
        {
          cancelledIds_.push_back(parsed->requestId);
        }
      }
    }
    changed_.notify_all();
    if (fail)
    {
      throw std::runtime_error("ScriptedPeer: the notifications/cancelled send failed");
    }
  }

  [[nodiscard]] auto countLocked(std::string_view method) const -> std::size_t
  {
    std::size_t count = 0;
    for (const mcp::jsonrpc::Request &request : requests_)
    {
      if (request.method == method)
      {
        ++count;
      }
    }
    return count;
  }

  mutable std::mutex mutex_;
  mutable std::condition_variable changed_;
  std::atomic<bool> running_ {false};
  std::atomic<bool> listenSendReturned_ {false};
  std::atomic<std::thread::id> listenSender_ {};
  mcp::client::Client *client_ = nullptr;
  Responder responder_;
  ListenReply listenReply_ = ListenReply::kAcknowledge;
  CancelSends cancelSends_ = CancelSends::kDeliver;
  std::vector<mcp::jsonrpc::Request> requests_;
  std::vector<mcp::jsonrpc::RequestId> cancelledIds_;
  std::size_t failedCancelSends_ = 0;
  std::size_t failedCancelSendsAfterSettle_ = 0;
  mutable bool listenSendSettled_ = false;
};

auto startStateless(mcp::client::Client &client, const std::shared_ptr<ScriptedPeer> &peer) -> void
{
  peer->bind(&client);
  client.setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  client.attachTransport(peer);
  client.start();
  REQUIRE(client.activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless);
}

/// A started stateless Client owned by a shared_ptr, and its peer. The Client
/// is declared last, so it is destroyed first.
struct SharedRig
{
  std::shared_ptr<ScriptedPeer> peer = std::make_shared<ScriptedPeer>();
  std::shared_ptr<mcp::client::Client> client;
};

auto startSharedClient(mcp::lifecycle::session::SessionOptions options = {}) -> SharedRig
{
  SharedRig rig;
  rig.client = mcp::client::Client::create(std::move(options));
  startStateless(*rig.client, rig.peer);
  return rig;
}

/// Error events a client reported, as "component: message" lines.
struct ReportedErrors
{
  std::mutex mutex;
  std::vector<std::string> events;

  [[nodiscard]] auto joined() -> std::string
  {
    const std::scoped_lock lock(mutex);
    std::string text;
    for (const std::string &event : events)
    {
      text += event + "; ";
    }
    return text;
  }
};

auto recordingOptions(const std::shared_ptr<ReportedErrors> &errors) -> mcp::lifecycle::session::SessionOptions
{
  mcp::lifecycle::session::SessionOptions options;
  options.errorReporter = [errors](const mcp::sdk::ErrorEvent &event) -> void
  {
    const std::scoped_lock lock(errors->mutex);
    errors->events.push_back(std::string(event.component()) + ": " + std::string(event.message()));
  };
  return options;
}

/// What a subscription handler saw.
struct StreamProbe
{
  std::atomic<int> acknowledgments {0};
  std::atomic<int> streamNotifications {0};
  std::promise<void> acknowledged;
  std::shared_future<void> acknowledgedFuture = acknowledged.get_future().share();
  std::once_flag acknowledgedOnce;
};

auto probeHandler(const std::shared_ptr<StreamProbe> &probe) -> mcp::jsonrpc::NotificationHandler
{
  return [probe](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
  {
    if (notification.method == mcp::server::kSubscriptionsAcknowledgedNotificationMethod)
    {
      probe->acknowledgments.fetch_add(1);
      std::call_once(probe->acknowledgedOnce, [&probe]() -> void { probe->acknowledged.set_value(); });
    }
    else if (notification.method == kStreamMethod)
    {
      probe->streamNotifications.fetch_add(1);
    }
  };
}

struct ListenOutcome
{
  std::shared_ptr<mcp::client::ClientSubscription> subscription;
  std::string failure;
};

auto tryListen(mcp::client::Client &client, mcp::jsonrpc::NotificationHandler handler, const mcp::lifecycle::session::RequestOptions &options = {}) -> ListenOutcome
{
  ListenOutcome outcome;
  try
  {
    outcome.subscription = client.listen(toolsFilter(), std::move(handler), options);
  }
  catch (const std::exception &error)
  {
    outcome.failure = error.what();
  }
  return outcome;
}

/// A subscription handler that blocks on kStreamMethod until released
/// (bounded), so a test knows exactly when an invocation is running.
struct BlockingHandlerProbe
{
  std::atomic<bool> running {false};
  std::promise<void> entered;
  std::shared_future<void> enteredFuture = entered.get_future().share();
  std::promise<void> released;
  std::shared_future<void> releasedFuture = released.get_future().share();
  std::once_flag enteredOnce;
  std::once_flag releasedOnce;

  auto release() -> void
  {
    std::call_once(releasedOnce, [this]() -> void { released.set_value(); });
  }
};

auto blockingHandler(const std::shared_ptr<BlockingHandlerProbe> &probe) -> mcp::jsonrpc::NotificationHandler
{
  return [probe](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &notification) -> void
  {
    if (notification.method != kStreamMethod)
    {
      return;
    }
    probe->running.store(true);
    std::call_once(probe->enteredOnce, [&probe]() -> void { probe->entered.set_value(); });
    static_cast<void>(probe->releasedFuture.wait_for(kMustHappen));
    probe->running.store(false);
  };
}

/// Runs @p call on its own thread while the handler of @p probe is blocked,
/// then releases the handler, and reports whether the handler was still
/// running when @p call returned. A call that waits for the handler returns
/// only after the release; one that does not returns at once, long before the
/// release, so the answer does not depend on the grace period.
auto runningWhenReturned(const std::shared_ptr<BlockingHandlerProbe> &probe, std::function<void()> call) -> bool
{
  const auto returned = std::make_shared<std::promise<bool>>();
  std::future<bool> runningAtReturn = returned->get_future();
  std::thread caller(
    [probe, returned, call = std::move(call)]() -> void
    {
      try
      {
        call();
      }
      catch (...)  // NOLINT(bugprone-empty-catch) - only the timing of the return is observed
      {
      }
      returned->set_value(probe->running.load());
    });
  static_cast<void>(runningAtReturn.wait_for(kHandlerGrace));
  probe->release();
  const bool running = runningAtReturn.get();
  caller.join();
  return running;
}

/// Source text with comment markers dropped and every whitespace run collapsed
/// to one space, so a sentence that wraps across comment lines is one string.
auto normalizedSource(const std::string &relativePath) -> std::string
{
  std::ifstream input(std::string(MCP_TEST_SOURCE_ROOT) + "/" + relativePath);
  REQUIRE(input.is_open());
  std::ostringstream raw;
  raw << input.rdbuf();
  const std::string text = raw.str();

  std::string normalized;
  normalized.reserve(text.size());
  bool pendingSpace = false;
  for (std::size_t index = 0; index < text.size(); ++index)
  {
    const char current = text[index];
    if (current == '/' && index + 1 < text.size() && text[index + 1] == '/')
    {
      while (index + 1 < text.size() && text[index + 1] == '/')
      {
        ++index;
      }
      pendingSpace = true;
      continue;
    }
    if (current == ' ' || current == '\t' || current == '\n' || current == '\r')
    {
      pendingSpace = true;
      continue;
    }
    if (pendingSpace && !normalized.empty())
    {
      normalized.push_back(' ');
    }
    pendingSpace = false;
    normalized.push_back(current);
  }
  return normalized;
}

/// What a sendRequestAsync callback saw.
struct CallbackProbe
{
  std::atomic<int> calls {0};
  std::atomic<bool> sawError {false};
  std::promise<void> called;
  std::shared_future<void> calledFuture = called.get_future().share();
  std::once_flag calledOnce;
};

auto probeCallback(const std::shared_ptr<CallbackProbe> &probe) -> mcp::lifecycle::session::ResponseCallback
{
  return [probe](const mcp::jsonrpc::Response &response) -> void
  {
    probe->sawError.store(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
    probe->calls.fetch_add(1);
    std::call_once(probe->calledOnce, [&probe]() -> void { probe->called.set_value(); });
  };
}

/// The outcome of a synchronous call run on its own thread.
struct CallOutcome
{
  std::promise<void> finished;
  std::shared_future<void> finishedFuture = finished.get_future().share();
  std::mutex mutex;
  bool threw = false;
  std::string failure;
};

}  // namespace

// ---------------------------------------------------------------------------
// G-36: ClientSubscription::cancel() on a Client no shared_ptr owns
// Model (M5): a Client is a handle over a shared core, so cancel() works
// whoever owns the handle; a listen() that times out leaves nothing behind.
// ---------------------------------------------------------------------------

TEST_CASE("client: on a Client without a shared owner, ClientSubscription::cancel() sends notifications/cancelled for the listen", "[concurrency][gap][cm-prefix][GAP-P-701]")
{
  const auto peer = std::make_shared<ScriptedPeer>();
  mcp::client::Client client(std::make_shared<mcp::lifecycle::Session>(mcp::lifecycle::session::SessionOptions {}));
  startStateless(client, peer);
  client.setMaxConcurrentSubscriptions(1);

  const ListenOutcome first = tryListen(client, probeHandler(std::make_shared<StreamProbe>()));
  REQUIRE(first.failure.empty());
  REQUIRE(first.subscription->isActive());
  const mcp::jsonrpc::RequestId id = first.subscription->subscriptionId();

  first.subscription->cancel();

  // The cancel reached the peer while the stream was open.
  CHECK(peer->cancelSent(id));
  // The stream ended, so its slot is free for the next listen.
  const ListenOutcome second = tryListen(client, probeHandler(std::make_shared<StreamProbe>()));
  INFO("second listen: " << second.failure);
  CHECK(second.failure.empty());

  client.stop();
}

TEST_CASE("client: on a Client without a shared owner, a listen() that timed out keeps no slot and no handler", "[concurrency][gap][cm-prefix][GAP-N-701]")
{
  const auto peer = std::make_shared<ScriptedPeer>();
  mcp::client::Client client(std::make_shared<mcp::lifecycle::Session>(mcp::lifecycle::session::SessionOptions {}));
  startStateless(client, peer);
  client.setMaxConcurrentSubscriptions(1);

  peer->setListenReply(ScriptedPeer::ListenReply::kSilent);
  const auto abandoned = std::make_shared<StreamProbe>();
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(200);
  const ListenOutcome first = tryListen(client, probeHandler(abandoned), options);
  REQUIRE(first.failure.find("not acknowledged") != std::string::npos);
  const std::optional<mcp::jsonrpc::RequestId> firstId = peer->lastListenId();
  REQUIRE(firstId.has_value());

  // Nothing of the abandoned subscription reaches the application any more.
  peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(*firstId, kStreamMethod)});
  CHECK(abandoned->streamNotifications.load() == 0);

  // Its slot is free.
  peer->setListenReply(ScriptedPeer::ListenReply::kAcknowledge);
  const ListenOutcome second = tryListen(client, probeHandler(std::make_shared<StreamProbe>()));
  INFO("second listen: " << second.failure);
  CHECK(second.failure.empty());

  client.stop();
}

// ---------------------------------------------------------------------------
// G-37: a cancel whose notifications/cancelled send throws
// Model (M6): cancelling completes the operation locally whatever the wire
// does; nothing stays in flight.
// ---------------------------------------------------------------------------

TEST_CASE("client: cancelSubscription whose notifications/cancelled send fails still resolves the listen future", "[concurrency][gap][cm-prefix][GAP-P-702]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<StreamProbe>();
  auto listen = rig.client->dispatchSubscriptionListen(listenParams(), {}, probeHandler(probe));
  REQUIRE(probe->acknowledgedFuture.wait_for(kMustHappen) == std::future_status::ready);
  // Cancel only once the listen's send is over, as on a real transport where
  // the acknowledgment arrives later (a cancel during the send takes the
  // follow-up-cancel path instead).
  const bool settled = rig.peer->waitForListenSendSettled();
  INFO("listen send settled before the cancel: " << settled);

  rig.peer->setCancelSends(ScriptedPeer::CancelSends::kFail);
  std::string cancelFailure;
  try
  {
    rig.client->cancelSubscription(listen.first);
  }
  catch (const std::exception &error)
  {
    cancelFailure = error.what();
  }
  INFO("cancelSubscription threw: " << cancelFailure);
  // The condition of the row: the cancel send failed.
  REQUIRE(rig.peer->failedCancelSends() >= 1U);

  // client.hpp: "Either way the future from dispatchSubscriptionListen resolves."
  CHECK(listen.second.wait_for(kPromptly) == std::future_status::ready);
  // Nothing of the listen is still in flight: a late final response matches no request.
  CHECK_FALSE(rig.client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(listen.first, JsonValue::object())));

  rig.peer->setCancelSends(ScriptedPeer::CancelSends::kDeliver);
  rig.client->stop();
}

TEST_CASE("client: a listen whose timeout cancel fails to send leaves no request in flight", "[concurrency][gap][cm-prefix][GAP-N-702]")
{
  SharedRig rig = startSharedClient();
  rig.peer->setListenReply(ScriptedPeer::ListenReply::kSilent);
  rig.peer->setCancelSends(ScriptedPeer::CancelSends::kFail);

  // Today's listen timer runs on the client's four async workers. Four
  // unanswered stateless requests occupy them, so the timer cannot run before
  // the test releases them, and the test releases them only after the
  // listen's send is over (a timeout during the send takes the follow-up-cancel
  // path instead).
  std::vector<std::future<mcp::jsonrpc::Response>> holds;
  for (int index = 0; index < 4; ++index)
  {
    holds.push_back(rig.client->sendRequest("test/hold", JsonValue::object()));
  }
  REQUIRE(rig.peer->waitForRequests("test/hold", 4U));

  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(300);
  options.cancelOnTimeout = true;
  auto listen = rig.client->dispatchSubscriptionListen(listenParams(), options, nullptr);
  const bool settled = rig.peer->waitForListenSendSettled();
  INFO("listen send settled before the timer ran: " << settled);
  for (const mcp::jsonrpc::RequestId &holdId : rig.peer->requestIds("test/hold"))
  {
    rig.peer->deliver(mcp::jsonrpc::Message {std::get<mcp::jsonrpc::SuccessResponse>(makeSuccess(holdId, JsonValue::object()))});
  }

  // The timer ended the stream ...
  REQUIRE(listen.second.wait_for(kMustHappen) == std::future_status::ready);
  // ... on the path of the row: its cancel send failed.
  REQUIRE(rig.peer->failedCancelSends() >= 1U);
  INFO("failed cancel sends after the listen send settled: " << rig.peer->failedCancelSendsAfterSettle());
  std::string outcome = "a response";
  try
  {
    static_cast<void>(listen.second.get());
  }
  catch (const std::exception &error)
  {
    outcome = error.what();
  }
  INFO("listen future ended with: " << outcome);

  // The Router entry of the listen (timeout 0) went with it.
  CHECK_FALSE(rig.client->handleResponse(mcp::jsonrpc::RequestContext {}, makeSuccess(listen.first, JsonValue::object())));

  rig.peer->setCancelSends(ScriptedPeer::CancelSends::kDeliver);
  rig.client->stop();
}

// ---------------------------------------------------------------------------
// G-41: handler invocations that outlive cancel() and unregistration
// Model (6.5): when the call that ends a subscription returns, none of its
// handler invocations runs on another thread, and none starts afterwards.
// ---------------------------------------------------------------------------

TEST_CASE("client: ClientSubscription::cancel() does not return while the subscription handler runs on another thread", "[concurrency][gap][cm-prefix][GAP-N-703]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<BlockingHandlerProbe>();
  const ListenOutcome opened = tryListen(*rig.client, blockingHandler(probe));
  REQUIRE(opened.failure.empty());
  const mcp::jsonrpc::RequestId id = opened.subscription->subscriptionId();

  const std::shared_ptr<ScriptedPeer> peer = rig.peer;
  std::thread reader([peer, id]() -> void { peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(id, kStreamMethod)}); });
  REQUIRE(probe->enteredFuture.wait_for(kMustHappen) == std::future_status::ready);

  const std::shared_ptr<mcp::client::ClientSubscription> subscription = opened.subscription;
  const bool handlerRunningAtReturn = runningWhenReturned(probe, [subscription]() -> void { subscription->cancel(); });
  reader.join();

  CHECK_FALSE(handlerRunningAtReturn);
  rig.client->stop();
}

TEST_CASE("client: unregisterSubscriptionHandler does not return while the handler runs on another thread", "[concurrency][gap][cm-prefix][GAP-N-704]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<BlockingHandlerProbe>();
  const mcp::jsonrpc::RequestId id = std::int64_t {4242};
  rig.client->registerSubscriptionHandler("4242", blockingHandler(probe));

  const std::shared_ptr<ScriptedPeer> peer = rig.peer;
  std::thread reader([peer, id]() -> void { peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(id, kStreamMethod)}); });
  REQUIRE(probe->enteredFuture.wait_for(kMustHappen) == std::future_status::ready);

  const std::shared_ptr<mcp::client::Client> client = rig.client;
  const bool handlerRunningAtReturn = runningWhenReturned(probe, [client]() -> void { client->unregisterSubscriptionHandler("4242"); });
  reader.join();

  CHECK_FALSE(handlerRunningAtReturn);
  rig.client->stop();
}

TEST_CASE("client: an acknowledgment that arrives after listen() timed out reaches no handler", "[concurrency][gap][GAP-N-705]")
{
  SharedRig rig = startSharedClient();
  rig.peer->setListenReply(ScriptedPeer::ListenReply::kSilent);
  const auto probe = std::make_shared<StreamProbe>();
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(200);
  const ListenOutcome timedOut = tryListen(*rig.client, probeHandler(probe), options);
  REQUIRE(timedOut.failure.find("not acknowledged") != std::string::npos);
  const std::optional<mcp::jsonrpc::RequestId> id = rig.peer->lastListenId();
  REQUIRE(id.has_value());

  rig.peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(*id, mcp::server::kSubscriptionsAcknowledgedNotificationMethod)});
  rig.peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(*id, kStreamMethod)});

  CHECK(probe->acknowledgments.load() == 0);
  CHECK(probe->streamNotifications.load() == 0);
  rig.client->stop();
}

// ---------------------------------------------------------------------------
// G-43: dropping the last ClientSubscription handle
// Model (6.5): a destructor is stop(); dropping the last handle cancels.
// ---------------------------------------------------------------------------

TEST_CASE("client: dropping the last ClientSubscription handle cancels its listen", "[concurrency][gap][cm-prefix][GAP-P-706]")
{
  SharedRig rig = startSharedClient();
  ListenOutcome opened = tryListen(*rig.client, probeHandler(std::make_shared<StreamProbe>()));
  REQUIRE(opened.failure.empty());
  const mcp::jsonrpc::RequestId id = opened.subscription->subscriptionId();

  opened.subscription.reset();

  CHECK(rig.peer->cancelSent(id));
  rig.client->stop();
}

TEST_CASE("client: after the last ClientSubscription handle is dropped, its stream reaches no handler", "[concurrency][gap][cm-prefix][GAP-N-706]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<StreamProbe>();
  ListenOutcome opened = tryListen(*rig.client, probeHandler(probe));
  REQUIRE(opened.failure.empty());
  const mcp::jsonrpc::RequestId id = opened.subscription->subscriptionId();

  opened.subscription.reset();
  rig.peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(id, kStreamMethod)});

  CHECK(probe->streamNotifications.load() == 0);
  rig.client->stop();
}

// ---------------------------------------------------------------------------
// G-44 (client.hpp half): cancelSubscription and the subscription handler
// The contract is observable: cancelSubscription removes the handler, so the
// header must not say it keeps it.
// ---------------------------------------------------------------------------

TEST_CASE("client: client.hpp no longer says cancelSubscription keeps the subscription handler, which it removes", "[concurrency][gap][cm-prefix][GAP-N-707]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<StreamProbe>();
  auto listen = rig.client->dispatchSubscriptionListen(listenParams(), {}, probeHandler(probe));
  REQUIRE(probe->acknowledgedFuture.wait_for(kMustHappen) == std::future_status::ready);

  rig.client->cancelSubscription(listen.first);
  REQUIRE(listen.second.wait_for(kMustHappen) == std::future_status::ready);

  // The fact: after cancelSubscription the handler is gone.
  rig.peer->deliver(mcp::jsonrpc::Message {makeStreamNotification(listen.first, kStreamMethod)});
  CHECK(probe->streamNotifications.load() == 0);

  // The stale sentence is gone from the header.
  const std::string header = normalizedSource("include/mcp/client/client.hpp");
  REQUIRE(header.find("auto cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void;") != std::string::npos);
  CHECK(header.find("Does not unregister the subscription handler") == std::string::npos);

  rig.client->stop();
}

// ---------------------------------------------------------------------------
// G-45: a synchronous MRTR round
// Model (M6, 6.7): a round is one cancellable operation. stop() ends it, and
// the caller's RequestOptions::timeout bounds the whole round.
// ---------------------------------------------------------------------------

TEST_CASE("client: stop() ends a synchronous MRTR round that waits for an attempt's reply", "[concurrency][gap][GAP-P-708]")
{
  SharedRig rig = startSharedClient();
  rig.peer->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "tools/call" && !isRetryAttempt(request))
      {
        return makeSuccess(request.id, makeInputRequiredResult(InputRequestsField::kAbsent));
      }
      // The retry is never answered.
      return std::nullopt;
    });

  const auto outcome = std::make_shared<CallOutcome>();
  const std::shared_ptr<mcp::client::Client> client = rig.client;
  std::thread caller(
    [client, outcome]() -> void
    {
      try
      {
        static_cast<void>(client->callTool("search"));
      }
      catch (const std::exception &error)
      {
        const std::scoped_lock lock(outcome->mutex);
        outcome->threw = true;
        outcome->failure = error.what();
      }
      outcome->finished.set_value();
    });

  // The round is in its second attempt, waiting for a reply that never comes.
  REQUIRE(rig.peer->waitForRequests("tools/call", 2U));

  if (!cm_support::completesWithin(kMustHappen, [client]() -> void { client->stop(); }))
  {
    cm_support::failAndAbandon("GAP-P-708: Client::stop() did not return while an MRTR round waited for a reply");
  }
  if (outcome->finishedFuture.wait_for(kMustHappen) != std::future_status::ready)
  {
    cm_support::failAndAbandon("GAP-P-708: callTool() still blocks after Client::stop() returned");
  }
  caller.join();

  const std::scoped_lock lock(outcome->mutex);
  INFO("callTool failed with: " << outcome->failure);
  CHECK(outcome->threw);
}

TEST_CASE("client: the caller's timeout bounds a whole MRTR round, not each attempt", "[concurrency][gap][cm-prefix][GAP-N-708]")
{
  SharedRig rig = startSharedClient();
  rig.peer->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method != "tools/call")
      {
        return std::nullopt;
      }
      // Every attempt is answered at once: no attempt comes near the timeout.
      return makeSuccess(request.id, isRetryAttempt(request) ? makeCompleteToolResult() : makeInputRequiredResult(InputRequestsField::kEmpty));
    });

  const auto fetcher = std::make_shared<BlockingHandlerProbe>();
  rig.client->setMrtrInputFetcher(
    [fetcher](const mcp::mrtr::InputRequiredResult &) -> std::optional<mcp::mrtr::InputResponses>
    {
      std::call_once(fetcher->enteredOnce, [&fetcher]() -> void { fetcher->entered.set_value(); });
      static_cast<void>(fetcher->releasedFuture.wait_for(kMustHappen));
      return mcp::mrtr::InputResponses {};
    });

  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(300);
  const auto outcome = std::make_shared<CallOutcome>();
  const std::shared_ptr<mcp::client::Client> client = rig.client;
  std::thread caller(
    [client, outcome, options]() -> void
    {
      try
      {
        static_cast<void>(client->callTool("search", JsonValue::object(), options));
      }
      catch (const std::exception &error)
      {
        const std::scoped_lock lock(outcome->mutex);
        outcome->threw = true;
        outcome->failure = error.what();
      }
      outcome->finished.set_value();
    });

  REQUIRE(fetcher->enteredFuture.wait_for(kMustHappen) == std::future_status::ready);
  // The round's deadline is a clock: the fetcher holds the round until it
  // has passed (three times over).
  std::this_thread::sleep_for(3 * options.timeout);
  fetcher->release();
  if (outcome->finishedFuture.wait_for(kMustHappen) != std::future_status::ready)
  {
    cm_support::failAndAbandon("GAP-N-708: callTool() did not return after its input fetcher returned");
  }
  caller.join();

  const std::scoped_lock lock(outcome->mutex);
  INFO("callTool outcome: " << (outcome->threw ? outcome->failure : std::string("returned a result")));
  // The round gave up at its deadline ...
  CHECK(outcome->threw);
  // ... and sent no attempt after it.
  CHECK(rig.peer->requestCount("tools/call") == 1U);
  rig.client->stop();
}

// ---------------------------------------------------------------------------
// G-60: Client::stop() and a stdio reader parked on a Router future
// Model (6.5): stop() cancels pending operations before it waits, so it
// returns even when a handler waits for a reply.
// ---------------------------------------------------------------------------

TEST_CASE("client: stop() returns while a stdio handler waits for a reply only the reader could read", "[concurrency][gap][cm-prefix][GAP-P-710]")
{
  struct ParkedHandler
  {
    std::promise<bool> entered;
    std::once_flag enteredOnce;
    std::atomic<bool> finished {false};
  };
  const auto parked = std::make_shared<ParkedHandler>();
  std::future<bool> pendingWhenEntered = parked->entered.get_future();

  auto client = mcp::client::Client::create();
  const std::weak_ptr<mcp::client::Client> weakClient = client;
  // The fixture sends test/before_discover right after reading the first
  // request line (here: initialize), before it answers that request.
  client->registerNotificationHandler("test/before_discover",
                                      [weakClient, parked](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                      {
                                        const std::shared_ptr<mcp::client::Client> owner = weakClient.lock();
                                        if (!owner)
                                        {
                                          return;
                                        }
                                        // ping is allowed while initialize is pending. Today its reply can only be read
                                        // by this thread, the stdio reader (G-04).
                                        std::future<mcp::jsonrpc::Response> reply = owner->sendRequest("ping", JsonValue::object());
                                        const bool pending = reply.wait_for(std::chrono::seconds::zero()) != std::future_status::ready;
                                        std::call_once(parked->enteredOnce, [&parked, pending]() -> void { parked->entered.set_value(pending); });
                                        // The fixture answers ping. Once handlers leave the reader thread its reply may arrive
                                        // before stop(); otherwise stop() completes the request with an error. Either is correct.
                                        try
                                        {
                                          static_cast<void>(reply.get());
                                        }
                                        catch (...)  // NOLINT(bugprone-empty-catch) - only the handler's return is observed
                                        {
                                        }
                                        parked->finished.store(true);
                                      });

  mcp::transport::StdioClientOptions stdioOptions;
  stdioOptions.executablePath = std::string(MCP_TEST_MATRIX_STDIO_SERVER_PATH);
  stdioOptions.arguments = {"--notify-before-discover"};
  client->connectStdio(stdioOptions);
  client->start();
  std::future<mcp::jsonrpc::Response> initialize = client->initialize();

  REQUIRE(pendingWhenEntered.wait_for(kMustHappen) == std::future_status::ready);
  // Today the reader is parked on a request that was written and is not answered. After a fix
  // the reply may already be there, which is fine: only stop() and the handler are asserted.
  const bool replyPendingWhenParked = pendingWhenEntered.get();
  CAPTURE(replyPendingWhenParked);

  if (!cm_support::completesWithin(kMustHappen, [client]() -> void { client->stop(); }))
  {
    cm_support::failAndAbandon(
      "GAP-P-710: Client::stop() did not return: it joins the stdio reader, which waits on a Router future that only the later abortAllInFlightRequests would complete");
  }

  // plan 6.5: stop() returned within the bound, and nothing it waits for is still running: the handler returned.
  CHECK(parked->finished.load());
}

// ---------------------------------------------------------------------------
// G-69: sendRequestAsync callbacks
// Model (M3, 6.3 Completion): a callback runs exactly once; stop() completes
// every pending operation before it returns; nothing is dropped silently.
// ---------------------------------------------------------------------------

TEST_CASE("client: a sendRequestAsync callback pending at stop() runs once with an error before stop() returns", "[concurrency][gap][cm-prefix][GAP-P-712]")
{
  SharedRig rig = startSharedClient();
  const auto probe = std::make_shared<CallbackProbe>();
  rig.client->sendRequestAsync("test/slow", JsonValue::object(), probeCallback(probe));
  // The request is on the wire; the peer never answers it.
  REQUIRE(rig.peer->waitForRequests("test/slow", 1U));

  rig.client->stop();

  CHECK(probe->calls.load() == 1);
  CHECK(probe->sawError.load());
}

TEST_CASE("client: sendRequestAsync whose send is refused with HTTP 403 calls its callback once with an error", "[concurrency][gap][cm-prefix][GAP-P-713]")
{
  const auto errors = std::make_shared<ReportedErrors>();
  SharedRig rig = startSharedClient(recordingOptions(errors));
  rig.peer->setResponder(
    [](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "test/denied")
      {
        throw mcp::transport::http::HttpStatusError(403, "forbidden");
      }
      return std::nullopt;
    });
  const auto probe = std::make_shared<CallbackProbe>();

  rig.client->sendRequestAsync("test/denied", JsonValue::object(), probeCallback(probe));

  CHECK(probe->calledFuture.wait_for(kPromptly) == std::future_status::ready);
  INFO("reported errors: " << errors->joined());
  CHECK(probe->calls.load() == 1);
  CHECK(probe->sawError.load());
  rig.client->stop();
}

TEST_CASE("client: sendRequestAsync on a stopped client does not drop the failure silently", "[concurrency][gap][cm-prefix][GAP-N-712]")
{
  SharedRig rig = startSharedClient();
  rig.client->stop();
  const auto probe = std::make_shared<CallbackProbe>();

  bool threw = false;
  try
  {
    rig.client->sendRequestAsync("test/after-stop", JsonValue::object(), probeCallback(probe));
  }
  catch (const std::exception &)
  {
    threw = true;
  }
  const bool called = !threw && probe->calledFuture.wait_for(kPromptly) == std::future_status::ready;

  // Either the call refuses, or its callback reports the failure.
  CHECK((threw || called));
  CHECK((threw || probe->sawError.load()));
}

// ---------------------------------------------------------------------------
// G-70: the server/discover probe gate
// Model (6.7): requests issued while the probe runs are queued, so a request
// from another thread never waits for the probe; no thread-id decides it.
// ---------------------------------------------------------------------------

TEST_CASE("client: a request handed from the discover probe's send to another thread does not wait for the probe", "[concurrency][gap][cm-prefix][GAP-N-711]")
{
  struct HandOff
  {
    std::thread worker;
    std::promise<void> returned;
    std::shared_future<void> returnedFuture = returned.get_future().share();
    bool returnedDuringProbe = false;
  };
  const auto handOff = std::make_shared<HandOff>();

  const auto peer = std::make_shared<ScriptedPeer>();
  auto client = mcp::client::Client::create();
  mcp::client::Client *const rawClient = client.get();
  // A user-written transport whose send() hands work to a second thread and
  // waits for it (bounded): the class of G-32.
  peer->setResponder(
    [rawClient, handOff](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "server/discover")
      {
        handOff->worker = std::thread(
          [rawClient, handOff]() -> void
          {
            std::future<mcp::jsonrpc::Response> reply = rawClient->sendRequest("tools/list", JsonValue::object());
            handOff->returned.set_value();
            static_cast<void>(reply.wait_for(kMustHappen));
          });
        handOff->returnedDuringProbe = handOff->returnedFuture.wait_for(kPromptly) == std::future_status::ready;
        return makeSuccess(request.id, makeDiscoverResult());
      }
      if (request.method == "tools/list")
      {
        return makeSuccess(request.id, makeToolsListResult());
      }
      return std::nullopt;
    });

  startStateless(*client, peer);
  REQUIRE(handOff->worker.joinable());
  handOff->worker.join();

  // sendRequest returned its future while the probe was still in flight ...
  CHECK(handOff->returnedDuringProbe);
  // ... and the request went out once.
  CHECK(peer->requestCount("tools/list") == 1U);
  client->stop();
}

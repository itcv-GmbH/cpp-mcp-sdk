// Acceptance tests for package CLI: the client core
// (.mydocs/plans/plan-concurrency-model.md, sections 6.7 and 8.7;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-061..CM-N-073).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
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

#include <boost/asio/post.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/client_subscription.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/transport/http/http_status_error.hpp>
#include <mcp/transport/transport.hpp>

#include "cm_support.hpp"

namespace
{

using mcp::client::Client;
using mcp::client::ClientProtocolMode;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::Response;

/// Upper bound for something that must happen; generous for a loaded machine.
constexpr auto kBound = std::chrono::seconds(10);

/// In-process peer of one Client. It records what the client sends and answers a request with
/// what the script returns, inside send(), on the thread that sends.
class ScriptedPeer final : public mcp::transport::Transport
{
public:
  using Script = std::function<std::optional<Response>(const Request &)>;

  auto bind(const std::shared_ptr<Client> &client) -> void
  {
    const std::scoped_lock lock(mutex_);
    client_ = client;
  }

  auto setScript(Script script) -> void
  {
    const std::scoped_lock lock(mutex_);
    script_ = std::move(script);
  }

  /// Called for every message the client sends, inside send(), on the thread that sends.
  auto setSendObserver(std::function<void(const Message &)> observer) -> void
  {
    const std::scoped_lock lock(mutex_);
    observer_ = std::move(observer);
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(Message message) -> void override
  {
    if (!running_.load())
    {
      throw std::runtime_error("ScriptedPeer is stopped");
    }

    Script script;
    std::function<void(const Message &)> observer;
    {
      const std::scoped_lock lock(mutex_);
      sent_.push_back(message);
      script = script_;
      observer = observer_;
    }
    if (observer)
    {
      observer(message);
    }

    const auto *request = std::get_if<Request>(&message);
    if (request == nullptr || !script)
    {
      return;
    }
    if (const std::optional<Response> response = script(*request); response.has_value())
    {
      deliverResponse(*response);
    }
  }

  /// Hands @p response to the client as if it had arrived from the wire.
  auto deliverResponse(const Response &response) -> void
  {
    std::visit([this](const auto &typed) -> void { deliver(Message {typed}); }, response);
  }

  /// Hands @p message to the client as if it had arrived from the wire.
  auto deliver(const Message &message) -> void
  {
    std::shared_ptr<Client> client;
    {
      const std::scoped_lock lock(mutex_);
      client = client_.lock();
    }
    if (client)
    {
      client->handleMessage(RequestContext {}, message);
    }
  }

  [[nodiscard]] auto sent() const -> std::vector<Message>
  {
    const std::scoped_lock lock(mutex_);
    return sent_;
  }

private:
  mutable std::mutex mutex_;
  std::weak_ptr<Client> client_;
  Script script_;
  std::function<void(const Message &)> observer_;
  std::vector<Message> sent_;
  std::atomic<bool> running_ {false};
};

/// A started client and its peer.
struct Rig
{
  std::shared_ptr<ScriptedPeer> peer = std::make_shared<ScriptedPeer>();
  std::shared_ptr<Client> client = Client::create();

  Rig()
  {
    peer->bind(client);
    client->attachTransport(peer);
    client->start();
  }
};

auto makeSuccess(const mcp::jsonrpc::RequestId &id, JsonValue result) -> Response
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = std::move(result);
  return Response {std::move(response)};
}

auto makeDiscoverResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
  result["supportedVersions"] = JsonValue::array();
  result["supportedVersions"].push_back(std::string(mcp::sdk::kProtocolVersion20260728));
  result["capabilities"] = JsonValue::object();
  return result;
}

/// A stateless client on a runtime of its own, not started, and its peer.
struct StatelessRig
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  std::shared_ptr<ScriptedPeer> peer = std::make_shared<ScriptedPeer>();
  std::shared_ptr<Client> client;

  explicit StatelessRig(std::shared_ptr<mcp::runtime::Runtime> ownRuntime)
    : runtime(std::move(ownRuntime))
  {
    mcp::lifecycle::session::SessionOptions options;
    options.runtime = runtime;
    client = Client::create(std::move(options));
    client->setProtocolMode(ClientProtocolMode::kStateless);
    peer->bind(client);
    client->attachTransport(peer);
  }
};

/// A runtime with one thread per executor.
auto makeSmallRuntime() -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  options.handlerThreads = 1;
  options.blockingThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

/// The requests for @p method among @p messages, in the order they were sent.
auto requestsFor(const std::vector<Message> &messages, std::string_view method) -> std::vector<Request>
{
  std::vector<Request> requests;
  for (const Message &message : messages)
  {
    if (const auto *request = std::get_if<Request>(&message); request != nullptr && request->method == method)
    {
      requests.push_back(*request);
    }
  }
  return requests;
}

template<typename Predicate>
auto eventually(Predicate &&predicate) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (predicate())
    {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

auto makeNotification(std::string method) -> Notification
{
  Notification notification;
  notification.method = std::move(method);
  return notification;
}

/// A transport that keeps what the client sends through asyncSend() and completes each send
/// when the test says so, from the test's thread.
class DeferringTransport final : public mcp::transport::Transport
{
public:
  struct Held
  {
    Message message;
    mcp::detail::Completion<void> completion;
  };

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(Message /*message*/) -> void override { throw std::logic_error("DeferringTransport: the SDK sends with asyncSend()"); }

  auto asyncSend(Message message, mcp::detail::Completion<void> completion) -> void override
  {
    const std::scoped_lock lock(mutex_);
    held_.push_back(Held {std::move(message), std::move(completion)});
  }

  /// The oldest send the transport still holds, once there is one.
  auto take() -> std::optional<Held>
  {
    const auto deadline = std::chrono::steady_clock::now() + kBound;
    for (;;)
    {
      {
        const std::scoped_lock lock(mutex_);
        if (!held_.empty())
        {
          Held held = std::move(held_.front());
          held_.erase(held_.begin());
          return held;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return std::nullopt;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

private:
  std::mutex mutex_;
  std::vector<Held> held_;
  std::atomic<bool> running_ {false};
};

/// What the client reported in the background.
struct Reports
{
  std::mutex mutex;
  std::vector<std::pair<std::string, std::string>> events;

  [[nodiscard]] auto messagesOf(std::string_view component) -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex);
    std::vector<std::string> messages;
    for (const auto &event : events)
    {
      if (event.first == component)
      {
        messages.push_back(event.second);
      }
    }
    return messages;
  }
};

/// A started stateless client over a DeferringTransport; the server/discover probe is done.
struct DeferringRig
{
  std::shared_ptr<Reports> reports = std::make_shared<Reports>();
  std::shared_ptr<DeferringTransport> transport = std::make_shared<DeferringTransport>();
  std::shared_ptr<Client> client;

  DeferringRig()
  {
    mcp::lifecycle::session::SessionOptions options;
    options.errorReporter = [sink = reports](const mcp::sdk::ErrorEvent &event) -> void
    {
      const std::scoped_lock lock(sink->mutex);
      sink->events.emplace_back(std::string(event.component()), std::string(event.message()));
    };
    client = Client::create(std::move(options));
    client->setProtocolMode(ClientProtocolMode::kStateless);
    client->attachTransport(transport);

    std::thread starter([owner = client]() -> void { owner->start(); });
    std::optional<DeferringTransport::Held> probe = transport->take();
    if (!probe.has_value())
    {
      cm_support::failAndAbandon("the client did not send its server/discover probe");
    }
    probe->completion.complete();
    client->handleMessage(RequestContext {}, toMessage(makeSuccess(std::get<Request>(probe->message).id, makeDiscoverResult())));
    starter.join();
  }

  static auto toMessage(const Response &response) -> Message
  {
    if (const auto *success = std::get_if<mcp::jsonrpc::SuccessResponse>(&response); success != nullptr)
    {
      return Message {*success};
    }
    return Message {std::get<mcp::jsonrpc::ErrorResponse>(response)};
  }
};

auto sendFailure(const std::string &detail) -> mcp::detail::Completion<void>::Error
{
  return mcp::detail::Completion<void>::Error::failed(detail, std::make_exception_ptr(std::runtime_error(detail)));
}

auto makeInitializeResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  result["capabilities"] = JsonValue::object();
  result["serverInfo"] = JsonValue::object();
  result["serverInfo"]["name"] = "peer";
  result["serverInfo"]["version"] = "1.0.0";
  return result;
}

constexpr std::string_view kStreamMethod = "notifications/test/stream";

auto toolsFilter() -> mcp::server::SubscriptionFilter
{
  mcp::server::SubscriptionFilter filter;
  filter.toolsListChanged = true;
  return filter;
}

/// A notification on the stream of the listen request @p id; @p sequence numbers it.
auto makeStreamNotification(const mcp::jsonrpc::RequestId &id, std::string_view method, int sequence = 0) -> Notification
{
  JsonValue meta = JsonValue::object();
  if (const auto *number = std::get_if<std::int64_t>(&id); number != nullptr)
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = *number;
  }
  else
  {
    meta[std::string(mcp::sdk::kMetaSubscriptionIdKey)] = std::get<std::string>(id);
  }

  JsonValue params = JsonValue::object();
  params["_meta"] = std::move(meta);
  params["n"] = sequence;
  if (method == mcp::server::kSubscriptionsAcknowledgedNotificationMethod)
  {
    params["notifications"] = mcp::server::subscriptionFilterToJson(toolsFilter());
  }

  Notification notification;
  notification.method = std::string(method);
  notification.params = std::move(params);
  return notification;
}

/// Plays a 2026-07-28 server with subscriptions: answers server/discover and acknowledges every
/// subscriptions/listen inside the send of its request, leaving the stream open. @p onListen
/// runs first, on the thread that sends the request.
auto listeningScript(const std::weak_ptr<ScriptedPeer> &weakPeer, std::function<void()> onListen = {}) -> ScriptedPeer::Script
{
  return [weakPeer, onListen = std::move(onListen)](const Request &request) -> std::optional<Response>
  {
    if (request.method == "server/discover")
    {
      return makeSuccess(request.id, makeDiscoverResult());
    }
    if (request.method == "subscriptions/listen")
    {
      if (onListen)
      {
        onListen();
      }
      if (const std::shared_ptr<ScriptedPeer> peer = weakPeer.lock())
      {
        peer->deliver(Message {makeStreamNotification(request.id, mcp::server::kSubscriptionsAcknowledgedNotificationMethod)});
      }
    }
    return std::nullopt;
  };
}

/// The thread that runs what is posted to @p executor, which has one thread.
template<typename Executor>
auto threadOf(const Executor &executor) -> std::thread::id
{
  const auto id = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> result = id->get_future();
  boost::asio::post(executor, [id]() -> void { id->set_value(std::this_thread::get_id()); });
  return result.get();
}

}  // namespace

TEST_CASE("client: stop() in a notification handler returns while another thread is stopping the client", "[concurrency][cm]")
{
  Rig rig;

  struct HandlerState
  {
    std::promise<void> entered;
    std::promise<void> returned;
    std::atomic<bool> threw {false};
  };
  const auto state = std::make_shared<HandlerState>();
  std::future<void> entered = state->entered.get_future();
  std::future<void> returned = state->returned.get_future();

  const std::weak_ptr<Client> weakClient = rig.client;
  const std::shared_ptr<ScriptedPeer> peer = rig.peer;
  rig.client->registerNotificationHandler("test/stop",
                                          [weakClient, peer, state](const RequestContext &, const Notification &) -> void
                                          {
                                            const std::shared_ptr<Client> owner = weakClient.lock();
                                            if (!owner)
                                            {
                                              return;
                                            }
                                            state->entered.set_value();
                                            // The other thread's stop() stops the transport before it waits for this handler:
                                            // once the transport is down, that stop() is under way.
                                            const auto deadline = std::chrono::steady_clock::now() + kBound;
                                            while (peer->isRunning() && std::chrono::steady_clock::now() < deadline)
                                            {
                                              std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                            }
                                            try
                                            {
                                              owner->stop();
                                            }
                                            catch (...)
                                            {
                                              state->threw.store(true);
                                            }
                                            state->returned.set_value();
                                          });

  rig.peer->deliver(Message {makeNotification("test/stop")});
  REQUIRE(entered.wait_for(kBound) == std::future_status::ready);

  if (!cm_support::completesWithin(kBound, [client = rig.client]() -> void { client->stop(); }))
  {
    cm_support::failAndAbandon("Client::stop() did not return while a notification handler of the client was calling stop() too");
  }

  // stop() waits for the handler, whose own stop() has returned by then.
  CHECK(returned.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
  CHECK_FALSE(state->threw.load());
}

TEST_CASE("client: 1000 outstanding sendRequestAsync requests use no thread per request", "[concurrency][cm][CM-P-061]")
{
  constexpr int kRequests = 1000;
  constexpr int kAnswered = 10;

  // Three threads in all: a request that needed one of its own could not be watched.
  StatelessRig rig(makeSmallRuntime());
  rig.peer->setScript(
    [](const Request &request) -> std::optional<Response>
    {
      if (request.method == "server/discover")
      {
        return makeSuccess(request.id, makeDiscoverResult());
      }
      return std::nullopt;  // test/slow is answered by the test, or never
    });
  rig.client->start();

  struct Outcomes
  {
    std::mutex mutex;
    std::vector<int> successOrder;
    std::vector<int> calls = std::vector<int>(static_cast<std::size_t>(kRequests), 0);
    int errors = 0;
  };
  const auto outcomes = std::make_shared<Outcomes>();

  for (int index = 0; index < kRequests; ++index)
  {
    JsonValue params = JsonValue::object();
    params["n"] = index;
    rig.client->sendRequestAsync("test/slow",
                                 std::move(params),
                                 [outcomes, index](const Response &response) -> void
                                 {
                                   const std::scoped_lock lock(outcomes->mutex);
                                   ++outcomes->calls[static_cast<std::size_t>(index)];
                                   if (std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response))
                                   {
                                     outcomes->successOrder.push_back(index);
                                   }
                                   else
                                   {
                                     ++outcomes->errors;
                                   }
                                 });
  }

  // Every request is on the wire, sent by the thread that asked.
  const std::vector<Request> sent = requestsFor(rig.peer->sent(), "test/slow");
  REQUIRE(sent.size() == static_cast<std::size_t>(kRequests));

  // The last requests are answered first, while all the others stay outstanding.
  std::vector<int> answered;
  for (int offset = 0; offset < kAnswered; ++offset)
  {
    const Request &request = sent[static_cast<std::size_t>(kRequests - 1 - offset)];
    answered.push_back((*request.params)["n"].as<int>());
    rig.peer->deliverResponse(makeSuccess(request.id, JsonValue::object()));
  }

  REQUIRE(eventually(
    [&outcomes]() -> bool
    {
      const std::scoped_lock lock(outcomes->mutex);
      return outcomes->successOrder.size() == static_cast<std::size_t>(kAnswered);
    }));
  {
    // Callbacks run one at a time, in the order the responses arrived.
    const std::scoped_lock lock(outcomes->mutex);
    CHECK(outcomes->successOrder == answered);
    CHECK(outcomes->errors == 0);
  }

  rig.client->stop();

  // stop() answered what was still outstanding: every callback has run, once.
  const std::scoped_lock lock(outcomes->mutex);
  CHECK(outcomes->errors == kRequests - kAnswered);
  CHECK(std::all_of(outcomes->calls.begin(), outcomes->calls.end(), [](int calls) -> bool { return calls == 1; }));
}

TEST_CASE("client: a request issued during the discover probe is sent once, after it", "[concurrency][cm][CM-P-064]")
{
  StatelessRig rig(makeSmallRuntime());
  rig.peer->setScript(
    [](const Request &request) -> std::optional<Response>
    {
      if (request.method == "tools/list")
      {
        JsonValue result = JsonValue::object();
        result["resultType"] = std::string(mcp::sdk::kResultTypeComplete);
        result["tools"] = JsonValue::array();
        return makeSuccess(request.id, std::move(result));
      }
      return std::nullopt;  // server/discover is answered by the test
    });

  // start() waits for the probe, which the peer leaves unanswered for now.
  std::promise<void> started;
  std::future<void> startReturned = started.get_future();
  std::thread starter(
    [client = rig.client, &started]() -> void
    {
      client->start();
      started.set_value();
    });
  const auto peer = rig.peer;
  const bool probeSent = eventually([&peer]() -> bool { return requestsFor(peer->sent(), "server/discover").size() == 1U; });

  // A request issued now does not wait for the probe, and is not sent before it has ended.
  struct Outcome
  {
    std::atomic<int> calls {0};
    std::atomic<bool> success {false};
  };
  const auto outcome = std::make_shared<Outcome>();
  const bool issuedWithoutWaiting =
    cm_support::completesWithin(kBound,
                                [client = rig.client, outcome]() -> void
                                {
                                  client->sendRequestAsync("tools/list",
                                                           JsonValue::object(),
                                                           [outcome](const Response &response) -> void
                                                           {
                                                             outcome->success.store(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
                                                             outcome->calls.fetch_add(1);
                                                           });
                                });
  const std::size_t sentDuringProbe = requestsFor(rig.peer->sent(), "tools/list").size();

  const std::vector<Request> probes = requestsFor(rig.peer->sent(), "server/discover");
  if (!probes.empty())
  {
    rig.peer->deliverResponse(makeSuccess(probes.front().id, makeDiscoverResult()));
  }
  const bool startDone = startReturned.wait_for(kBound) == std::future_status::ready;
  if (!startDone)
  {
    cm_support::failAndAbandon("Client::start() did not return after the server/discover probe was answered");
  }
  starter.join();

  REQUIRE(probeSent);
  REQUIRE(issuedWithoutWaiting);
  CHECK(sentDuringProbe == 0U);
  REQUIRE(eventually([&outcome]() -> bool { return outcome->calls.load() == 1; }));
  CHECK(outcome->success.load());

  // One probe, then the request, once.
  std::vector<std::string> methods;
  for (const Message &message : rig.peer->sent())
  {
    if (const auto *request = std::get_if<Request>(&message); request != nullptr)
    {
      methods.push_back(request->method);
    }
  }
  CHECK(methods == std::vector<std::string> {"server/discover", "tools/list"});

  rig.client->stop();
  CHECK(outcome->calls.load() == 1);
}

TEST_CASE("client: a transport that completes a send later decides the request it carried", "[concurrency][cm]")
{
  DeferringRig rig;

  SECTION("a failure reported later fails the request with what the transport reported")
  {
    std::future<Response> pending = rig.client->sendRequest("test/slow", JsonValue::object());
    std::optional<DeferringTransport::Held> held = rig.transport->take();
    REQUIRE(held.has_value());
    CHECK(pending.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

    std::thread reporter([&held]() -> void { held->completion.fail(sendFailure("link down")); });
    reporter.join();

    REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
    const Response response = pending.get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
    REQUIRE(error != nullptr);
    CHECK(error->error.message == "Failed to send outbound request.");
    REQUIRE(error->error.data.has_value());
    CHECK(error->error.data->as<std::string>() == "link down");
  }

  SECTION("an authorization failure reported later reaches the caller as the transport threw it")
  {
    std::future<Response> pending = rig.client->sendRequest("test/slow", JsonValue::object());
    std::optional<DeferringTransport::Held> held = rig.transport->take();
    REQUIRE(held.has_value());

    const mcp::transport::http::HttpStatusError refused(401, "HTTP 401", {"Bearer realm=\"test\""});
    held->completion.fail(mcp::detail::Completion<void>::Error::failed(refused.what(), std::make_exception_ptr(refused)));

    REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
    try
    {
      static_cast<void>(pending.get());
      FAIL("the future of a request refused with HTTP 401 held a response");
    }
    catch (const mcp::transport::http::HttpStatusError &thrown)
    {
      CHECK(thrown.statusCode() == 401);
    }
  }

  SECTION("a failure reported after the response arrived changes nothing")
  {
    std::future<Response> pending = rig.client->sendRequest("test/slow", JsonValue::object());
    std::optional<DeferringTransport::Held> held = rig.transport->take();
    REQUIRE(held.has_value());

    rig.client->handleMessage(RequestContext {}, DeferringRig::toMessage(makeSuccess(std::get<Request>(held->message).id, JsonValue::object())));
    REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
    held->completion.fail(sendFailure("too late"));

    CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(pending.get()));
    CHECK(rig.reports->messagesOf("Client::dispatchOutboundMessage").empty());
  }

  SECTION("the answer to a request of the peer that could not be sent is reported")
  {
    rig.client->registerRequestHandler("test/echo",
                                       [](const RequestContext &, const Request &request, mcp::jsonrpc::Responder responder) -> void
                                       { static_cast<void>(responder.respond(makeSuccess(request.id, JsonValue::object()))); });
    Request fromPeer;
    fromPeer.id = mcp::jsonrpc::RequestId {std::int64_t {900}};
    fromPeer.method = "test/echo";
    fromPeer.params = JsonValue::object();
    rig.client->handleMessage(RequestContext {}, Message {fromPeer});

    std::optional<DeferringTransport::Held> held = rig.transport->take();
    REQUIRE(held.has_value());
    REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(held->message));
    held->completion.fail(sendFailure("pipe closed"));

    const auto reports = rig.reports;
    REQUIRE(eventually([&reports]() -> bool { return !reports->messagesOf("Client::dispatchOutboundMessage").empty(); }));
    CHECK(rig.reports->messagesOf("Client::dispatchOutboundMessage") == std::vector<std::string> {"pipe closed"});
  }

  SECTION("stop() does not wait for a send the transport never completes")
  {
    std::future<Response> pending = rig.client->sendRequest("test/slow", JsonValue::object());
    std::optional<DeferringTransport::Held> held = rig.transport->take();
    REQUIRE(held.has_value());

    if (!cm_support::completesWithin(kBound, [client = rig.client]() -> void { client->stop(); }))
    {
      cm_support::failAndAbandon("Client::stop() waited for a send its transport had not completed");
    }
    REQUIRE(pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pending.get()));

    // What the transport reports now has nothing left to decide, also once the client is gone.
    rig.client.reset();
    held->completion.fail(sendFailure("after the end"));
    CHECK(rig.reports->messagesOf("Client::dispatchOutboundMessage").empty());
  }

  rig.client.reset();
}

TEST_CASE("client: the answer to initialize waits for notifications/initialized without holding the thread that delivered it", "[concurrency][cm]")
{
  const auto transport = std::make_shared<DeferringTransport>();
  const std::shared_ptr<Client> client = Client::create();
  client->attachTransport(transport);
  client->start();

  std::future<Response> initialized = client->initialize();
  std::optional<DeferringTransport::Held> request = transport->take();
  REQUIRE(request.has_value());
  REQUIRE(std::holds_alternative<Request>(request->message));
  request->completion.complete();

  // The thread that delivers the answer comes back while the transport still holds the notification.
  const Message answer = DeferringRig::toMessage(makeSuccess(std::get<Request>(request->message).id, makeInitializeResult()));
  if (!cm_support::completesWithin(kBound, [client, answer]() -> void { client->handleMessage(RequestContext {}, answer); }))
  {
    cm_support::failAndAbandon("Client::handleMessage() waited for its transport to send notifications/initialized");
  }
  std::optional<DeferringTransport::Held> notification = transport->take();
  REQUIRE(notification.has_value());
  const auto *sent = std::get_if<Notification>(&notification->message);
  REQUIRE(sent != nullptr);
  CHECK(sent->method == "notifications/initialized");
  // A request that follows the answer must not overtake the notification.
  CHECK(initialized.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

  SECTION("the request is answered once the notification has been sent")
  {
    notification->completion.complete();
    REQUIRE(initialized.wait_for(kBound) == std::future_status::ready);
    CHECK(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));
  }

  SECTION("the request fails when the notification could not be sent")
  {
    notification->completion.fail(sendFailure("link down"));
    REQUIRE(initialized.wait_for(kBound) == std::future_status::ready);
    const Response response = initialized.get();
    const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&response);
    REQUIRE(error != nullptr);
    CHECK(error->error.message == "Failed to send notifications/initialized: link down");
  }

  client->stop();
}

TEST_CASE("client: the handler of a listen stream runs on the handler executor; cancel() does not wait for it and stop() does", "[concurrency][cm]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  StatelessRig rig(runtime);
  rig.peer->setScript(listeningScript(rig.peer));
  rig.client->start();
  const std::thread::id handlerThread = threadOf(runtime->handlerExecutor());

  struct HandlerState
  {
    std::mutex mutex;
    std::vector<int> seen;
    std::vector<std::thread::id> threads;
    std::promise<void> entered;
    std::once_flag enteredOnce;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> running {false};
  };
  const auto state = std::make_shared<HandlerState>();
  std::future<void> entered = state->entered.get_future();

  const std::shared_ptr<mcp::client::ClientSubscription> subscription = rig.client->listen(toolsFilter(),
                                                                                           [state](const RequestContext &, const Notification &notification) -> void
                                                                                           {
                                                                                             if (notification.method != kStreamMethod)
                                                                                             {
                                                                                               return;
                                                                                             }
                                                                                             {
                                                                                               const std::scoped_lock lock(state->mutex);
                                                                                               state->seen.push_back((*notification.params)["n"].as<int>());
                                                                                               state->threads.push_back(std::this_thread::get_id());
                                                                                             }
                                                                                             state->running.store(true);
                                                                                             std::call_once(state->enteredOnce, [&state]() -> void { state->entered.set_value(); });
                                                                                             static_cast<void>(state->released.wait_for(kBound));
                                                                                             state->running.store(false);
                                                                                           });
  const mcp::jsonrpc::RequestId id = subscription->subscriptionId();

  // Three notifications arrive on this thread. None runs the handler here: every delivery
  // returns, although the first notification is still in its handler.
  for (int sequence = 1; sequence <= 3; ++sequence)
  {
    rig.peer->deliver(Message {makeStreamNotification(id, kStreamMethod, sequence)});
  }
  REQUIRE(entered.wait_for(kBound) == std::future_status::ready);
  REQUIRE(state->running.load());

  // cancel() does not wait for the call in progress ...
  if (!cm_support::completesWithin(std::chrono::seconds(2), [subscription]() -> void { subscription->cancel(); }))
  {
    state->release.set_value();
    cm_support::failAndAbandon("ClientSubscription::cancel() waited for a handler call in progress");
  }
  CHECK(state->running.load());

  // ... and stop() does.
  const auto stopped = std::make_shared<std::promise<void>>();
  std::future<void> stopReturned = stopped->get_future();
  std::thread stopper(
    [client = rig.client, stopped]() -> void
    {
      client->stop();
      stopped->set_value();
    });
  CHECK(stopReturned.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
  state->release.set_value();
  if (stopReturned.wait_for(kBound) != std::future_status::ready)
  {
    stopper.detach();
    cm_support::failAndAbandon("Client::stop() did not return after the handler of a listen stream had returned");
  }
  stopper.join();

  const std::scoped_lock lock(state->mutex);
  // What was queued behind the call in progress found no handler any more.
  CHECK(state->seen == std::vector<int> {1});
  REQUIRE(state->threads.size() == 1);
  CHECK(state->threads.front() == handlerThread);
}

TEST_CASE("client: listen() sends its request on the calling thread", "[concurrency][cm]")
{
  constexpr std::size_t kStreams = 8;

  StatelessRig rig(makeSmallRuntime());
  struct Sends
  {
    std::mutex mutex;
    std::vector<std::thread::id> threads;
  };
  const auto sends = std::make_shared<Sends>();
  rig.peer->setScript(listeningScript(rig.peer,
                                      [sends]() -> void
                                      {
                                        const std::scoped_lock lock(sends->mutex);
                                        sends->threads.push_back(std::this_thread::get_id());
                                      }));
  rig.client->start();

  std::vector<std::shared_ptr<mcp::client::ClientSubscription>> subscriptions;
  for (std::size_t index = 0; index < kStreams; ++index)
  {
    subscriptions.push_back(rig.client->listen(toolsFilter(), nullptr));
  }

  {
    // No stream has a thread of its own that sends for it.
    const std::scoped_lock lock(sends->mutex);
    CHECK(sends->threads == std::vector<std::thread::id>(kStreams, std::this_thread::get_id()));
  }
  CHECK(std::all_of(subscriptions.begin(), subscriptions.end(), [](const auto &subscription) -> bool { return subscription->isActive(); }));

  rig.client->stop();
  CHECK(std::none_of(subscriptions.begin(), subscriptions.end(), [](const auto &subscription) -> bool { return subscription->isActive(); }));
}

TEST_CASE("client: a listen that times out is ended on the blocking executor, not on the thread of its timer", "[concurrency][cm]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  StatelessRig rig(runtime);

  // The thread that sends the cancellation of the stream.
  const auto cancelThread = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> cancelSentOn = cancelThread->get_future();
  rig.peer->setSendObserver(
    [cancelThread, once = std::make_shared<std::once_flag>()](const Message &message) -> void
    {
      const auto *notification = std::get_if<Notification>(&message);
      if (notification != nullptr && notification->method == "notifications/cancelled")
      {
        std::call_once(*once, [&cancelThread]() -> void { cancelThread->set_value(std::this_thread::get_id()); });
      }
    });
  rig.peer->setScript(listeningScript(rig.peer));
  rig.client->start();
  const std::thread::id ioThread = threadOf(runtime->ioExecutor());
  const std::thread::id blockingThread = threadOf(runtime->blockingExecutor());

  JsonValue params = JsonValue::object();
  params["notifications"] = mcp::server::subscriptionFilterToJson(toolsFilter());
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(50);
  options.cancelOnTimeout = true;
  auto listen = rig.client->dispatchSubscriptionListen(std::move(params), options, nullptr);

  REQUIRE(cancelSentOn.wait_for(kBound) == std::future_status::ready);
  const std::thread::id sender = cancelSentOn.get();
  CHECK(sender != ioThread);
  CHECK(sender == blockingThread);

  REQUIRE(listen.second.wait_for(kBound) == std::future_status::ready);
  const Response ended = listen.second.get();
  const auto *error = std::get_if<mcp::jsonrpc::ErrorResponse>(&ended);
  REQUIRE(error != nullptr);
  CHECK(error->error.message == "Request timed out.");

  rig.client->stop();
}

namespace
{

/// The calls a client makes into the application on the handler executor.
enum class CallbackKind : std::uint8_t
{
  kRequestHandler,
  kNotificationHandler,
  kResponseCallback,
  kStreamHandler,
};

constexpr std::array<CallbackKind, 4> kCallbackKinds {
  CallbackKind::kRequestHandler, CallbackKind::kNotificationHandler, CallbackKind::kResponseCallback, CallbackKind::kStreamHandler};

auto nameOf(CallbackKind kind) -> std::string_view
{
  switch (kind)
  {
    case CallbackKind::kRequestHandler:
      return "request handler";
    case CallbackKind::kNotificationHandler:
      return "notification handler";
    case CallbackKind::kResponseCallback:
      return "response callback";
    case CallbackKind::kStreamHandler:
      return "handler of a listen stream";
  }
  return "unknown";
}

constexpr std::string_view kActRequestMethod = "test/act";
constexpr std::string_view kActNotificationMethod = "notifications/test/act";
constexpr std::string_view kAskMethod = "test/ask";

/// A stateless client on a runtime of one thread per executor whose every callback kind runs
/// the same action. The peer acknowledges a listen and answers test/ask inside the send.
struct CallbackRig
{
  std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  StatelessRig stateless {runtime};
  std::thread::id handlerThread;
  std::shared_ptr<mcp::client::ClientSubscription> subscription;
  /// What every callback kind runs.
  std::function<void()> action;

  explicit CallbackRig(std::function<void()> actionToRun)
    : action(std::move(actionToRun))
  {
    stateless.peer->setScript(
      [listening = listeningScript(stateless.peer)](const Request &request) -> std::optional<Response>
      {
        if (request.method == kAskMethod)
        {
          return makeSuccess(request.id, JsonValue::object());
        }
        return listening(request);
      });
    stateless.client->start();
    handlerThread = threadOf(runtime->handlerExecutor());

    const std::function<void()> run = action;
    stateless.client->registerRequestHandler(std::string(kActRequestMethod),
                                             [run](const RequestContext &, const Request &request) -> std::future<Response>
                                             {
                                               run();
                                               std::promise<Response> answer;
                                               answer.set_value(makeSuccess(request.id, JsonValue::object()));
                                               return answer.get_future();
                                             });
    stateless.client->registerNotificationHandler(std::string(kActNotificationMethod), [run](const RequestContext &, const Notification &) -> void { run(); });
    subscription = stateless.client->listen(toolsFilter(),
                                            [run](const RequestContext &, const Notification &notification) -> void
                                            {
                                              if (notification.method == kStreamMethod)
                                              {
                                                run();
                                              }
                                            });
  }

  /// Makes the client call the application once, through @p kind. Uses @p client, which the
  /// caller keeps alive for the duration of this call.
  auto trigger(CallbackKind kind, Client &client) const -> void
  {
    switch (kind)
    {
      case CallbackKind::kRequestHandler:
      {
        Request request;
        request.id = std::string("act-1");
        request.method = std::string(kActRequestMethod);
        request.params = JsonValue::object();
        client.handleMessage(RequestContext {}, Message {request});
        return;
      }
      case CallbackKind::kNotificationHandler:
        client.handleMessage(RequestContext {}, Message {makeNotification(std::string(kActNotificationMethod))});
        return;
      case CallbackKind::kResponseCallback:
        client.sendRequestAsync(std::string(kAskMethod), JsonValue::object(), [run = action](const Response &) -> void { run(); });
        return;
      case CallbackKind::kStreamHandler:
        client.handleMessage(RequestContext {}, Message {makeStreamNotification(subscription->subscriptionId(), kStreamMethod)});
        return;
    }
  }
};

}  // namespace

TEST_CASE("client: stop from each callback kind throws nothing and no callback starts afterwards", "[concurrency][cm][CM-N-065]")
{
  for (const CallbackKind kind : kCallbackKinds)
  {
    CAPTURE(nameOf(kind));

    struct Outcome
    {
      std::weak_ptr<Client> client;
      std::promise<void> returned;
      std::atomic<bool> stopped {false};
      std::atomic<bool> threw {false};
      std::atomic<int> calls {0};
      std::atomic<int> late {0};
    };
    const auto outcome = std::make_shared<Outcome>();
    std::future<void> returned = outcome->returned.get_future();

    const std::function<void()> action = [outcome]() -> void
    {
      if (outcome->stopped.load())
      {
        outcome->late.fetch_add(1);
        return;
      }
      if (outcome->calls.fetch_add(1) != 0)
      {
        return;
      }
      if (const std::shared_ptr<Client> client = outcome->client.lock())
      {
        try
        {
          client->stop();
        }
        catch (...)
        {
          outcome->threw.store(true);
        }
      }
      outcome->stopped.store(true);
      outcome->returned.set_value();
    };

    CallbackRig rig(action);
    outcome->client = rig.stateless.client;

    rig.trigger(kind, *rig.stateless.client);
    if (returned.wait_for(kBound) != std::future_status::ready)
    {
      cm_support::failAndAbandon("Client::stop() did not return in a " + std::string(nameOf(kind)));
    }
    CHECK_FALSE(outcome->threw.load());

    // The peer goes on talking: nothing of it reaches the application any more.
    for (const CallbackKind later : {CallbackKind::kRequestHandler, CallbackKind::kNotificationHandler, CallbackKind::kStreamHandler})
    {
      try
      {
        rig.trigger(later, *rig.stateless.client);
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
      {
        // A stopped client may refuse the message.
      }
    }
    // The handler executor has run whatever was posted to it before this.
    static_cast<void>(threadOf(rig.runtime->handlerExecutor()));
    CHECK(outcome->late.load() == 0);
    CHECK(outcome->calls.load() == 1);

    rig.stateless.client->stop();
  }
}

namespace
{

struct DropResult
{
  bool destroyed = false;
  std::thread::id destroyedOn;
  std::thread::id handlerThread;
};

/// Sets its promise, with the thread, when destroyed.
class DestroyedOn
{
public:
  explicit DestroyedOn(std::shared_ptr<std::promise<std::thread::id>> destroyed)
    : destroyed_(std::move(destroyed))
  {
  }
  ~DestroyedOn() { destroyed_->set_value(std::this_thread::get_id()); }

  DestroyedOn(const DestroyedOn &) = delete;
  auto operator=(const DestroyedOn &) -> DestroyedOn & = delete;
  DestroyedOn(DestroyedOn &&) = delete;
  auto operator=(DestroyedOn &&) -> DestroyedOn & = delete;

private:
  std::shared_ptr<std::promise<std::thread::id>> destroyed_;
};

/// Releases the last handle of a client inside a call of @p kind and reports where a handler
/// functor the client held was destroyed.
auto dropInsideCallback(CallbackKind kind) -> DropResult
{
  struct Drop
  {
    std::shared_ptr<Client> last;
    std::promise<void> triggered;
    std::shared_future<void> triggerReturned = triggered.get_future().share();
    std::atomic<int> calls {0};
  };
  const auto drop = std::make_shared<Drop>();

  const std::function<void()> action = [drop]() -> void
  {
    if (drop->calls.fetch_add(1) != 0)
    {
      return;
    }
    // Not before the test thread has let go of the client it triggered this call through.
    static_cast<void>(drop->triggerReturned.wait_for(kBound));
    drop->last.reset();
  };

  CallbackRig rig(action);

  const auto destroyed = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> destroyedOn = destroyed->get_future();
  rig.stateless.client->registerNotificationHandler(
    "notifications/test/marker", [marker = std::make_shared<DestroyedOn>(destroyed)](const RequestContext &, const Notification &) -> void { static_cast<void>(marker); });

  Client *const client = rig.stateless.client.get();
  drop->last = std::move(rig.stateless.client);
  rig.trigger(kind, *client);
  drop->triggered.set_value();

  DropResult result;
  result.handlerThread = rig.handlerThread;
  if (destroyedOn.wait_for(kBound) == std::future_status::ready)
  {
    result.destroyed = true;
    result.destroyedOn = destroyedOn.get();
  }
  return result;
}

}  // namespace

TEST_CASE("client: the last handle dropped inside a callback destroys the client without a reaper", "[concurrency][cm][CM-P-068]")
{
  for (const CallbackKind kind : kCallbackKinds)
  {
    CAPTURE(nameOf(kind));
    CHECK(dropInsideCallback(kind).destroyed);
  }
}

TEST_CASE("client: no deferred deletion and no reaper thread exist after a client is dropped in a callback", "[concurrency][cm][CM-N-072]")
{
  for (const CallbackKind kind : kCallbackKinds)
  {
    CAPTURE(nameOf(kind));
    const DropResult result = dropInsideCallback(kind);
    REQUIRE(result.destroyed);
    // The thread that ran the callback destroyed what the client held; no other thread exists for it.
    CHECK(result.destroyedOn == result.handlerThread);
  }
}

TEST_CASE("client: session accessors are safe during initialize", "[concurrency][cm][CM-P-067]")
{
  const Rig rig;
  std::future<Response> initialized = rig.client->initialize();
  const std::vector<Request> sent = requestsFor(rig.peer->sent(), "initialize");
  REQUIRE(sent.size() == 1);

  // Reads every accessor of the negotiated state, over and over, while the answer is handled.
  // Each value it sees is whole: the empty one, or the negotiated one.
  const std::string_view negotiatedVersion = mcp::sdk::kProtocolVersion20251125;
  std::atomic<bool> stopReading {false};
  std::atomic<std::size_t> reads {0};
  std::atomic<bool> whole {true};
  std::thread reader(
    [&rig, &stopReading, &reads, &whole, negotiatedVersion]() -> void
    {
      const std::shared_ptr<mcp::lifecycle::Session> session = rig.client->session();
      while (!stopReading.load())
      {
        const auto parameters = rig.client->negotiatedParameters();
        const auto version = rig.client->negotiatedProtocolVersion();
        const auto serverCapabilities = rig.client->negotiatedServerCapabilities();
        const auto clientCapabilities = rig.client->negotiatedClientCapabilities();
        const auto &sessionParameters = session->negotiatedParameters();
        const auto sessionVersion = session->negotiatedProtocolVersion();
        static_cast<void>(rig.client->selectedProtocolVersion());
        static_cast<void>(serverCapabilities);
        static_cast<void>(clientCapabilities);

        const bool allWhole = (!parameters.has_value() || parameters->protocolVersion() == negotiatedVersion) && (!version.has_value() || *version == negotiatedVersion)
          && (!sessionParameters.has_value() || sessionParameters->protocolVersion() == negotiatedVersion) && (!sessionVersion.has_value() || *sessionVersion == negotiatedVersion);
        if (!allWhole)
        {
          whole.store(false);
        }
        reads.fetch_add(1);
      }
    });

  REQUIRE(eventually([&reads]() -> bool { return reads.load() > 0; }));
  rig.peer->deliverResponse(makeSuccess(sent.front().id, makeInitializeResult()));
  const bool answered = initialized.wait_for(kBound) == std::future_status::ready;
  const std::size_t readsAtAnswer = reads.load();
  const bool readAfterwards = eventually([&reads, readsAtAnswer]() -> bool { return reads.load() > readsAtAnswer + 100; });
  stopReading.store(true);
  reader.join();

  REQUIRE(answered);
  CHECK(readAfterwards);
  CHECK(whole.load());
  CHECK(rig.client->negotiatedProtocolVersion() == std::optional<std::string_view>(negotiatedVersion));
  rig.client->stop();
}

TEST_CASE("client: an accessor never returns a view into state a later initialize replaces", "[concurrency][cm][CM-N-071]")
{
  const Rig rig;
  const std::shared_ptr<mcp::lifecycle::Session> session = rig.client->session();

  const std::optional<mcp::lifecycle::session::NegotiatedParameters> &before = session->negotiatedParameters();
  REQUIRE_FALSE(before.has_value());

  std::future<Response> initialized = rig.client->initialize();
  const std::vector<Request> sent = requestsFor(rig.peer->sent(), "initialize");
  REQUIRE(sent.size() == 1);
  rig.peer->deliverResponse(makeSuccess(sent.front().id, makeInitializeResult()));
  REQUIRE(initialized.wait_for(kBound) == std::future_status::ready);

  // What an accessor returned is the state of that moment: the negotiation published a new
  // value next to it instead of writing into it.
  CHECK_FALSE(before.has_value());
  const std::optional<mcp::lifecycle::session::NegotiatedParameters> &after = session->negotiatedParameters();
  REQUIRE(after.has_value());
  CHECK(&after != &before);

  const std::optional<std::string_view> version = session->negotiatedProtocolVersion();
  REQUIRE(version.has_value());
  rig.client->stop();
  // The view outlives the stop of the client; it lives as long as the session.
  CHECK(*version == mcp::sdk::kProtocolVersion20251125);
  CHECK(after->protocolVersion() == mcp::sdk::kProtocolVersion20251125);
}

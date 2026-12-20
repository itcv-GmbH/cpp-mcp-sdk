// Acceptance tests for package CLI: the client core
// (.mydocs/plans/plan-concurrency-model.md, sections 6.7 and 8.7;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-060..CM-N-073).

#include <algorithm>
#include <array>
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
#include <mcp/mrtr/core_types.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/call_tool_result.hpp>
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

/// A stateless client on a runtime of its own, not started, and its peer. The runtime is shut
/// down on the case's thread when the rig goes (see cm_support::ShutDownOnExit).
struct StatelessRig
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  /// After `runtime`, before the client: shuts the runtime down once the client is gone.
  cm_support::ShutDownOnExit<mcp::runtime::Runtime> shutDownOnExit {runtime};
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
  // Every executor has run something: the threads of the runtime exist.
  static_cast<void>(threadOf(rig.runtime->ioExecutor()));
  static_cast<void>(threadOf(rig.runtime->handlerExecutor()));
  static_cast<void>(threadOf(rig.runtime->blockingExecutor()));
  const long threadsBefore = cm_support::processThreadCount();

  struct Outcomes
  {
    std::mutex mutex;
    std::vector<int> successOrder;
    std::vector<int> calls;
    int errors = 0;
  };
  const auto outcomes = std::make_shared<Outcomes>();
  // Sized here, not in the struct: MSVC misses the enclosing constant in a local struct's NSDMI.
  outcomes->calls.assign(static_cast<std::size_t>(kRequests), 0);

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
  // ... and none of them has a thread: the process has as many as before.
  CHECK(cm_support::processThreadCount() == threadsBefore);

  // The last requests are answered first, while all the others stay outstanding.
  std::vector<int> answered;
  for (int offset = 0; offset < kAnswered; ++offset)
  {
    const Request &request = sent[static_cast<std::size_t>(kRequests - 1 - offset)];
    answered.push_back((*request.params)["n"].as<int>());
    rig.peer->deliverResponse(makeSuccess(request.id, JsonValue::object()));
  }

  REQUIRE(eventually(
    [&outcomes, kAnswered]() -> bool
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

TEST_CASE("client: stop called from an SDK-run callback completes and every pending future is ready", "[concurrency][cm][CM-P-070]")
{
  for (const CallbackKind kind : kCallbackKinds)
  {
    CAPTURE(nameOf(kind));

    struct Outcome
    {
      std::weak_ptr<Client> client;
      std::vector<std::future<Response>> pending;
      std::promise<bool> allReadyWhenStopReturned;
      std::atomic<int> calls {0};
    };
    const auto outcome = std::make_shared<Outcome>();
    std::future<bool> allReady = outcome->allReadyWhenStopReturned.get_future();

    const std::function<void()> action = [outcome]() -> void
    {
      if (outcome->calls.fetch_add(1) != 0)
      {
        return;
      }
      bool ready = false;
      if (const std::shared_ptr<Client> client = outcome->client.lock())
      {
        client->stop();
        ready = std::all_of(outcome->pending.begin(),
                            outcome->pending.end(),
                            [](const std::future<Response> &future) -> bool { return future.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
      }
      outcome->allReadyWhenStopReturned.set_value(ready);
    };

    CallbackRig rig(action);
    outcome->client = rig.stateless.client;
    constexpr std::size_t kPending = 3;
    for (std::size_t index = 0; index < kPending; ++index)
    {
      outcome->pending.push_back(rig.stateless.client->sendRequest("test/slow", JsonValue::object()));
    }
    REQUIRE(requestsFor(rig.stateless.peer->sent(), "test/slow").size() == kPending);

    rig.trigger(kind, *rig.stateless.client);
    if (allReady.wait_for(kBound) != std::future_status::ready)
    {
      cm_support::failAndAbandon("Client::stop() did not return in a " + std::string(nameOf(kind)));
    }
    CHECK(allReady.get());
    for (std::future<Response> &pending : outcome->pending)
    {
      REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
      CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pending.get()));
    }
    CHECK_FALSE(rig.subscription->isActive());

    rig.stateless.client->stop();
  }
}

TEST_CASE("client: 100 clients created and destroyed change the process thread count by zero", "[concurrency][cm][CM-P-069]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  const auto useOneClient = []() -> void
  {
    const Rig rig;
    rig.peer->setScript([](const Request &request) -> std::optional<Response>
                        { return makeSuccess(request.id, request.method == "initialize" ? makeInitializeResult() : JsonValue::object()); });
    std::future<Response> initialized = rig.client->initialize();
    REQUIRE(initialized.wait_for(kBound) == std::future_status::ready);
    std::future<Response> answered = rig.client->sendRequest("ping", JsonValue::object());
    REQUIRE(answered.wait_for(kBound) == std::future_status::ready);
    rig.client->stop();
  };

  // The first client starts the threads of the shared runtime.
  useOneClient();
  const long before = cm_support::processThreadCount();

  constexpr int kClients = 100;
  for (int index = 0; index < kClients; ++index)
  {
    useOneClient();
  }

  INFO("threads before: " << before << ", after: " << cm_support::processThreadCount());
  CHECK(cm_support::processThreadCount() == before);
}

TEST_CASE("client: an idle client adds no thread to a running runtime", "[concurrency][cm][CM-N-073]")
{
  if (cm_support::processThreadCount() < 0)
  {
    SKIP("the thread count of the process is not measured on this platform");
  }

  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  // Every executor has run something: the threads of the runtime exist.
  static_cast<void>(threadOf(runtime->ioExecutor()));
  static_cast<void>(threadOf(runtime->handlerExecutor()));
  static_cast<void>(threadOf(runtime->blockingExecutor()));
  const long before = cm_support::processThreadCount();

  const StatelessRig rig(runtime);
  rig.peer->setScript(listeningScript(rig.peer));
  rig.client->start();
  const std::shared_ptr<mcp::client::ClientSubscription> subscription = rig.client->listen(toolsFilter(), [](const RequestContext &, const Notification &) -> void {});
  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::minutes(10);
  std::future<Response> pending = rig.client->sendRequest("test/slow", JsonValue::object(), options);
  REQUIRE(requestsFor(rig.peer->sent(), "test/slow").size() == 1);

  // Started, with an open listen stream, a request in flight and its timeout armed.
  CHECK(cm_support::processThreadCount() == before);

  rig.client->stop();
  CHECK(cm_support::processThreadCount() == before);
  CHECK(pending.wait_for(kBound) == std::future_status::ready);
  CHECK_FALSE(subscription->isActive());
}

TEST_CASE("client: a transport that only implements send works and its blocking send never occupies an I/O thread", "[concurrency][cm][CM-P-066]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  const std::thread::id ioThread = threadOf(runtime->ioExecutor());
  const std::thread::id handlerThread = threadOf(runtime->handlerExecutor());
  const std::thread::id blockingThread = threadOf(runtime->blockingExecutor());

  struct Sends
  {
    std::mutex mutex;
    std::optional<std::thread::id> requestSentOn;
    std::promise<std::thread::id> cancelEntered;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
  };
  const auto sends = std::make_shared<Sends>();
  std::future<std::thread::id> cancelEntered = sends->cancelEntered.get_future();

  // ScriptedPeer implements send() only; the client reaches it through the default asyncSend().
  const StatelessRig rig(runtime);
  rig.peer->setScript([](const Request &request) -> std::optional<Response>
                      { return request.method == "server/discover" ? std::optional<Response>(makeSuccess(request.id, makeDiscoverResult())) : std::nullopt; });
  rig.peer->setSendObserver(
    [sends](const Message &message) -> void
    {
      if (const auto *request = std::get_if<Request>(&message); request != nullptr && request->method == "test/slow")
      {
        const std::scoped_lock lock(sends->mutex);
        sends->requestSentOn = std::this_thread::get_id();
        return;
      }
      if (const auto *notification = std::get_if<Notification>(&message); notification != nullptr && notification->method == "notifications/cancelled")
      {
        // A write that does not return: the peer does not take it.
        sends->cancelEntered.set_value(std::this_thread::get_id());
        static_cast<void>(sends->released.wait_for(kBound));
      }
    });
  rig.client->start();

  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::milliseconds(50);
  options.cancelOnTimeout = true;
  std::future<Response> timedOut = rig.client->sendRequest("test/slow", JsonValue::object(), options);
  {
    // The application's own send runs on the application's thread, as it always did.
    const std::scoped_lock lock(sends->mutex);
    CHECK(sends->requestSentOn == std::optional<std::thread::id>(std::this_thread::get_id()));
  }

  // The timeout fires on the I/O executor; the cancellation it sends is written elsewhere.
  REQUIRE(cancelEntered.wait_for(kBound) == std::future_status::ready);
  const std::thread::id cancelSentOn = cancelEntered.get();
  CHECK(cancelSentOn != ioThread);
  CHECK((cancelSentOn == handlerThread || cancelSentOn == blockingThread));

  // While that write blocks, the request has ended and the I/O executor still runs work.
  CHECK(timedOut.wait_for(kBound) == std::future_status::ready);
  const auto ioRan = std::make_shared<std::promise<void>>();
  std::future<void> ioRanFuture = ioRan->get_future();
  boost::asio::post(runtime->ioExecutor(), [ioRan]() -> void { ioRan->set_value(); });
  CHECK(ioRanFuture.wait_for(kBound) == std::future_status::ready);

  sends->release.set_value();
  rig.client->stop();
}

namespace
{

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

/// An `input_required` result with an empty `inputRequests` object, which makes the client
/// consult its input fetcher.
auto makeInputRequiredResult() -> JsonValue
{
  JsonValue result = JsonValue::object();
  result["resultType"] = std::string(mcp::sdk::kResultTypeInputRequired);
  result["requestState"] = "round-state";
  result["inputRequests"] = JsonValue::object();
  return result;
}

}  // namespace

TEST_CASE("client: an MRTR round completes on a manual runtime that another thread polls", "[concurrency][cm][CM-P-063]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  const StatelessRig rig(runtime);
  rig.peer->setScript(
    [](const Request &request) -> std::optional<Response>
    {
      if (request.method == "server/discover")
      {
        JsonValue discovered = makeDiscoverResult();
        discovered["capabilities"]["tools"] = JsonValue::object();
        return makeSuccess(request.id, std::move(discovered));
      }
      if (request.method == "tools/call")
      {
        const bool retry = request.params.has_value() && request.params->is_object() && request.params->contains("requestState");
        return makeSuccess(request.id, retry ? makeCompleteToolResult() : makeInputRequiredResult());
      }
      return std::nullopt;
    });

  struct Fetches
  {
    std::mutex mutex;
    std::vector<std::thread::id> threads;
  };
  const auto fetches = std::make_shared<Fetches>();
  rig.client->setMrtrInputFetcher(
    [fetches](const mcp::mrtr::InputRequiredResult &) -> std::optional<mcp::mrtr::InputResponses>
    {
      const std::scoped_lock lock(fetches->mutex);
      fetches->threads.push_back(std::this_thread::get_id());
      return mcp::mrtr::InputResponses {};
    });

  // On a manual runtime start() returns at once; the probe runs when the runtime is polled.
  rig.client->start();

  struct Call
  {
    std::promise<mcp::server::CallToolResult> result;
    std::promise<std::thread::id> thread;
  };
  const auto call = std::make_shared<Call>();
  std::future<mcp::server::CallToolResult> result = call->result.get_future();
  std::future<std::thread::id> callerThread = call->thread.get_future();
  // The typed method blocks its caller, so the caller is not the thread that polls.
  std::thread caller(
    [call, client = rig.client]() -> void
    {
      call->thread.set_value(std::this_thread::get_id());
      try
      {
        call->result.set_value(client->callTool("echo"));
      }
      catch (...)
      {
        call->result.set_exception(std::current_exception());
      }
    });

  // No thread but this one runs anything of the runtime.
  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (result.wait_for(std::chrono::seconds(0)) != std::future_status::ready && std::chrono::steady_clock::now() < deadline)
  {
    if (runtime->poll() == 0U)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  if (result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
  {
    cm_support::failAndAbandon("Client::callTool() did not return on a manual runtime that the test thread polled");
  }
  caller.join();

  const mcp::server::CallToolResult called = result.get();
  REQUIRE(called.content.size() == 1);
  CHECK(called.content[0]["text"].as<std::string>() == "done");
  CHECK(requestsFor(rig.peer->sent(), "tools/call").size() == 2);
  {
    // The input fetcher is a hook of the application: it ran on the thread that called callTool().
    const std::scoped_lock lock(fetches->mutex);
    CHECK(fetches->threads == std::vector<std::thread::id> {callerThread.get()});
  }

  rig.client->stop();
}

// --------------------------------------------------------------------------
// Stop and drop on Runtime::manual(), step by step: nothing of the client
// runs unless the thread of the cell polls, so each cell has one interleaving,
// the one written here.
// --------------------------------------------------------------------------

namespace
{

enum class PendingState : std::uint8_t
{
  kIdle,
  kRequestInFlight,
  kRequestWithTimeout,
  kSubscriptionOpen,
  kProbePending,
};

enum class Origin : std::uint8_t
{
  kDrivingThread,
  kRequestHandler,
  kNotificationHandler,
  kResponseCallback,
  kStreamHandler,
};

enum class Ending : std::uint8_t
{
  kStop,
  kDrop,
};

constexpr std::array<PendingState, 5> kPendingStates {
  PendingState::kIdle, PendingState::kRequestInFlight, PendingState::kRequestWithTimeout, PendingState::kSubscriptionOpen, PendingState::kProbePending};
constexpr std::array<Origin, 5> kOrigins {Origin::kDrivingThread, Origin::kRequestHandler, Origin::kNotificationHandler, Origin::kResponseCallback, Origin::kStreamHandler};
constexpr std::array<Ending, 2> kEndings {Ending::kStop, Ending::kDrop};

auto nameOf(PendingState state) -> std::string_view
{
  switch (state)
  {
    case PendingState::kIdle:
      return "idle";
    case PendingState::kRequestInFlight:
      return "request-in-flight";
    case PendingState::kRequestWithTimeout:
      return "request-in-flight-with-timeout";
    case PendingState::kSubscriptionOpen:
      return "subscription-open";
    case PendingState::kProbePending:
      return "discover-probe-pending";
  }
  return "unknown";
}

auto nameOf(Origin origin) -> std::string_view
{
  switch (origin)
  {
    case Origin::kDrivingThread:
      return "driving-thread";
    case Origin::kRequestHandler:
      return "request-handler";
    case Origin::kNotificationHandler:
      return "notification-handler";
    case Origin::kResponseCallback:
      return "response-callback";
    case Origin::kStreamHandler:
      return "subscription-callback";
  }
  return "unknown";
}

auto nameOf(Ending ending) -> std::string_view
{
  return ending == Ending::kStop ? "stop" : "drop";
}

/// While the probe is unanswered no stream opens and no response arrives.
auto exists(PendingState state, Origin origin) -> bool
{
  return state != PendingState::kProbePending || (origin != Origin::kResponseCallback && origin != Origin::kStreamHandler);
}

/// One cell: a stateless client on a manual runtime in @p state, ended from @p origin. One
/// thread builds it, polls the runtime and judges it.
class ManualCell
{
public:
  ManualCell(PendingState state, Origin origin, Ending ending)
    : state_(state)
    , origin_(origin)
  {
    shared_->ending = ending;
    mcp::lifecycle::session::SessionOptions options;
    options.runtime = runtime_;
    shared_->client = Client::create(std::move(options));
    shared_->client->setProtocolMode(ClientProtocolMode::kStateless);
    peer_->bind(shared_->client);
    shared_->client->attachTransport(peer_);
    peer_->setScript(
      [answerProbe = state != PendingState::kProbePending, listening = listeningScript(peer_)](const Request &request) -> std::optional<Response>
      {
        if (request.method == "server/discover" && !answerProbe)
        {
          return std::nullopt;
        }
        if (request.method == kAskMethod)
        {
          return makeSuccess(request.id, JsonValue::object());
        }
        return listening(request);
      });
  }

  /// What does not hold in this cell; empty when everything does.
  auto run() -> std::vector<std::string>
  {
    registerHandlers();
    shared_->client->start();
    drain();
    addPending();
    drain();

    trigger(origin_);
    drain();
    judge();

    // The handlers hold the state of the cell, which holds the client.
    shared_->client.reset();
    drain();
    return problems_;
  }

private:
  struct Shared
  {
    std::shared_ptr<Client> client;
    Ending ending = Ending::kStop;
    bool ended = false;
    bool threw = false;
    int lateCalls = 0;
  };

  /// What every origin runs: ends the client once; a later call is one too many.
  static auto act(const std::shared_ptr<Shared> &shared) -> void
  {
    if (shared->ended)
    {
      ++shared->lateCalls;
      return;
    }
    shared->ended = true;
    try
    {
      if (shared->ending == Ending::kStop)
      {
        shared->client->stop();
      }
      else
      {
        shared->client.reset();
      }
    }
    catch (...)
    {
      shared->threw = true;
    }
  }

  auto drain() const -> void
  {
    while (runtime_->poll() > 0U)
    {
    }
  }

  auto registerHandlers() -> void
  {
    // Destroyed with the handler that holds it, which the client holds.
    const std::shared_ptr<void> marker(nullptr, [gone = gone_](void *) -> void { *gone = true; });
    shared_->client->registerRequestHandler(std::string(kActRequestMethod),
                                            [shared = shared_](const RequestContext &, const Request &request) -> std::future<Response>
                                            {
                                              act(shared);
                                              std::promise<Response> answer;
                                              answer.set_value(makeSuccess(request.id, JsonValue::object()));
                                              return answer.get_future();
                                            });
    shared_->client->registerNotificationHandler(std::string(kActNotificationMethod),
                                                 [shared = shared_, marker](const RequestContext &, const Notification &) -> void
                                                 {
                                                   static_cast<void>(marker);
                                                   act(shared);
                                                 });
  }

  auto addPending() -> void
  {
    Client &client = *shared_->client;
    if (state_ == PendingState::kRequestInFlight || state_ == PendingState::kProbePending)
    {
      pending_.push_back(client.sendRequest("test/slow", JsonValue::object()));
    }
    if (state_ == PendingState::kRequestWithTimeout)
    {
      mcp::lifecycle::session::RequestOptions options;
      options.timeout = std::chrono::minutes(10);
      pending_.push_back(client.sendRequest("test/slow", JsonValue::object(), options));
    }
    if (state_ == PendingState::kSubscriptionOpen || origin_ == Origin::kStreamHandler)
    {
      JsonValue params = JsonValue::object();
      params["notifications"] = mcp::server::subscriptionFilterToJson(toolsFilter());
      auto listen = client.dispatchSubscriptionListen(std::move(params),
                                                      {},
                                                      [shared = shared_](const RequestContext &, const Notification &notification) -> void
                                                      {
                                                        if (notification.method == kStreamMethod)
                                                        {
                                                          act(shared);
                                                        }
                                                      });
      streamId_ = std::move(listen.first);
      pending_.push_back(std::move(listen.second));
    }
  }

  /// Makes @p origin run act(). The peer's messages go through the peer, which finds no client
  /// once the last handle is gone.
  auto trigger(Origin origin) -> void
  {
    switch (origin)
    {
      case Origin::kDrivingThread:
        act(shared_);
        return;
      case Origin::kRequestHandler:
      {
        Request request;
        request.id = std::string("act-") + std::to_string(++requestsMade_);
        request.method = std::string(kActRequestMethod);
        request.params = JsonValue::object();
        peer_->deliver(Message {request});
        return;
      }
      case Origin::kNotificationHandler:
        peer_->deliver(Message {makeNotification(std::string(kActNotificationMethod))});
        return;
      case Origin::kResponseCallback:
        shared_->client->sendRequestAsync(std::string(kAskMethod), JsonValue::object(), [shared = shared_](const Response &) -> void { act(shared); });
        return;
      case Origin::kStreamHandler:
        if (streamId_.has_value())
        {
          peer_->deliver(Message {makeStreamNotification(*streamId_, kStreamMethod)});
        }
        return;
    }
  }

  auto judge() -> void
  {
    if (!shared_->ended)
    {
      problems_.emplace_back("the origin never ran");
    }
    if (shared_->threw)
    {
      problems_.emplace_back("the call that ended the client threw");
    }
    for (const std::future<Response> &pending : pending_)
    {
      if (pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      {
        problems_.emplace_back("a future that was pending is not ready");
      }
    }

    // The peer goes on talking: nothing of it reaches the application any more.
    for (const Origin later : {Origin::kRequestHandler, Origin::kNotificationHandler, Origin::kStreamHandler})
    {
      try
      {
        trigger(later);
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
      {
        // A stopped client may refuse the message.
      }
    }
    drain();
    if (shared_->lateCalls != 0)
    {
      problems_.emplace_back("a callback started after the client had been ended");
    }
    if (shared_->ending == Ending::kDrop && !*gone_)
    {
      problems_.emplace_back("what the client held was not destroyed after its last handle was dropped");
    }
  }

  PendingState state_;
  Origin origin_;
  std::shared_ptr<mcp::runtime::Runtime> runtime_ = mcp::runtime::Runtime::manual();
  std::shared_ptr<ScriptedPeer> peer_ = std::make_shared<ScriptedPeer>();
  std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
  std::shared_ptr<bool> gone_ = std::make_shared<bool>(false);
  std::vector<std::future<Response>> pending_;
  std::optional<mcp::jsonrpc::RequestId> streamId_;
  int requestsMade_ = 0;
  std::vector<std::string> problems_;
};

}  // namespace

TEST_CASE("client: stop and drop from every origin complete step by step on a manual runtime", "[concurrency][cm][CM-P-060]")
{
  std::size_t cells = 0;
  for (const PendingState state : kPendingStates)
  {
    for (const Origin origin : kOrigins)
    {
      if (!exists(state, origin))
      {
        continue;
      }
      for (const Ending ending : kEndings)
      {
        const std::string name = std::string(nameOf(state)) + "/" + std::string(nameOf(origin)) + "/" + std::string(nameOf(ending));
        const auto problems = std::make_shared<std::vector<std::string>>();
        if (!cm_support::completesWithin(kBound, [problems, state, origin, ending]() -> void { *problems = ManualCell(state, origin, ending).run(); }))
        {
          cm_support::failAndAbandon("the cell " + name + " did not end while its own thread polled the runtime");
        }
        for (const std::string &problem : *problems)
        {
          FAIL_CHECK(name << ": " << problem);
        }
        ++cells;
      }
    }
  }
  CHECK(cells == 46);
}

TEST_CASE("client: what the peer sent before stop() reaches no handler once stop() has returned", "[concurrency][cm]")
{
  for (const CallbackKind kind : kCallbackKinds)
  {
    CAPTURE(nameOf(kind));

    const auto calls = std::make_shared<std::atomic<int>>(0);
    CallbackRig rig([calls]() -> void { calls->fetch_add(1); });

    // The one handler thread is busy with other work, as it can be on a runtime that is shared.
    struct Busy
    {
      std::promise<void> entered;
      std::promise<void> release;
      std::shared_future<void> released = release.get_future().share();
    };
    const auto busy = std::make_shared<Busy>();
    std::future<void> entered = busy->entered.get_future();
    boost::asio::post(rig.runtime->handlerExecutor(),
                      [busy]() -> void
                      {
                        busy->entered.set_value();
                        static_cast<void>(busy->released.wait_for(kBound));
                      });
    REQUIRE(entered.wait_for(kBound) == std::future_status::ready);

    // Taken in by the client, and due behind that work.
    rig.trigger(kind, *rig.stateless.client);

    const auto callsWhenStopReturned = std::make_shared<std::promise<int>>();
    std::future<int> stopped = callsWhenStopReturned->get_future();
    std::thread stopper(
      [client = rig.stateless.client, callsWhenStopReturned, calls]() -> void
      {
        client->stop();
        callsWhenStopReturned->set_value(calls->load());
      });
    // stop() gives up what is due or waits for it. In the second case the handler thread has to
    // become free for stop() to return.
    static_cast<void>(stopped.wait_for(std::chrono::milliseconds(100)));
    busy->release.set_value();
    if (stopped.wait_for(kBound) != std::future_status::ready)
    {
      cm_support::failAndAbandon("Client::stop() did not return with a " + std::string(nameOf(kind)) + " due behind other work of the handler thread");
    }
    stopper.join();
    const int atReturn = stopped.get();

    // The handler executor has run whatever was still posted to it.
    static_cast<void>(threadOf(rig.runtime->handlerExecutor()));
    static_cast<void>(threadOf(rig.runtime->handlerExecutor()));
    CHECK(calls->load() == atReturn);
  }
}

TEST_CASE("client: on a manual runtime nothing the peer sent before stop() runs when the runtime is polled afterwards", "[concurrency][cm]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
  const auto drain = [&runtime]() -> void
  {
    while (runtime->poll() > 0U)
    {
    }
  };

  const StatelessRig rig(runtime);
  rig.peer->setScript(listeningScript(rig.peer));
  int calls = 0;
  rig.client->registerRequestHandler(std::string(kActRequestMethod),
                                     [&calls](const RequestContext &, const Request &request) -> std::future<Response>
                                     {
                                       ++calls;
                                       std::promise<Response> answer;
                                       answer.set_value(makeSuccess(request.id, JsonValue::object()));
                                       return answer.get_future();
                                     });
  rig.client->registerNotificationHandler(std::string(kActNotificationMethod), [&calls](const RequestContext &, const Notification &) -> void { ++calls; });
  rig.client->start();
  drain();

  Request request;
  request.id = std::string("act-1");
  request.method = std::string(kActRequestMethod);
  request.params = JsonValue::object();
  rig.client->handleMessage(RequestContext {}, Message {request});
  rig.client->handleMessage(RequestContext {}, Message {makeNotification(std::string(kActNotificationMethod))});

  rig.client->stop();
  const int atReturn = calls;
  drain();
  CHECK(calls == atReturn);
}

TEST_CASE("client: a request that waited for the discover probe ends when the runtime was shut down meanwhile", "[concurrency][cm]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(std::move(options));
  client->setProtocolMode(ClientProtocolMode::kStateless);
  const auto transport = std::make_shared<DeferringTransport>();
  client->attachTransport(transport);

  // start() waits for the probe, which the transport holds.
  std::thread starter(
    [client]() -> void
    {
      try
      {
        client->start();
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
      {
        // How start() ends is not what this case is about.
      }
    });
  std::optional<DeferringTransport::Held> probe = transport->take();
  if (!probe.has_value())
  {
    cm_support::failAndAbandon("the client did not send its server/discover probe");
  }

  // Issued while the probe runs: it is sent when the probe has ended.
  std::future<Response> pending = client->sendRequest("test/slow", JsonValue::object());

  runtime->shutdown();
  probe->completion.complete();
  client->handleMessage(RequestContext {}, DeferringRig::toMessage(makeSuccess(std::get<Request>(probe->message).id, makeDiscoverResult())));
  if (!cm_support::completesWithin(kBound, [&starter]() -> void { starter.join(); }))
  {
    cm_support::failAndAbandon("Client::start() did not return after its probe was answered");
  }

  // Nothing runs what is posted to the runtime any more: the request ends instead of waiting
  // for stop(), with the error of the shutdown.
  if (pending.wait_for(kBound) != std::future_status::ready)
  {
    client->stop();
    FAIL("the request that waited for the probe was still pending 10 s after the probe was answered");
  }
  const Response ended = pending.get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(ended));
  CHECK(std::get<mcp::jsonrpc::ErrorResponse>(ended).error.message == "Runtime shut down before response was received.");
  // The shutdown that ended the probe says nothing about the peer: the client did not fall back
  // to the legacy handshake.
  CHECK(client->activeProtocolMode() == ClientProtocolMode::kStateless);
  client->stop();
}

TEST_CASE("client: a request whose send was due behind other blocking work ends when the runtime is shut down", "[concurrency][cm]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = makeSmallRuntime();
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = runtime;
  const std::shared_ptr<Client> client = Client::create(std::move(options));
  client->setProtocolMode(ClientProtocolMode::kStateless);
  const auto transport = std::make_shared<DeferringTransport>();
  client->attachTransport(transport);

  std::thread starter(
    [client]() -> void
    {
      try
      {
        client->start();
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
      {
        // How start() ends is not what this case is about.
      }
    });
  std::optional<DeferringTransport::Held> probe = transport->take();
  if (!probe.has_value())
  {
    cm_support::failAndAbandon("the client did not send its server/discover probe");
  }

  // Issued while the probe runs: it is sent when the probe has ended.
  std::future<Response> pending = client->sendRequest("test/slow", JsonValue::object());

  // The one blocking thread is busy with other work of the runtime, so the send the probe's
  // answer makes due is posted and waits behind that work.
  struct Busy
  {
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
  };
  const auto busy = std::make_shared<Busy>();
  std::future<void> entered = busy->entered.get_future();
  boost::asio::post(runtime->blockingExecutor(),
                    [busy]() -> void
                    {
                      busy->entered.set_value();
                      static_cast<void>(busy->released.wait_for(kBound));
                    });
  REQUIRE(entered.wait_for(kBound) == std::future_status::ready);

  probe->completion.complete();
  client->handleMessage(RequestContext {}, DeferringRig::toMessage(makeSuccess(std::get<Request>(probe->message).id, makeDiscoverResult())));
  if (!cm_support::completesWithin(kBound, [&starter]() -> void { starter.join(); }))
  {
    cm_support::failAndAbandon("Client::start() did not return after its probe was answered");
  }
  // Time for the send to be posted; without it the case still holds, on the path of the case above.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  std::thread shutter([runtime]() -> void { runtime->shutdown(); });
  static_cast<void>(eventually([&runtime]() -> bool { return runtime->isShutdown(); }));
  busy->release.set_value();
  if (!cm_support::completesWithin(kBound, [&shutter]() -> void { shutter.join(); }))
  {
    cm_support::failAndAbandon("Runtime::shutdown() did not return after the blocking work had ended");
  }

  // The shutdown let go of the post: the request ends with it instead of waiting for stop().
  if (pending.wait_for(kBound) != std::future_status::ready)
  {
    client->stop();
    FAIL("the request whose send the shutdown let go of was still pending 10 s later");
  }
  try
  {
    CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pending.get()));
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch)
  {
    // A future that ends with an exception has ended too.
  }
  client->stop();
}

TEST_CASE("client: a request handed to handleRequest() on a stopped client is answered with an error and reaches no handler", "[concurrency][cm]")
{
  for (const bool manual : {false, true})
  {
    CAPTURE(manual);

    const std::shared_ptr<mcp::runtime::Runtime> runtime = manual ? mcp::runtime::Runtime::manual() : makeSmallRuntime();
    const auto drain = [&runtime, manual]() -> void
    {
      while (manual && runtime->poll() > 0U)
      {
      }
    };

    const StatelessRig rig(runtime);
    rig.peer->setScript(listeningScript(rig.peer));
    const auto calls = std::make_shared<std::atomic<int>>(0);
    rig.client->registerRequestHandler(std::string(kActRequestMethod),
                                       [calls](const RequestContext &, const Request &request) -> std::future<Response>
                                       {
                                         calls->fetch_add(1);
                                         std::promise<Response> answer;
                                         answer.set_value(makeSuccess(request.id, JsonValue::object()));
                                         return answer.get_future();
                                       });
    rig.client->start();
    drain();
    rig.client->stop();

    Request request;
    request.id = std::string("act-1");
    request.method = std::string(kActRequestMethod);
    request.params = JsonValue::object();
    std::future<Response> answer = rig.client->handleRequest(RequestContext {}, request);
    drain();
    REQUIRE(answer.wait_for(kBound) == std::future_status::ready);
    CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(answer.get()));

    if (!manual)
    {
      // The handler executor has run whatever was still posted to it.
      static_cast<void>(threadOf(runtime->handlerExecutor()));
    }
    CHECK(calls->load() == 0);
  }
}

namespace
{

/// A started stateless client with the session options of the case, and its peer. The runtime
/// the options name is shut down on the case's thread when the rig goes (see
/// cm_support::ShutDownOnExit).
struct OptionsRig
{
  /// Before the client: shuts the runtime down once the client is gone.
  cm_support::ShutDownOnExit<mcp::runtime::Runtime> shutDownOnExit;
  std::shared_ptr<ScriptedPeer> peer = std::make_shared<ScriptedPeer>();
  std::shared_ptr<Client> client;

  explicit OptionsRig(mcp::lifecycle::session::SessionOptions options)
    : shutDownOnExit(options.runtime)
    , client(Client::create(std::move(options)))
  {
    client->setProtocolMode(ClientProtocolMode::kStateless);
    peer->bind(client);
    client->attachTransport(peer);
    peer->setScript(listeningScript(peer));
    client->start();
  }
};

/// A runtime with one I/O thread, one blocking thread and @p handlerThreads handler threads.
auto makeHandlerRuntime(std::size_t handlerThreads) -> std::shared_ptr<mcp::runtime::Runtime>
{
  mcp::runtime::RuntimeOptions options;
  options.ioThreads = 1;
  options.handlerThreads = handlerThreads;
  options.blockingThreads = 1;
  return mcp::runtime::Runtime::create(options);
}

auto makeActRequest(std::int64_t number) -> Request
{
  Request request;
  request.id = number;
  request.method = std::string(kActRequestMethod);
  request.params = JsonValue::object();
  return request;
}

auto readyAnswer(const Request &request) -> std::future<Response>
{
  std::promise<Response> answer;
  answer.set_value(makeSuccess(request.id, JsonValue::object()));
  return answer.get_future();
}

/// A request handler that stays inside until the case releases it.
struct HeldHandler
{
  std::promise<void> enteredPromise;
  std::future<void> entered = enteredPromise.get_future();
  std::promise<void> releasePromise;
  std::shared_future<void> released = releasePromise.get_future().share();
  std::atomic<int> calls {0};
  std::atomic<bool> returned {false};
};

auto registerHeldHandler(Client &client, const std::shared_ptr<HeldHandler> &held) -> void
{
  client.registerRequestHandler(std::string(kActRequestMethod),
                                [held](const RequestContext &, const Request &request) -> std::future<Response>
                                {
                                  if (held->calls.fetch_add(1) == 0)
                                  {
                                    held->enteredPromise.set_value();
                                    static_cast<void>(held->released.wait_for(kBound));
                                  }
                                  held->returned.store(true);
                                  return readyAnswer(request);
                                });
}

}  // namespace

TEST_CASE("client: with HandlerConcurrency::kSerial request handlers run one at a time in the order of arrival and in one queue with the notification handlers",
          "[concurrency][cm]")
{
  constexpr int kRequests = 12;

  // Four handler threads: without the option, handlers of different requests overlap.
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = makeHandlerRuntime(4);
  options.handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial;
  const OptionsRig rig(std::move(options));

  struct Seen
  {
    std::mutex mutex;
    /// The number of each request in the order its handler started; 0 for the notification.
    std::vector<int> order;
    int inside = 0;
    int mostInside = 0;
  };
  const auto seen = std::make_shared<Seen>();
  const auto handle = [seen](int what) -> void
  {
    {
      const std::scoped_lock lock(seen->mutex);
      seen->order.push_back(what);
      seen->mostInside = std::max(seen->mostInside, ++seen->inside);
    }
    // Long enough for another handler thread to start the next handler.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::scoped_lock lock(seen->mutex);
    --seen->inside;
  };
  rig.client->registerRequestHandler(std::string(kActRequestMethod),
                                     [handle](const RequestContext &, const Request &request) -> std::future<Response>
                                     {
                                       handle(static_cast<int>(std::get<std::int64_t>(request.id)));
                                       return readyAnswer(request);
                                     });
  rig.client->registerNotificationHandler(std::string(kActNotificationMethod), [handle](const RequestContext &, const Notification &) -> void { handle(0); });

  std::vector<int> arrival;
  for (int number = 1; number <= kRequests; ++number)
  {
    rig.peer->deliver(Message {makeActRequest(number)});
    arrival.push_back(number);
    if (number == kRequests / 2)
    {
      rig.peer->deliver(Message {makeNotification(std::string(kActNotificationMethod))});
      arrival.push_back(0);
    }
  }

  REQUIRE(eventually(
    [&seen, &arrival]() -> bool
    {
      const std::scoped_lock lock(seen->mutex);
      return seen->order.size() == arrival.size() && seen->inside == 0;
    }));
  {
    const std::scoped_lock lock(seen->mutex);
    CHECK(seen->order == arrival);
    CHECK(seen->mostInside == 1);
  }
  rig.client->stop();
}

TEST_CASE("client: stop with a timeout returns false while a request handler runs and leaves the handler to the next stop", "[concurrency][cm]")
{
  constexpr std::chrono::milliseconds kStopTimeout {100};

  mcp::lifecycle::session::SessionOptions options;
  options.runtime = makeHandlerRuntime(2);
  const OptionsRig rig(std::move(options));
  const auto held = std::make_shared<HeldHandler>();
  registerHeldHandler(*rig.client, held);

  std::future<Response> pending = rig.client->sendRequest("test/unanswered", JsonValue::object());
  rig.peer->deliver(Message {makeActRequest(1)});
  REQUIRE(held->entered.wait_for(kBound) == std::future_status::ready);

  const auto stopped = std::make_shared<std::atomic<int>>(-1);
  if (!cm_support::completesWithin(kBound, [client = rig.client, stopped, kStopTimeout]() -> void { stopped->store(client->stop(kStopTimeout) ? 1 : 0); }))
  {
    cm_support::failAndAbandon("Client::stop(timeout) waited for a request handler past its timeout");
  }
  CHECK(stopped->load() == 0);
  CHECK_FALSE(held->returned.load());

  // The client has stopped for everything else: what was pending has its error, and a
  // request that arrives now reaches no handler.
  REQUIRE(pending.wait_for(kBound) == std::future_status::ready);
  CHECK(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(pending.get()));
  rig.peer->deliver(Message {makeActRequest(2)});

  // The next stop() waits for the handler: the application may free what the handler uses
  // once it has returned.
  const auto stopReturned = std::make_shared<std::promise<void>>();
  std::future<void> returned = stopReturned->get_future();
  std::thread stopper(
    [client = rig.client, stopReturned]() -> void
    {
      client->stop();
      stopReturned->set_value();
    });
  CHECK(returned.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);

  held->releasePromise.set_value();
  if (returned.wait_for(kBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("Client::stop() did not return after the request handler it waited for had returned");
  }
  stopper.join();
  CHECK(held->returned.load());
  CHECK(held->calls.load() == 1);
}

TEST_CASE("client: stop with a timeout returns true once the request handler that ran has returned", "[concurrency][cm]")
{
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = makeHandlerRuntime(2);
  const OptionsRig rig(std::move(options));
  const auto held = std::make_shared<HeldHandler>();
  registerHeldHandler(*rig.client, held);

  rig.peer->deliver(Message {makeActRequest(1)});
  REQUIRE(held->entered.wait_for(kBound) == std::future_status::ready);

  std::thread releaser(
    [held]() -> void
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      held->releasePromise.set_value();
    });
  const bool stopped = rig.client->stop(std::chrono::duration_cast<std::chrono::milliseconds>(kBound));
  releaser.join();

  CHECK(stopped);
  CHECK(held->returned.load());
}

TEST_CASE("client: stop gives up the requests that wait behind a serial handler", "[concurrency][cm]")
{
  constexpr std::int64_t kQueued = 3;

  mcp::lifecycle::session::SessionOptions options;
  options.runtime = makeHandlerRuntime(2);
  options.handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial;
  const OptionsRig rig(std::move(options));
  const auto held = std::make_shared<HeldHandler>();
  registerHeldHandler(*rig.client, held);

  rig.peer->deliver(Message {makeActRequest(1)});
  REQUIRE(held->entered.wait_for(kBound) == std::future_status::ready);
  for (std::int64_t number = 2; number <= 1 + kQueued; ++number)
  {
    rig.peer->deliver(Message {makeActRequest(number)});
  }

  std::thread stopper([client = rig.client]() -> void { client->stop(); });

  // Once the transport has stopped, the requests whose handler had not started are given up:
  // the handler that runs is waited for, the others do not run when it returns.
  const bool transportStopped = eventually([&rig]() -> bool { return !rig.peer->isRunning(); });
  const bool handlerStillInside = !held->returned.load();

  held->releasePromise.set_value();
  stopper.join();

  REQUIRE(transportStopped);
  CHECK(handlerStillInside);
  CHECK(held->calls.load() == 1);
}

TEST_CASE("client: stop sends no notifications/tasks/status for the task work it gives up", "[concurrency][cm]")
{
  mcp::lifecycle::session::SessionOptions options;
  options.runtime = makeHandlerRuntime(2);
  options.handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial;
  const auto peer = std::make_shared<ScriptedPeer>();
  const std::shared_ptr<Client> client = Client::create(std::move(options));

  mcp::lifecycle::session::SamplingCapability samplingCapability;
  mcp::lifecycle::session::TasksCapability tasksCapability;
  tasksCapability.list = true;
  tasksCapability.cancel = true;
  tasksCapability.samplingCreateMessage = true;
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities(std::nullopt, samplingCapability, std::nullopt, tasksCapability, std::nullopt);
  client->setInitializeConfiguration(std::move(configuration));

  const auto samplingCalls = std::make_shared<std::atomic<int>>(0);
  client->setSamplingCreateMessageHandler(
    [samplingCalls](const mcp::client::SamplingCreateMessageContext &, const JsonValue &) -> std::optional<JsonValue>
    {
      samplingCalls->fetch_add(1);
      return std::nullopt;
    });
  const auto held = std::make_shared<HeldHandler>();
  registerHeldHandler(*client, held);

  peer->bind(client);
  client->attachTransport(peer);
  peer->setScript(
    [](const Request &request) -> std::optional<Response>
    {
      if (request.method == "initialize")
      {
        return makeSuccess(request.id, makeInitializeResult());
      }
      return std::nullopt;
    });
  client->start();
  std::future<Response> initialized = client->initialize();
  REQUIRE(initialized.wait_for(kBound) == std::future_status::ready);
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()));

  const auto statusNotifications = [&peer]() -> std::size_t
  {
    std::size_t count = 0;
    for (const Message &message : peer->sent())
    {
      if (const auto *notification = std::get_if<Notification>(&message); notification != nullptr && notification->method == "notifications/tasks/status")
      {
        ++count;
      }
    }
    return count;
  };

  // A handler holds the serial queue; the work of a task-augmented request waits behind it.
  peer->deliver(Message {makeActRequest(1)});
  REQUIRE(held->entered.wait_for(kBound) == std::future_status::ready);
  Request create;
  create.id = std::int64_t {2};
  create.method = "sampling/createMessage";
  create.params = JsonValue::parse(R"({"messages":[{"role":"user","content":[{"type":"text","text":"hi"}]}],"maxTokens":16,"task":{}})");
  const Response accepted = client->handleRequest(RequestContext {}, create).get();
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(accepted));
  const std::size_t sentBeforeStop = statusNotifications();

  // stop() fails the task whose work has not started. It tells the peer nothing about it: the
  // thread that stops may be inside a call of the transport which that send would wait for.
  std::thread stopper([client]() -> void { client->stop(); });
  const bool transportStopped = eventually([&peer]() -> bool { return !peer->isRunning(); });
  held->releasePromise.set_value();
  stopper.join();

  REQUIRE(transportStopped);
  CHECK(statusNotifications() == sentBeforeStop);
  CHECK(samplingCalls->load() == 0);
}

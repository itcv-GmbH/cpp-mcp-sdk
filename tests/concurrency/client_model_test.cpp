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

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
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
    {
      const std::scoped_lock lock(mutex_);
      sent_.push_back(message);
      script = script_;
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

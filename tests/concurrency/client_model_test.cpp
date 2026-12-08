// Acceptance tests for package CLI: the client core
// (.mydocs/plans/plan-concurrency-model.md, sections 6.7 and 8.7;
// registry tests/extensions/registry/cm_planned.json, scenarios CM-P-061..CM-N-073).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/transport/transport.hpp>

#include "cm_support.hpp"

namespace
{

using mcp::client::Client;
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
      std::visit([this](const auto &typed) -> void { deliver(Message {typed}); }, *response);
    }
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

auto makeNotification(std::string method) -> Notification
{
  Notification notification;
  notification.method = std::move(method);
  return notification;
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

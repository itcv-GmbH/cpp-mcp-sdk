// Regressions for the authorization-flow rows the T0 audits added to the gap
// inventory (.mydocs/plans/plan-concurrency-model.md, Appendix A: G-46, G-52,
// G-53, G-54, G-55, G-57; audit: .docs/requirements/concurrency-audit-2026-12-06/auth-helpers.md,
// section "Concrete hazards").
//
// Every case asserts the behaviour the plan wants after its fix (sections 6.5
// and 6.8, and the AUX sizing of the audit). Cases tagged [cm-prefix] do not
// pass on today's code. GAP-N-951 fails only under ThreadSanitizer (lane L6).
//
// No case touches the network: MCP endpoints are RequestExecutors, discovery
// and token endpoints are scripted fetchers and executors, DNS is a resolver
// hook, and the only sockets are loopback ones the case owns.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/error_code.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/caching_access_token_provider.hpp>
#include <mcp/auth/detail/token_endpoint_policy.hpp>
#include <mcp/auth/oauth_client_credentials_provider.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/shared_header_state.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/streamable_http_client_transport.hpp>
#include <mcp/transport/transport.hpp>

#include "cm_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;
namespace http = mcp::transport::http;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {5000};
/// Margin the plan allows on top of a configured wait (plan section 8.8).
constexpr std::chrono::milliseconds kBound {2000};
/// The plan's default sessionTerminationTimeout (plan section 6.8).
constexpr std::chrono::milliseconds kSessionTerminationTimeout {2000};
/// Safety net of every wait inside a hook, fetcher or executor; the cases release them long before.
constexpr std::chrono::milliseconds kPeerSafety {30000};
/// timeoutOverride of the loopback waiters: the only thing that ends a waiter nothing else wakes.
constexpr std::chrono::milliseconds kWaiterTimeout {6000};
/// requestTimeout of the discovery retrieval whose DNS preflight is parked.
constexpr std::chrono::milliseconds kDiscoveryRequestTimeout {300};
/// tokenRequestTimeout of the built-in token executor that talks to a silent port.
constexpr std::chrono::milliseconds kTokenRequestTimeout {10000};
/// Rounds of a loopback case whose stop() can land before its waiter reached the receiver.
constexpr int kWaiterAttempts = 20;
/// Rounds of the two-waiter case: each must pass.
constexpr int kTwoWaiterRounds = 3;

constexpr std::string_view kEndpoint = "https://mcp.example.com/mcp";
constexpr std::string_view kPrmPathUrl = "https://mcp.example.com/.well-known/oauth-protected-resource/mcp";
constexpr std::string_view kIssuer = "https://auth.example.com";
constexpr std::string_view kAsMetadataUrl = "https://auth.example.com/.well-known/oauth-authorization-server";
constexpr std::string_view kChallenge = R"(Bearer resource_metadata="https://mcp.example.com/.well-known/oauth-protected-resource/mcp")";
constexpr std::string_view kLoopbackEndpoint = "http://localhost:8080/mcp";
constexpr std::string_view kLoopbackPrmUrl = "http://localhost:8080/.well-known/oauth-protected-resource/mcp";
constexpr std::string_view kLoopbackChallenge = R"(Bearer resource_metadata="http://localhost:8080/.well-known/oauth-protected-resource/mcp")";
constexpr std::string_view kProtocolVersion = "2025-11-25";
constexpr std::string_view kSessionId = "gap-auth-session";
constexpr std::string_view kToken = "gap-token";
constexpr std::string_view kExpectedState = "expected-state";
const std::chrono::system_clock::time_point kNow {std::chrono::seconds(1800000000)};

// ---------------------------------------------------------------------------
// Synchronisation helpers
// ---------------------------------------------------------------------------

/// One-shot latch with bounded waits.
class Latch
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  [[nodiscard]] auto isOpen() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return open_;
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return open_; });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  bool open_ = false;
};

/// Runs its function when the scope ends, also while a failed REQUIRE unwinds.
class ScopeExit
{
public:
  explicit ScopeExit(std::function<void()> onExit)
    : onExit_(std::move(onExit))
  {
  }

  ~ScopeExit()
  {
    try
    {
      onExit_();
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - cleanup must not throw from a destructor
    {
    }
  }

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit(ScopeExit &&) = delete;
  auto operator=(const ScopeExit &) -> ScopeExit & = delete;
  auto operator=(ScopeExit &&) -> ScopeExit & = delete;

private:
  std::function<void()> onExit_;
};

/// A call on its own thread. The destructor waits up to `settle` for it to end and joins it; a call
/// that is still running then would leave its captures dangling, so the process is abandoned. A case
/// declares the release of whatever the call waits on after the BackgroundCall, so it runs first.
class BackgroundCall
{
public:
  explicit BackgroundCall(std::function<void()> call, std::chrono::milliseconds settle = kMustHappen)
    : done_(std::make_shared<Latch>())
    , settle_(settle)
  {
    thread_ = std::thread(
      [done = done_, call = std::move(call)]() -> void
      {
        try
        {
          call();
        }
        catch (...)  // NOLINT(bugprone-empty-catch) - a call that must report its outcome records it itself
        {
        }
        done->open();
      });
  }

  ~BackgroundCall()
  {
    if (!done_->waitFor(settle_))
    {
      cm_support::failAndAbandon("a background call of the case did not end after its release");
    }
    thread_.join();
  }

  BackgroundCall(const BackgroundCall &) = delete;
  BackgroundCall(BackgroundCall &&) = delete;
  auto operator=(const BackgroundCall &) -> BackgroundCall & = delete;
  auto operator=(BackgroundCall &&) -> BackgroundCall & = delete;

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool { return done_->waitFor(limit); }

private:
  std::shared_ptr<Latch> done_;
  std::chrono::milliseconds settle_;
  std::thread thread_;
};

/// Installs the CachingAccessTokenProvider test hook for the scope of a case.
class ScopedSyncHook
{
public:
  explicit ScopedSyncHook(std::function<void(auth::detail::CachingTokenProviderSyncPoint)> hook) { auth::detail::setCachingTokenProviderSyncHook(std::move(hook)); }

  ~ScopedSyncHook()
  {
    try
    {
      auth::detail::setCachingTokenProviderSyncHook({});
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - cleanup must not throw from a destructor
    {
    }
  }

  ScopedSyncHook(const ScopedSyncHook &) = delete;
  ScopedSyncHook(ScopedSyncHook &&) = delete;
  auto operator=(const ScopedSyncHook &) -> ScopedSyncHook & = delete;
  auto operator=(ScopedSyncHook &&) -> ScopedSyncHook & = delete;
};

// ---------------------------------------------------------------------------
// Loopback receiver helpers
// ---------------------------------------------------------------------------

auto sendLoopbackCallback(std::uint16_t port, std::string pathAndQuery) -> http::ServerResponse
{
  http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(port);
  const http::HttpClientRuntime runtime(options);

  http::ServerRequest request;
  request.method = http::ServerRequestMethod::kGet;
  request.path = std::move(pathAndQuery);
  return runtime.execute(request);
}

/// How one waitForAuthorizationCode() call ended.
struct WaitOutcome
{
  std::mutex mutex;
  std::optional<auth::LoopbackAuthorizationCode> code;
  std::optional<auth::LoopbackReceiverErrorCode> receiverError;
  bool futureError = false;
  bool otherError = false;
  std::string text;

  [[nodiscard]] auto describe() -> std::string
  {
    const std::scoped_lock lock(mutex);
    if (code.has_value())
    {
      return "returned code '" + code->code + "'";
    }
    if (receiverError.has_value())
    {
      return "LoopbackReceiverError " + std::to_string(static_cast<int>(*receiverError)) + ": " + text;
    }
    if (futureError || otherError)
    {
      return text;
    }
    return "still waiting";
  }

  /// The call reached the receiver after stop(): it was refused as "not started", it never waited.
  [[nodiscard]] auto refusedAsNotStarted() -> bool
  {
    const std::scoped_lock lock(mutex);
    return receiverError == auth::LoopbackReceiverErrorCode::kNetworkFailure && text.find("must be started") != std::string::npos;
  }
};

/// Announces itself on `entering`, then waits for the code and records how the wait ended.
auto waitForCode(auth::LoopbackRedirectReceiver *receiver, const std::shared_ptr<WaitOutcome> &outcome, const std::shared_ptr<Latch> &entering) -> std::function<void()>
{
  return [receiver, outcome, entering]() -> void
  {
    entering->open();
    try
    {
      auth::LoopbackAuthorizationCode code = receiver->waitForAuthorizationCode(std::string(kExpectedState), kWaiterTimeout);
      const std::scoped_lock lock(outcome->mutex);
      outcome->code = std::move(code);
    }
    catch (const auth::LoopbackReceiverError &error)
    {
      const std::scoped_lock lock(outcome->mutex);
      outcome->receiverError = error.code();
      outcome->text = error.what();
    }
    catch (const std::future_error &error)
    {
      const std::scoped_lock lock(outcome->mutex);
      outcome->futureError = true;
      outcome->text = std::string("std::future_error escaped: ") + error.what();
    }
    catch (const std::exception &error)
    {
      const std::scoped_lock lock(outcome->mutex);
      outcome->otherError = true;
      outcome->text = std::string("unexpected exception: ") + error.what();
    }
  };
}

// ---------------------------------------------------------------------------
// Token provider and HTTP client helpers
// ---------------------------------------------------------------------------

auto publicResolver() -> auth::DiscoveryDnsResolver
{
  return [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

auto fixedClock() -> auth::OAuthClock
{
  return []() -> std::chrono::system_clock::time_point { return kNow; };
}

auto bearerSuccess(std::string_view token) -> auth::OAuthTokenResult
{
  auth::OAuthTokenSuccess success;
  success.accessToken = std::string(token);
  success.tokenType = "Bearer";
  success.expiresIn = std::chrono::seconds(3600);
  success.issuer = std::string(kIssuer);
  return success;
}

auto protectedResourceMetadata(std::string_view resource, std::string_view issuer) -> std::string
{
  return std::string(R"({"resource":")") + std::string(resource) + R"(","authorization_servers":[")" + std::string(issuer) + R"("]})";
}

auto authorizationServerMetadata(std::string_view issuer) -> std::string
{
  const std::string base(issuer);
  return R"({"issuer":")" + base + R"(","token_endpoint":")" + base
    + R"(/token","grant_types_supported":["client_credentials"],"token_endpoint_auth_methods_supported":["client_secret_basic"]})";
}

/// Answers from `documents`; 404 for anything else.
auto documentResponse(const std::map<std::string, std::string> &documents, const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
{
  auth::DiscoveryHttpResponse response;
  const auto found = documents.find(request.url);
  if (found == documents.end())
  {
    response.statusCode = 404;
    return response;
  }

  response.statusCode = 200;
  response.headers.push_back(auth::DiscoveryHeader {"Content-Type", "application/json"});
  response.body = found->second;
  return response;
}

auto tokenEndpointResponse() -> auth::OAuthHttpResponse
{
  auth::OAuthHttpResponse response;
  response.statusCode = 200;
  response.headers.push_back(auth::OAuthHttpHeader {"Content-Type", "application/json"});
  response.body = R"({"access_token":")" + std::string(kToken) + R"(","token_type":"Bearer","expires_in":3600})";
  return response;
}

auto clientCredentialsOptions() -> auth::OAuthResourceAuthorizationOptions
{
  auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = std::string(kEndpoint);
  options.client.clientId = "gap-client";
  options.client.clientSecret = "gap-secret-7Fjfp0ZBr1KtDRbn";
  options.bindCredentialsOnFirstDiscovery = true;
  options.clock = fixedClock();
  return options;
}

/// The MCP endpoint behind the client's RequestExecutor. Records every request as
/// "<METHOD> <Authorization or ->"; a request carrying an accepted token gets POST 202 or
/// DELETE 200, every other request a 401 with the challenge.
struct McpPeer
{
  std::mutex mutex;
  std::vector<std::string> log;
  std::vector<std::string> acceptedTokens;
  std::string challenge = std::string(kChallenge);
  Latch deleteWithoutToken;

  [[nodiscard]] auto entries() -> std::string
  {
    const std::scoped_lock lock(mutex);
    std::string joined;
    for (const std::string &entry : log)
    {
      joined += entry + "; ";
    }
    return joined;
  }
};

auto mcpExecutor(const std::shared_ptr<McpPeer> &peer) -> http::StreamableHttpClient::RequestExecutor
{
  return [peer](const http::ServerRequest &request) -> http::ServerResponse
  {
    const std::optional<std::string> authorization = http::getHeader(request.headers, http::kHeaderAuthorization);
    const bool isDelete = request.method == http::ServerRequestMethod::kDelete;
    bool accepted = false;
    {
      const std::scoped_lock lock(peer->mutex);
      peer->log.push_back(std::string(isDelete ? "DELETE " : "POST ") + authorization.value_or("-"));
      for (const std::string &token : peer->acceptedTokens)
      {
        accepted = accepted || authorization == "Bearer " + token;
      }
    }

    http::ServerResponse response;
    if (accepted)
    {
      response.statusCode = isDelete ? 200 : 202;
      return response;
    }

    if (isDelete && !authorization.has_value())
    {
      peer->deleteWithoutToken.open();
    }
    response.statusCode = 401;
    const std::scoped_lock lock(peer->mutex);
    response.headers.push_back(http::Header {std::string(http::kHeaderWwwAuthenticate), peer->challenge});
    return response;
  };
}

/// A started Streamable HTTP client transport whose session is already established, so its
/// stop() sends the session DELETE.
auto makeSessionTransport(std::shared_ptr<auth::AccessTokenProvider> provider, http::StreamableHttpClient::RequestExecutor executor, std::string_view endpoint)
  -> std::shared_ptr<mcp::transport::Transport>
{
  const auto headerState = std::make_shared<http::SharedHeaderState>();
  REQUIRE(headerState->captureFromInitializeResponse(std::optional<std::string_view>(kSessionId), kProtocolVersion));

  http::StreamableHttpClientOptions options;
  options.endpointUrl = std::string(endpoint);
  options.accessTokenProvider = std::move(provider);
  options.headerState = headerState;
  options.enableGetListen = false;
  auto transport = mcp::transport::makeStreamableHttpClientTransport(std::move(options), std::move(executor), nullptr);
  transport->start();
  return transport;
}

auto notification() -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification message;
  message.method = "notifications/roots/list_changed";
  return mcp::jsonrpc::Message {message};
}

/// A loopback TCP port whose connections complete in the kernel backlog and are never read or
/// answered. close() resets them.
class SilentLoopbackPort
{
public:
  SilentLoopbackPort()
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
  {
  }

  [[nodiscard]] auto base() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()); }

  auto close() -> void
  {
    boost::system::error_code ignored;
    acceptor_.close(ignored);
  }

private:
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
};

auto registrationResponse(const std::string &clientId) -> auth::ClientRegistrationHttpResponse
{
  auth::ClientRegistrationHttpResponse response;
  response.statusCode = 201;
  response.headers.push_back({"Content-Type", "application/json"});
  response.body = R"({"client_id":")" + clientId + R"(","redirect_uris":["http://127.0.0.1:8721/callback"],"token_endpoint_auth_method":"none"})";
  return response;
}

}  // namespace

// ---------------------------------------------------------------------------
// G-46: destroying a running LoopbackRedirectReceiver without stop()
// ---------------------------------------------------------------------------

// Plan model (M5, section 6.5): a destructor is stop(); the receiver's state is destroyed only
// after every callback that used it, so the destruction is ordered after them.
//
// A callback arrives that nobody waits for (no waitForAuthorizationCode): the receiver stores it
// as pending, with heap strings the I/O thread allocated. The case learns that the callback was
// answered through a relaxed atomic only, which gives this thread no happens-before edge to the
// callback; ThreadSanitizer then judges only the edges the receiver itself provides. Today ~Impl
// destroys the pending code and the mutex before ~HttpServerRuntime joins the I/O threads, so
// nothing orders the destruction after the callback, and the same missing edge lets a callback
// still in flight run on destroyed members. Without a sanitizer the case passes.
TEST_CASE("loopback receiver: destroying a running receiver without stop() is ordered after the callback it answered", "[concurrency][gap][cm-prefix][GAP-N-951]")
{
  auto receiver = std::make_unique<auth::LoopbackRedirectReceiver>();
  receiver->start();
  const std::uint16_t port = receiver->localPort();
  REQUIRE(port != 0);

  const std::string query = "/callback?code=" + std::string(200, 'c') + "&state=" + std::string(200, 's');
  std::atomic<bool> answered {false};
  std::atomic<int> status {0};
  std::thread browser(
    [port, query, &answered, &status]() -> void
    {
      try
      {
        status.store(sendLoopbackCallback(port, query).statusCode, std::memory_order_relaxed);
      }
      catch (...)
      {
        status.store(-1, std::memory_order_relaxed);
      }
      answered.store(true, std::memory_order_relaxed);
    });
  const ScopeExit joinBrowser(
    [&browser]() -> void
    {
      if (browser.joinable())
      {
        browser.join();
      }
    });

  const auto deadline = std::chrono::steady_clock::now() + kMustHappen;
  while (!answered.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::yield();
  }
  REQUIRE(answered.load(std::memory_order_relaxed));

  receiver.reset();
  browser.join();
  CHECK(status.load(std::memory_order_relaxed) == 200);
}

// ---------------------------------------------------------------------------
// G-55: waitForAuthorizationCode races
// ---------------------------------------------------------------------------

// Plan model (M6, AUX sizing): stop() completes every pending wait with an error.
TEST_CASE("loopback receiver: stop() wakes a parked waitForAuthorizationCode with a LoopbackReceiverError", "[concurrency][gap][cm-prefix][GAP-P-951]")
{
  for (int attempt = 0; attempt < kWaiterAttempts; ++attempt)
  {
    auth::LoopbackRedirectReceiver receiver;
    receiver.start();
    const auto outcome = std::make_shared<WaitOutcome>();
    const auto entering = std::make_shared<Latch>();
    const auto finished = std::make_shared<Latch>();
    // A waiter stop() does not wake ends at its own timeout; the BackgroundCall waits for that.
    const BackgroundCall waiter(
      [call = waitForCode(&receiver, outcome, entering), finished]() -> void
      {
        call();
        finished->open();
      },
      kPeerSafety);
    REQUIRE(entering->waitFor(kMustHappen));

    receiver.stop();
    const bool woken = finished->waitFor(kBound);
    if (woken && outcome->refusedAsNotStarted())
    {
      // stop() came before the waiter reached the receiver: not the interleaving under test.
      continue;
    }

    INFO("waiter: " << outcome->describe());
    REQUIRE(woken);
    REQUIRE(outcome->receiverError.has_value());
    CHECK(*outcome->receiverError != auth::LoopbackReceiverErrorCode::kTimeout);
    return;
  }

  FAIL("stop() ran before the waiter reached the receiver in every attempt");
}

// Plan model (M6, AUX sizing): the promise/future pair belongs to one wait, not to the receiver;
// a restart never touches a wait of an earlier start, which stop() has already completed.
TEST_CASE("loopback receiver: a waiter parked before stop() ends with a LoopbackReceiverError, not with the restarted receiver's result",
          "[concurrency][gap][cm-prefix][GAP-P-952]")
{
  for (int attempt = 0; attempt < kWaiterAttempts; ++attempt)
  {
    auto receiver = std::make_unique<auth::LoopbackRedirectReceiver>();
    receiver->start();
    const auto outcome = std::make_shared<WaitOutcome>();
    const auto entering = std::make_shared<Latch>();
    const auto finished = std::make_shared<Latch>();
    const BackgroundCall waiter(
      [call = waitForCode(receiver.get(), outcome, entering), finished]() -> void
      {
        call();
        finished->open();
      },
      kPeerSafety);
    REQUIRE(entering->waitFor(kMustHappen));

    receiver->stop();
    if (finished->waitFor(kBound) && outcome->refusedAsNotStarted())
    {
      // stop() came before the waiter reached the receiver: not the interleaving under test.
      continue;
    }

    receiver->start();
    const bool endedByRestart = finished->waitFor(kBound);
    if (!endedByRestart)
    {
      // Release: destroying the receiver destroys the promise the waiter may now be blocked on.
      receiver.reset();
      if (!finished->waitFor(kMustHappen))
      {
        cm_support::failAndAbandon("the waiter parked before stop() still blocks after the restarted receiver was destroyed");
      }
    }

    INFO("waiter: " << outcome->describe());
    CHECK(endedByRestart);
    CHECK_FALSE(outcome->futureError);
    REQUIRE(outcome->receiverError.has_value());
    return;
  }

  FAIL("stop() ran before the waiter reached the receiver in every attempt");
}

// Plan model (M6): one start has one result; a second waiter of the same start gets a
// LoopbackReceiverError, never the shared future (no std::future_error, no crash).
TEST_CASE("loopback receiver: two waiters of one start never share its result future", "[concurrency][gap][cm-prefix][GAP-N-952]")
{
  for (int round = 0; round < kTwoWaiterRounds; ++round)
  {
    auth::LoopbackRedirectReceiver receiver;
    receiver.start();
    const std::uint16_t port = receiver.localPort();
    REQUIRE(port != 0);

    const auto first = std::make_shared<WaitOutcome>();
    const auto second = std::make_shared<WaitOutcome>();
    const auto firstEntering = std::make_shared<Latch>();
    const auto secondEntering = std::make_shared<Latch>();
    const auto firstFinished = std::make_shared<Latch>();
    const auto secondFinished = std::make_shared<Latch>();
    const BackgroundCall firstWaiter(
      [call = waitForCode(&receiver, first, firstEntering), firstFinished]() -> void
      {
        call();
        firstFinished->open();
      },
      kPeerSafety);
    const BackgroundCall secondWaiter(
      [call = waitForCode(&receiver, second, secondEntering), secondFinished]() -> void
      {
        call();
        secondFinished->open();
      },
      kPeerSafety);
    REQUIRE(firstEntering->waitFor(kMustHappen));
    REQUIRE(secondEntering->waitFor(kMustHappen));

    const http::ServerResponse response = sendLoopbackCallback(port, "/callback?code=gap-code&state=" + std::string(kExpectedState));
    REQUIRE(firstFinished->waitFor(kMustHappen));
    REQUIRE(secondFinished->waitFor(kMustHappen));

    INFO("round " << round << "; callback status " << response.statusCode << "; first waiter: " << first->describe() << "; second waiter: " << second->describe());
    CHECK_FALSE(first->futureError);
    CHECK_FALSE(second->futureError);
    CHECK_FALSE(first->otherError);
    CHECK_FALSE(second->otherError);
    const int codes = (first->code.has_value() ? 1 : 0) + (second->code.has_value() ? 1 : 0);
    const int refusals = (first->receiverError.has_value() ? 1 : 0) + (second->receiverError.has_value() ? 1 : 0);
    REQUIRE(codes == 1);
    REQUIRE(refusals == 1);
    CHECK((first->code.has_value() ? first->code->code : second->code->code) == "gap-code");
  }
}

// ---------------------------------------------------------------------------
// G-52: token-provider single-flight waits are untimed and uncancellable
// ---------------------------------------------------------------------------

// Plan model (6.3 join rule, M6): a wait never waits for the caller's own frames. A leader whose
// token request goes through something that uses the same provider (an MCP client, for example)
// gets an answer from that nested call instead of parking on its own acquisition.
TEST_CASE("token provider: an accessToken() call from inside the provider's own acquisition returns instead of waiting on itself", "[concurrency][gap][cm-prefix][GAP-P-953]")
{
  struct Shared
  {
    Latch nestedAttached;
    Latch nestedReturned;
    std::weak_ptr<auth::CachingAccessTokenProvider> provider;
    std::mutex mutex;
    std::string nestedResult = "none";
  };
  const auto shared = std::make_shared<Shared>();
  const ScopedSyncHook syncHook(
    [shared](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        shared->nestedAttached.open();
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuer);
  options.clock = fixedClock();
  options.acquireToken = [shared]() -> auth::OAuthTokenResult
  {
    if (const std::shared_ptr<auth::CachingAccessTokenProvider> provider = shared->provider.lock())
    {
      std::string result;
      try
      {
        result = "token " + provider->accessToken().value_or("<none>");
      }
      catch (const std::exception &error)
      {
        result = std::string("error ") + error.what();
      }
      const std::scoped_lock lock(shared->mutex);
      shared->nestedResult = std::move(result);
    }
    shared->nestedReturned.open();
    return bearerSuccess("outer-token");
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  shared->provider = provider;

  std::optional<BackgroundCall> outer;
  outer.emplace([provider]() -> void { static_cast<void>(provider->accessToken()); });
  const bool returnedInTime = outer->waitFor(kBound);
  const bool nestedParkedOnItself = shared->nestedAttached.isOpen() && !shared->nestedReturned.isOpen();
  if (!returnedInTime)
  {
    // Release: rebind() supersedes the pending acquisition and wakes its waiters; the nested call
    // then acquires through the new function and the outer call retries and returns.
    provider->rebind(std::string(kIssuer), []() -> auth::OAuthTokenResult { return bearerSuccess("rebound-token"); });
    if (!outer->waitFor(kMustHappen))
    {
      cm_support::failAndAbandon("the outer accessToken() call still blocks after rebind() released its nested call");
    }
  }
  outer.reset();

  std::string nestedResult;
  {
    const std::scoped_lock lock(shared->mutex);
    nestedResult = shared->nestedResult;
  }
  INFO("nested call attached as a waiter on its own acquisition and parked: " << nestedParkedOnItself << "; nested call ended with: " << nestedResult);
  REQUIRE(returnedInTime);
  REQUIRE(shared->nestedReturned.isOpen());
}

// Plan model (6.8, M6): the session DELETE on stop is cancellable and bounded by
// sessionTerminationTimeout; a DELETE that waits for another request's token acquisition is
// cancelled by stop() like any other pending operation.
TEST_CASE("token provider: transport stop() returns while its session DELETE waits for another request's token acquisition", "[concurrency][gap][cm-prefix][GAP-P-954]")
{
  struct Gate
  {
    Latch leaderInAcquire;
    Latch releaseAcquire;
    Latch waiterAttached;
  };
  const auto gate = std::make_shared<Gate>();
  const ScopedSyncHook syncHook(
    [gate](auth::detail::CachingTokenProviderSyncPoint point) -> void
    {
      if (point == auth::detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach)
      {
        gate->waiterAttached.open();
      }
    });

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuer);
  options.clock = fixedClock();
  options.acquireToken = [gate]() -> auth::OAuthTokenResult
  {
    gate->leaderInAcquire.open();
    static_cast<void>(gate->releaseAcquire.waitFor(kPeerSafety));
    return bearerSuccess(kToken);
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  const auto peer = std::make_shared<McpPeer>();
  peer->acceptedTokens = {std::string(kToken)};
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(provider, mcpExecutor(peer), kEndpoint);

  std::optional<BackgroundCall> sender;
  std::optional<BackgroundCall> stopper;
  const ScopeExit release([gate]() -> void { gate->releaseAcquire.open(); });
  sender.emplace([transport]() -> void { transport->send(notification()); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));

  stopper.emplace([transport]() -> void { transport->stop(); });
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);

  INFO("the session DELETE attached as a waiter on the other request's acquisition: " << gate->waiterAttached.isOpen() << "; peer saw: " << peer->entries());
  REQUIRE(stoppedInTime);
}

// Plan model (6.8, M6): as GAP-P-954, for a DELETE that waits for the discovery another
// request started (the ResourceAuthorizationSession single flight).
TEST_CASE("token provider: transport stop() returns while its session DELETE waits for the discovery another request started", "[concurrency][gap][cm-prefix][GAP-P-955]")
{
  struct Gate
  {
    Latch discoveryParked;
    Latch releaseDiscovery;
  };
  const auto gate = std::make_shared<Gate>();
  const auto documents = std::make_shared<std::map<std::string, std::string>>();
  (*documents)[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, kIssuer);
  (*documents)[std::string(kAsMetadataUrl)] = authorizationServerMetadata(kIssuer);

  auth::OAuthResourceAuthorizationOptions options = clientCredentialsOptions();
  options.discoveryDnsResolver = publicResolver();
  options.discoveryHttpFetcher = [gate, documents](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
  {
    gate->discoveryParked.open();
    static_cast<void>(gate->releaseDiscovery.waitFor(kPeerSafety));
    return documentResponse(*documents, request);
  };
  options.tokenHttpExecutor = [](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse { return tokenEndpointResponse(); };
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  const auto peer = std::make_shared<McpPeer>();
  peer->acceptedTokens = {std::string(kToken)};
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(provider, mcpExecutor(peer), kEndpoint);

  std::optional<BackgroundCall> sender;
  std::optional<BackgroundCall> stopper;
  const ScopeExit release([gate]() -> void { gate->releaseDiscovery.open(); });
  sender.emplace([transport]() -> void { transport->send(notification()); });
  REQUIRE(gate->discoveryParked.waitFor(kMustHappen));

  stopper.emplace([transport]() -> void { transport->stop(); });
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);

  INFO("the session DELETE was challenged before it waited: " << peer->deleteWithoutToken.isOpen() << "; peer saw: " << peer->entries());
  REQUIRE(stoppedInTime);
}

// ---------------------------------------------------------------------------
// G-53: auth I/O on a transport send cannot be cancelled
// ---------------------------------------------------------------------------

// Plan model (6.8, M6): the session DELETE on stop is cancellable and bounded by
// sessionTerminationTimeout, including the token request it needs. Here the DELETE is challenged,
// discovery succeeds, and the token request goes through the built-in token executor to a token
// endpoint that accepts the connection and never answers (tokenRequestTimeout 10 s).
TEST_CASE("auth I/O: transport stop() returns while its session DELETE's token request hangs in the built-in token executor", "[concurrency][gap][cm-prefix][GAP-P-956]")
{
  SilentLoopbackPort silent;
  const std::string issuer = silent.base();
  const auto documents = std::make_shared<std::map<std::string, std::string>>();
  (*documents)[std::string(kLoopbackPrmUrl)] = protectedResourceMetadata(kLoopbackEndpoint, issuer);
  (*documents)[issuer + "/.well-known/oauth-authorization-server"] = authorizationServerMetadata(issuer);

  auth::OAuthResourceAuthorizationOptions options = clientCredentialsOptions();
  options.mcpEndpointUrl = std::string(kLoopbackEndpoint);
  options.discoveryHttpFetcher = [documents](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse { return documentResponse(*documents, request); };
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.tokenRequestTimeout = kTokenRequestTimeout;
  const auto provider = std::make_shared<auth::OAuthClientCredentialsProvider>(std::move(options));
  const auto peer = std::make_shared<McpPeer>();
  peer->challenge = std::string(kLoopbackChallenge);
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(provider, mcpExecutor(peer), kLoopbackEndpoint);

  std::optional<BackgroundCall> stopper;
  // Release: closing the listening socket resets the connection the token request waits on.
  const ScopeExit release([&silent]() -> void { silent.close(); });
  stopper.emplace([transport]() -> void { transport->stop(); }, kTokenRequestTimeout + kMustHappen);
  const bool challenged = peer->deleteWithoutToken.waitFor(kMustHappen);
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);

  INFO("the session DELETE was challenged first: " << challenged << "; peer saw: " << peer->entries());
  REQUIRE(stoppedInTime);
}

// ---------------------------------------------------------------------------
// G-54: preflight DNS has no deadline
// ---------------------------------------------------------------------------

// Plan model (AUX sizing; plan 6.2): the DNS preflight runs under the retrieval's deadline.
// fetchDiscoveryResource promises "the request deadline of `policy`"; with a custom fetcher the
// preflight resolves the host first. The resolver hook stands in for a system resolver that does
// not answer (the default when no hook is set); it is called at the same place.
TEST_CASE("discovery: a custom-fetcher retrieval ends at its requestTimeout while its DNS preflight is still running", "[concurrency][gap][cm-prefix][GAP-P-957]")
{
  struct Gate
  {
    Latch resolverEntered;
    Latch releaseResolver;
    std::atomic<int> fetches {0};
  };
  struct Outcome
  {
    std::mutex mutex;
    std::optional<auth::AuthorizationDiscoveryErrorCode> discoveryError;
    std::string text = "returned without an error";
  };
  const auto gate = std::make_shared<Gate>();
  const auto outcome = std::make_shared<Outcome>();
  const auth::DiscoveryDnsResolver resolver = [gate](std::string_view) -> std::vector<std::string>
  {
    gate->resolverEntered.open();
    static_cast<void>(gate->releaseResolver.waitFor(kPeerSafety));
    return {"93.184.216.34"};
  };
  const auth::DiscoveryHttpFetcher fetcher = [gate](const auth::DiscoveryHttpRequest &) -> auth::DiscoveryHttpResponse
  {
    ++gate->fetches;
    auth::DiscoveryHttpResponse response;
    response.statusCode = 200;
    response.body = "{}";
    return response;
  };
  auth::DiscoverySecurityPolicy policy;
  policy.requestTimeout = kDiscoveryRequestTimeout;

  std::optional<BackgroundCall> retrieval;
  const ScopeExit release([gate]() -> void { gate->releaseResolver.open(); });
  retrieval.emplace(
    [outcome, fetcher, resolver, policy]() -> void
    {
      try
      {
        static_cast<void>(auth::fetchDiscoveryResource("https://metadata.example.com/document", fetcher, resolver, policy));
      }
      catch (const auth::AuthorizationDiscoveryError &error)
      {
        const std::scoped_lock lock(outcome->mutex);
        outcome->discoveryError = error.code();
        outcome->text = error.what();
      }
      catch (const std::exception &error)
      {
        const std::scoped_lock lock(outcome->mutex);
        outcome->text = std::string("unexpected exception: ") + error.what();
      }
    });
  REQUIRE(gate->resolverEntered.waitFor(kMustHappen));
  const bool endedInTime = retrieval->waitFor(kDiscoveryRequestTimeout + kBound);
  gate->releaseResolver.open();
  REQUIRE(retrieval->waitFor(kMustHappen));

  std::optional<auth::AuthorizationDiscoveryErrorCode> discoveryError;
  std::string text;
  {
    const std::scoped_lock lock(outcome->mutex);
    discoveryError = outcome->discoveryError;
    text = outcome->text;
  }
  INFO("retrieval ended with: " << text);
  REQUIRE(endedInTime);
  REQUIRE(discoveryError.has_value());
  CHECK(*discoveryError == auth::AuthorizationDiscoveryErrorCode::kNetworkFailure);
  CHECK(gate->fetches.load() == 0);
}

// ---------------------------------------------------------------------------
// G-57: concurrent dynamic client registrations for one issuer
// ---------------------------------------------------------------------------

// Plan model (AUX): one registration per issuer at a time; a caller that finds a registration
// for its issuer in flight waits for it and gets the same client, so the authorization server
// sees one registration request and the store holds the client both callers use.
TEST_CASE("client registration: two concurrent dynamic registrations for one issuer send one registration request", "[concurrency][gap][cm-prefix][GAP-N-953]")
{
  struct Registrar
  {
    std::mutex mutex;
    int calls = 0;
    Latch firstEntered;
    Latch secondEntered;
    Latch releaseFirst;
  };
  struct Result
  {
    std::mutex mutex;
    std::optional<std::string> clientId;
    std::string error;
  };
  const auto registrar = std::make_shared<Registrar>();
  const auto store = std::make_shared<auth::InMemoryClientCredentialsStore>();

  auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = std::string(kIssuer);
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.securityPolicy.dnsResolver = publicResolver();
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "GAP Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.credentialsStore = store;
  request.httpExecutor = [registrar](const auth::ClientRegistrationHttpRequest &) -> auth::ClientRegistrationHttpResponse
  {
    int call = 0;
    {
      const std::scoped_lock lock(registrar->mutex);
      call = ++registrar->calls;
    }
    if (call == 1)
    {
      registrar->firstEntered.open();
      static_cast<void>(registrar->releaseFirst.waitFor(kPeerSafety));
    }
    else
    {
      registrar->secondEntered.open();
    }
    return registrationResponse("gap-client-" + std::to_string(call));
  };

  const auto resolve = [request](const std::shared_ptr<Result> &result) -> std::function<void()>
  {
    return [request, result]() -> void
    {
      try
      {
        const auth::ClientRegistrationResult registration = auth::resolveClientRegistration(request);
        const std::scoped_lock lock(result->mutex);
        result->clientId = registration.client.clientId;
      }
      catch (const std::exception &error)
      {
        const std::scoped_lock lock(result->mutex);
        result->error = error.what();
      }
    };
  };

  const auto firstResult = std::make_shared<Result>();
  const auto secondResult = std::make_shared<Result>();
  std::optional<BackgroundCall> first;
  std::optional<BackgroundCall> second;
  const ScopeExit release([registrar]() -> void { registrar->releaseFirst.open(); });
  first.emplace(resolve(firstResult));
  REQUIRE(registrar->firstEntered.waitFor(kMustHappen));

  // Today the second call posts at once. After the fix it waits for the first registration, so
  // nothing reaches the registrar while the first one is held; kBound is that window.
  second.emplace(resolve(secondResult));
  const bool secondPosted = registrar->secondEntered.waitFor(kBound);
  registrar->releaseFirst.open();
  REQUIRE(first->waitFor(kMustHappen));
  REQUIRE(second->waitFor(kMustHappen));

  int calls = 0;
  {
    const std::scoped_lock lock(registrar->mutex);
    calls = registrar->calls;
  }
  const std::optional<auth::ResolvedClientIdentity> stored = store->load(kIssuer);
  std::optional<std::string> firstClient;
  std::optional<std::string> secondClient;
  {
    const std::scoped_lock lock(firstResult->mutex);
    firstClient = firstResult->clientId;
  }
  {
    const std::scoped_lock lock(secondResult->mutex);
    secondClient = secondResult->clientId;
  }
  INFO("registration requests: " << calls << "; first caller got " << firstClient.value_or("<error>") << "; second caller got " << secondClient.value_or("<error>")
                                 << "; store holds " << (stored.has_value() ? stored->clientId : std::string("<nothing>")));
  CHECK_FALSE(secondPosted);
  REQUIRE(calls == 1);
  REQUIRE(firstClient.has_value());
  REQUIRE(secondClient == firstClient);
  REQUIRE(stored.has_value());
  CHECK(stored->clientId == *firstClient);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

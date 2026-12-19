// Regressions for the authorization-flow rows the T0 audits added to the gap
// inventory (.mydocs/plans/plan-concurrency-model.md, Appendix A: G-46, G-52,
// G-53, G-55, G-57; audit: .docs/requirements/concurrency-audit-2026-12-06/auth-helpers.md,
// section "Concrete hazards").
//
// Every case asserts the behaviour the plan wants after its fix (sections 6.5
// and 6.8, and the AUX sizing of the audit). Cases tagged [cm-prefix] do not
// pass on today's code. GAP-N-951 fails only under ThreadSanitizer (lane L6).
//
// No case touches the network: MCP endpoints are RequestExecutors, discovery
// and token endpoints are scripted fetchers and executors, DNS is a resolver
// hook, and the only sockets are loopback ones the case owns.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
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
#include <variant>
#include <vector>

#include <boost/asio/buffer.hpp>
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

#if !defined(_WIN32)
#  include <cstdlib>
#  include <cstring>
#  include <filesystem>
#  include <system_error>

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

/// Installs the token endpoint pre-flight's test host lookup for the scope of a case.
class ScopedHostLookup
{
public:
  explicit ScopedHostLookup(auth::detail::TokenEndpointHostLookup lookup) { auth::detail::setTokenEndpointHostLookupHook(std::move(lookup)); }

  ~ScopedHostLookup()
  {
    try
    {
      auth::detail::setTokenEndpointHostLookupHook({});
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - cleanup must not throw from a destructor
    {
    }
  }

  ScopedHostLookup(const ScopedHostLookup &) = delete;
  ScopedHostLookup(ScopedHostLookup &&) = delete;
  auto operator=(const ScopedHostLookup &) -> ScopedHostLookup & = delete;
  auto operator=(ScopedHostLookup &&) -> ScopedHostLookup & = delete;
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

/// A loopback HTTP peer on a thread of its own: it accepts every connection and reads what
/// arrives, but never answers. It records that request bytes arrived and that a connection was
/// closed from the other side (end of stream or reset).
class HangingLoopbackPeer
{
public:
  HangingLoopbackPeer()
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , port_(acceptor_.local_endpoint().port())
  {
    accept();
    thread_ = std::thread([this]() -> void { io_.run(); });
  }

  ~HangingLoopbackPeer()
  {
    io_.stop();
    thread_.join();
  }

  HangingLoopbackPeer(const HangingLoopbackPeer &) = delete;
  HangingLoopbackPeer(HangingLoopbackPeer &&) = delete;
  auto operator=(const HangingLoopbackPeer &) -> HangingLoopbackPeer & = delete;
  auto operator=(HangingLoopbackPeer &&) -> HangingLoopbackPeer & = delete;

  [[nodiscard]] auto base() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_); }
  [[nodiscard]] auto requestArrived() const -> const Latch & { return requestArrived_; }
  [[nodiscard]] auto connectionClosed() const -> const Latch & { return connectionClosed_; }

private:
  struct Connection
  {
    explicit Connection(boost::asio::ip::tcp::socket accepted)
      : socket(std::move(accepted))
    {
    }

    boost::asio::ip::tcp::socket socket;
    std::array<char, 4096> buffer {};
  };

  auto accept() -> void
  {
    acceptor_.async_accept(
      [this](const boost::system::error_code &error, boost::asio::ip::tcp::socket socket) -> void
      {
        if (error)
        {
          return;
        }

        read(std::make_shared<Connection>(std::move(socket)));
        accept();
      });
  }

  /// The pending read owns the connection, so it lives until the other side closes it or the
  /// io_context is destroyed.
  auto read(const std::shared_ptr<Connection> &connection) -> void
  {
    connection->socket.async_read_some(boost::asio::buffer(connection->buffer),
                                       [this, connection](const boost::system::error_code &error, std::size_t /*bytes*/) -> void
                                       {
                                         if (error)
                                         {
                                           connectionClosed_.open();
                                           return;
                                         }

                                         requestArrived_.open();
                                         read(connection);
                                       });
  }

  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  std::uint16_t port_ = 0;
  Latch requestArrived_;
  Latch connectionClosed_;
  std::thread thread_;
};

/// Forwards every call to a provider it owns and records the calls: which ones run, and how each
/// one ended. detachWhileRunning() hands the provider out while calls run inside it, so a case
/// can destroy it under them; a call that starts after that fails without reaching it.
class ObservedProvider final : public auth::AccessTokenProvider
{
public:
  explicit ObservedProvider(std::unique_ptr<auth::AccessTokenProvider> inner)
    : inner_(std::move(inner))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    std::optional<std::string> token;
    run("accessToken", [&token](auth::AccessTokenProvider &inner) -> void { token = inner.accessToken(); });
    return token;
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    std::optional<TokenWithContext> pair;
    run("accessTokenWithContext", [&pair](auth::AccessTokenProvider &inner) -> void { pair = inner.accessTokenWithContext(); });
    return pair;
  }

  auto handleUnauthorized(const auth::AccessTokenRejection &rejection) -> void override
  {
    run("handleUnauthorized", [&rejection](auth::AccessTokenProvider &inner) -> void { inner.handleUnauthorized(rejection); });
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    std::optional<std::string> context;
    run("authorizationContext", [&context](auth::AccessTokenProvider &inner) -> void { context = inner.authorizationContext(); });
    return context;
  }

  /// The provider, when exactly `running` calls run inside it; nullptr otherwise.
  [[nodiscard]] auto detachWhileRunning(std::size_t running) -> std::unique_ptr<auth::AccessTokenProvider>
  {
    const std::scoped_lock lock(mutex_);
    return running_.size() == running ? std::move(inner_) : nullptr;
  }

  [[nodiscard]] auto waitForRunning(std::string_view call, std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this, call]() -> bool { return std::find(running_.begin(), running_.end(), call) != running_.end(); });
  }

  [[nodiscard]] auto waitForIdle(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, limit, [this]() -> bool { return running_.empty(); });
  }

  /// Whether a call ended as "<call>: <outcome>" with `text` in it.
  [[nodiscard]] auto endedWith(std::string_view text) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return std::any_of(ended_.begin(), ended_.end(), [text](const std::string &entry) -> bool { return entry.find(text) != std::string::npos; });
  }

  [[nodiscard]] auto describe() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    std::string described = "running:";
    for (const std::string &call : running_)
    {
      described += " " + call;
    }
    described += "; ended:";
    for (const std::string &entry : ended_)
    {
      described += " [" + entry + "]";
    }
    return described;
  }

private:
  auto run(const char *call, const std::function<void(auth::AccessTokenProvider &)> &body) const -> void
  {
    auth::AccessTokenProvider *inner = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      if (inner_ == nullptr)
      {
        throw auth::OAuthClientError(auth::OAuthClientErrorCode::kNetworkFailure, "the case destroyed the provider");
      }

      inner = inner_.get();
      running_.emplace_back(call);
    }
    cv_.notify_all();

    try
    {
      body(*inner);
    }
    catch (const std::exception &error)
    {
      finish(call, std::string("threw: ") + error.what());
      throw;
    }
    finish(call, "returned");
  }

  auto finish(const char *call, const std::string &outcome) const -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      running_.erase(std::find(running_.begin(), running_.end(), call));
      ended_.push_back(std::string(call) + ": " + outcome);
    }
    cv_.notify_all();
  }

  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  std::unique_ptr<auth::AccessTokenProvider> inner_;
  mutable std::vector<std::string> running_;
  mutable std::vector<std::string> ended_;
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
// callback; ThreadSanitizer then judges only the edges the receiver itself provides. Destroying
// the receiver is a stop(), which returns only after the callback server's handlers ended, so
// the pending code and the mutex are destroyed after the callback; freed earlier, nothing would
// order their destruction after it, and a callback still in flight would run on freed state.
// Without a sanitizer the case passes either way.
TEST_CASE("loopback receiver: destroying a running receiver without stop() is ordered after the callback it answered", "[concurrency][gap][GAP-N-951]")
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
TEST_CASE("loopback receiver: stop() wakes a parked waitForAuthorizationCode with a LoopbackReceiverError", "[concurrency][gap][GAP-P-951]")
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
TEST_CASE("loopback receiver: a waiter parked before stop() ends with a LoopbackReceiverError, not with the restarted receiver's result", "[concurrency][gap][GAP-P-952]")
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
TEST_CASE("loopback receiver: two waiters of one start never share its result future", "[concurrency][gap][GAP-N-952]")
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
// gets an answer from that nested call instead of parking on its own acquisition: the nested call
// runs one nested acquisition, and its token answers that call only. It is not cached and does not
// answer the outer acquisition.
TEST_CASE("token provider: an accessToken() call from inside the provider's own acquisition returns instead of waiting on itself", "[concurrency][gap][GAP-P-953]")
{
  struct Shared
  {
    Latch nestedAttached;
    Latch nestedReturned;
    std::weak_ptr<auth::CachingAccessTokenProvider> provider;
    std::mutex mutex;
    int acquisitions = 0;
    std::string nestedResult = "none";
    std::string outerResult = "none";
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
    int acquisition = 0;
    {
      const std::scoped_lock lock(shared->mutex);
      acquisition = ++shared->acquisitions;
    }
    if (acquisition != 1)
    {
      return bearerSuccess("nested-token");
    }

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
  outer.emplace(
    [provider, shared]() -> void
    {
      std::string result;
      try
      {
        result = provider->accessToken().value_or("<none>");
      }
      catch (const std::exception &error)
      {
        result = std::string("error ") + error.what();
      }
      const std::scoped_lock lock(shared->mutex);
      shared->outerResult = std::move(result);
    });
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
  std::string outerResult;
  int acquisitions = 0;
  {
    const std::scoped_lock lock(shared->mutex);
    nestedResult = shared->nestedResult;
    outerResult = shared->outerResult;
    acquisitions = shared->acquisitions;
  }
  INFO("nested call attached as a waiter on its own acquisition and parked: " << nestedParkedOnItself << "; nested call ended with: " << nestedResult
                                                                              << "; outer call ended with: " << outerResult);
  REQUIRE(returnedInTime);
  REQUIRE(shared->nestedReturned.isOpen());
  CHECK(nestedResult == "token nested-token");
  CHECK(outerResult == "outer-token");
  // The nested token answered the nested call only: the cache holds the outer acquisition's token.
  CHECK(provider->accessToken() == std::optional<std::string>("outer-token"));
  CHECK(acquisitions == 2);
}

// An acquireToken that calls accessToken() every time it runs must not recurse without end: the
// call from inside the outer acquisition runs one nested acquisition, and the call that nested
// acquisition makes fails instead of starting a third.
TEST_CASE("token provider: an accessToken() call from inside a nested acquisition fails instead of starting another", "[concurrency][gap][GAP-N-954]")
{
  /// Acquisitions this case lets call accessToken(); a provider that recursed without end stops here.
  static constexpr int kRecursionGuard = 8;
  struct Shared
  {
    std::weak_ptr<auth::CachingAccessTokenProvider> provider;
    std::mutex mutex;
    int acquisitions = 0;
    /// Results of the nested accessToken() calls, innermost first.
    std::vector<std::string> nestedResults;
    std::optional<auth::OAuthClientErrorCode> innermostErrorCode;
    std::string outerResult = "none";
  };
  const auto shared = std::make_shared<Shared>();

  auth::CachingAccessTokenProviderOptions options;
  options.issuer = std::string(kIssuer);
  options.clock = fixedClock();
  options.acquireToken = [shared]() -> auth::OAuthTokenResult
  {
    int acquisition = 0;
    {
      const std::scoped_lock lock(shared->mutex);
      acquisition = ++shared->acquisitions;
    }
    const std::shared_ptr<auth::CachingAccessTokenProvider> provider = shared->provider.lock();
    if (acquisition <= kRecursionGuard && provider != nullptr)
    {
      std::string result;
      std::optional<auth::OAuthClientErrorCode> errorCode;
      try
      {
        result = "token " + provider->accessToken().value_or("<none>");
      }
      catch (const auth::OAuthClientError &error)
      {
        errorCode = error.code();
        result = std::string("OAuthClientError ") + error.what();
      }
      catch (const std::exception &error)
      {
        result = std::string("error ") + error.what();
      }
      const std::scoped_lock lock(shared->mutex);
      if (shared->nestedResults.empty())
      {
        shared->innermostErrorCode = errorCode;
      }
      shared->nestedResults.push_back(std::move(result));
    }
    return bearerSuccess("token-" + std::to_string(acquisition));
  };
  const auto provider = std::make_shared<auth::CachingAccessTokenProvider>(std::move(options));
  shared->provider = provider;

  std::optional<BackgroundCall> outer;
  outer.emplace(
    [provider, shared]() -> void
    {
      std::string result;
      try
      {
        result = provider->accessToken().value_or("<none>");
      }
      catch (const std::exception &error)
      {
        result = std::string("error ") + error.what();
      }
      const std::scoped_lock lock(shared->mutex);
      shared->outerResult = std::move(result);
    });
  const bool returnedInTime = outer->waitFor(kBound);
  if (!returnedInTime)
  {
    // Release: rebind() supersedes the pending acquisition and wakes its waiters; the parked call
    // then acquires through the new function and the outer call retries and returns.
    provider->rebind(std::string(kIssuer), []() -> auth::OAuthTokenResult { return bearerSuccess("rebound-token"); });
    if (!outer->waitFor(kMustHappen))
    {
      cm_support::failAndAbandon("the outer accessToken() call still blocks after rebind() released its nested calls");
    }
  }
  outer.reset();

  std::vector<std::string> nestedResults;
  std::optional<auth::OAuthClientErrorCode> innermostErrorCode;
  std::string outerResult;
  int acquisitions = 0;
  {
    const std::scoped_lock lock(shared->mutex);
    nestedResults = shared->nestedResults;
    innermostErrorCode = shared->innermostErrorCode;
    outerResult = shared->outerResult;
    acquisitions = shared->acquisitions;
  }
  std::string described;
  for (const std::string &result : nestedResults)
  {
    described += result + "; ";
  }
  INFO("acquisitions: " << acquisitions << "; nested calls ended with (innermost first): " << described << "outer call ended with: " << outerResult);
  REQUIRE(returnedInTime);
  REQUIRE(acquisitions == 2);
  REQUIRE(nestedResults.size() == 2);
  CHECK(innermostErrorCode == std::optional<auth::OAuthClientErrorCode>(auth::OAuthClientErrorCode::kInvalidInput));
  CHECK(nestedResults[1] == "token token-2");
  CHECK(outerResult == "token-1");
}

// Plan model (6.8, 6.5): the session DELETE on stop is asynchronous, cancellable and bounded by
// sessionTerminationTimeout, and SDK waits are cancellable. The token that DELETE needs is being
// acquired by another caller of the shared provider: a direct accessToken() call on a thread of
// the case, held in the user's acquireToken. That user code runs outside the transport under
// test, so its stop() has no running callback of its own to wait for, only the provider's
// single-flight wait. That wait has no deadline of its own and outlives the transport's stop();
// stopping the provider ends it while the acquisition still runs.
TEST_CASE("token provider: transport stop() returns while its session DELETE waits for a token acquisition another caller of the provider started", "[concurrency][gap][GAP-P-954]")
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
  auto owned = std::make_unique<auth::CachingAccessTokenProvider>(std::move(options));
  auth::CachingAccessTokenProvider *const provider = owned.get();
  const auto observed = std::make_shared<ObservedProvider>(std::move(owned));
  const auto peer = std::make_shared<McpPeer>();
  peer->acceptedTokens = {std::string(kToken)};
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(observed, mcpExecutor(peer), kEndpoint);

  std::optional<BackgroundCall> leader;
  std::optional<BackgroundCall> stopper;
  const ScopeExit release([gate]() -> void { gate->releaseAcquire.open(); });
  // The leading acquisition, outside the transport under test.
  leader.emplace([provider]() -> void { static_cast<void>(provider->accessToken()); });
  REQUIRE(gate->leaderInAcquire.waitFor(kMustHappen));

  stopper.emplace([transport]() -> void { transport->stop(); });
  // plan 6.8: the DELETE is bounded by sessionTerminationTimeout; the acquisition it waits for never ends while the gate is held.
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);
  const bool deleteWaits = gate->waiterAttached.waitFor(kMustHappen) && !observed->waitForIdle(std::chrono::milliseconds::zero());
  provider->stop();
  const bool waitEnded = observed->waitForIdle(kBound);

  INFO("the session DELETE attached as a waiter on the other caller's acquisition: " << gate->waiterAttached.isOpen() << "; peer saw: " << peer->entries()
                                                                                     << "; provider calls: " << observed->describe());
  REQUIRE(stoppedInTime);
  REQUIRE(deleteWaits);
  CHECK(waitEnded);
  CHECK(observed->endedWith("was stopped"));
}

// Plan model (6.8, 6.5): as GAP-P-954, for a DELETE that waits for the discovery another caller
// of the shared provider started (the ResourceAuthorizationSession single flight): a direct
// handleUnauthorized() call on a thread of the case, held in the user's discovery fetcher. The
// DELETE's wait has no deadline of its own and outlives the transport's stop(); the end of the
// discovery it waits for answers it.
TEST_CASE("token provider: transport stop() returns while its session DELETE waits for a discovery another caller of the provider started", "[concurrency][gap][GAP-P-955]")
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
  auto owned = std::make_unique<auth::OAuthClientCredentialsProvider>(std::move(options));
  auth::OAuthClientCredentialsProvider *const provider = owned.get();
  const auto observed = std::make_shared<ObservedProvider>(std::move(owned));
  const auto peer = std::make_shared<McpPeer>();
  peer->acceptedTokens = {std::string(kToken)};
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(observed, mcpExecutor(peer), kEndpoint);

  std::optional<BackgroundCall> leader;
  std::optional<BackgroundCall> stopper;
  const ScopeExit release([gate]() -> void { gate->releaseDiscovery.open(); });
  // The leading discovery, outside the transport under test: the challenge the MCP peer sends.
  leader.emplace(
    [provider]() -> void
    {
      auth::AccessTokenRejection rejection;
      rejection.wwwAuthenticate = {std::string(kChallenge)};
      provider->handleUnauthorized(rejection);
    });
  REQUIRE(gate->discoveryParked.waitFor(kMustHappen));

  stopper.emplace([transport]() -> void { transport->stop(); });
  // plan 6.8: the DELETE is bounded by sessionTerminationTimeout; the discovery it waits for never ends while the gate is held.
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);
  const bool deleteWaits = observed->waitForRunning("handleUnauthorized", kMustHappen);
  gate->releaseDiscovery.open();
  const bool waitEnded = observed->waitForIdle(kBound);

  INFO("the session DELETE was challenged before it waited: " << peer->deleteWithoutToken.isOpen() << "; peer saw: " << peer->entries()
                                                              << "; provider calls: " << observed->describe());
  REQUIRE(stoppedInTime);
  REQUIRE(deleteWaits);
  CHECK(waitEnded);
  CHECK(observed->endedWith("handleUnauthorized: returned"));
}

// ---------------------------------------------------------------------------
// G-53: auth I/O on a transport send cannot be cancelled
// ---------------------------------------------------------------------------

// Plan model (6.8, M6): the session DELETE on stop is cancellable and bounded by
// sessionTerminationTimeout, including the token request it needs. Here the DELETE is challenged,
// discovery succeeds, and the token request goes through the built-in token executor to a token
// endpoint that accepts the connection and never answers (tokenRequestTimeout 10 s). The
// request outlives the transport's stop(); destroying the provider ends it at once: the token
// endpoint sees its connection closed, and the provider call the DELETE made returns.
TEST_CASE("auth I/O: transport stop() returns while its session DELETE's token request hangs in the built-in token executor", "[concurrency][gap][GAP-P-956]")
{
  HangingLoopbackPeer tokenEndpoint;
  const std::string issuer = tokenEndpoint.base();
  const auto documents = std::make_shared<std::map<std::string, std::string>>();
  (*documents)[std::string(kLoopbackPrmUrl)] = protectedResourceMetadata(kLoopbackEndpoint, issuer);
  (*documents)[issuer + "/.well-known/oauth-authorization-server"] = authorizationServerMetadata(issuer);

  auth::OAuthResourceAuthorizationOptions options = clientCredentialsOptions();
  options.mcpEndpointUrl = std::string(kLoopbackEndpoint);
  options.discoveryHttpFetcher = [documents](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse { return documentResponse(*documents, request); };
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  options.tokenRequestTimeout = kTokenRequestTimeout;
  const auto observed = std::make_shared<ObservedProvider>(std::make_unique<auth::OAuthClientCredentialsProvider>(std::move(options)));
  const auto peer = std::make_shared<McpPeer>();
  peer->challenge = std::string(kLoopbackChallenge);
  const std::shared_ptr<mcp::transport::Transport> transport = makeSessionTransport(observed, mcpExecutor(peer), kLoopbackEndpoint);

  std::optional<BackgroundCall> stopper;
  stopper.emplace([transport]() -> void { transport->stop(); }, kTokenRequestTimeout + kMustHappen);
  const bool challenged = peer->deleteWithoutToken.waitFor(kMustHappen);
  const bool stoppedInTime = stopper->waitFor(kSessionTerminationTimeout + kBound);
  const bool requestHangs = tokenEndpoint.requestArrived().waitFor(kMustHappen) && !tokenEndpoint.connectionClosed().isOpen();

  INFO("the session DELETE was challenged first: " << challenged << "; peer saw: " << peer->entries());
  REQUIRE(stoppedInTime);
  REQUIRE(requestHangs);

  // The token request runs inside the one provider call that is running: the provider is
  // destroyed under it.
  std::unique_ptr<auth::AccessTokenProvider> detached = observed->detachWhileRunning(1);
  const bool destroyedUnderCall = detached != nullptr;
  detached.reset();
  const bool connectionClosed = tokenEndpoint.connectionClosed().waitFor(kBound);
  const bool callReturned = observed->waitForIdle(kBound);

  INFO("provider calls: " << observed->describe());
  REQUIRE(destroyedUnderCall);
  CHECK(connectionClosed);
  CHECK(callReturned);
  CHECK(observed->endedWith("threw"));
}

// Plan model (6.5, 6.8): destroying a provider ends what its calls wait for. With a custom token
// executor the SDK first looks the token endpoint host up itself (strict pre-flight), and the
// system resolver can hold that lookup up to its 30 s bound. Destroying the provider while a
// provider call waits for that lookup ends the call at once with the network-failure error,
// while the lookup is still held, and no token request is sent.
TEST_CASE("auth I/O: destroying the provider ends a provider call whose token endpoint pre-flight lookup stalls", "[concurrency][gap]")
{
  struct Stall
  {
    Latch entered;
    Latch release;
    Latch ended;
    std::atomic<int> tokenRequests {0};
  };
  const auto stall = std::make_shared<Stall>();
  const ScopedHostLookup lookup(
    [stall](const std::string & /*host*/) -> std::vector<std::string>
    {
      stall->entered.open();
      static_cast<void>(stall->release.waitFor(kPeerSafety));
      stall->ended.open();
      return {"93.184.216.34"};
    });

  const auto documents = std::make_shared<std::map<std::string, std::string>>();
  (*documents)[std::string(kPrmPathUrl)] = protectedResourceMetadata(kEndpoint, kIssuer);
  (*documents)[std::string(kAsMetadataUrl)] = authorizationServerMetadata(kIssuer);
  auth::OAuthResourceAuthorizationOptions options = clientCredentialsOptions();
  // Discovery resolves no name: the token endpoint pre-flight makes the only lookup.
  options.discoverySecurityPolicy.allowPrivateAndLocalAddresses = true;
  options.discoveryHttpFetcher = [documents](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse { return documentResponse(*documents, request); };
  options.tokenHttpExecutor = [stall](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse
  {
    ++stall->tokenRequests;
    return tokenEndpointResponse();
  };

  std::unique_ptr<auth::AccessTokenProvider> provider;
  SECTION("client credentials")
  {
    provider = std::make_unique<auth::OAuthClientCredentialsProvider>(std::move(options));
  }
  SECTION("enterprise-managed authorization")
  {
    auth::EnterpriseManagedAuthorizationOptions enterprise;
    enterprise.resourceAuthorization = std::move(options);
    enterprise.identityProvider.issuer = "https://idp.example.com";
    enterprise.identityProvider.tokenEndpoint = "https://idp.example.com/token";
    enterprise.identityProviderClient.clientId = "gap-idp-client";
    enterprise.identityAssertion = []() -> auth::EnterpriseIdentityAssertion
    {
      auth::EnterpriseIdentityAssertion assertion;
      assertion.subjectToken = "gap-id-token";
      return assertion;
    };
    provider = std::make_unique<auth::EnterpriseManagedAuthorizationProvider>(std::move(enterprise));
  }
  const auto observed = std::make_shared<ObservedProvider>(std::move(provider));
  auth::AccessTokenRejection rejection;
  rejection.wwwAuthenticate = {std::string(kChallenge)};
  observed->handleUnauthorized(rejection);

  std::optional<BackgroundCall> call;
  const ScopeExit release([stall]() -> void { stall->release.open(); });
  const auto errorCode = std::make_shared<std::optional<auth::OAuthClientErrorCode>>();
  call.emplace(
    [observed, errorCode]() -> void
    {
      try
      {
        static_cast<void>(observed->accessToken());
      }
      catch (const auth::OAuthClientError &error)
      {
        *errorCode = error.code();
      }
    });
  REQUIRE(stall->entered.waitFor(kMustHappen));

  std::unique_ptr<auth::AccessTokenProvider> detached = observed->detachWhileRunning(1);
  const bool destroyedUnderCall = detached != nullptr;
  detached.reset();
  const bool callReturned = call->waitFor(kBound);
  const bool lookupHeld = !stall->ended.isOpen();

  INFO("provider calls: " << observed->describe() << "; token requests sent: " << stall->tokenRequests.load());
  REQUIRE(destroyedUnderCall);
  // The call ended with the provider, not with the lookup it waited for.
  REQUIRE(callReturned);
  CHECK(lookupHeld);
  CHECK(*errorCode == std::optional<auth::OAuthClientErrorCode>(auth::OAuthClientErrorCode::kNetworkFailure));
  CHECK(stall->tokenRequests.load() == 0);
}

// ---------------------------------------------------------------------------
// Concurrent dynamic client registrations for one issuer
// ---------------------------------------------------------------------------

// Two concurrent registrations for one issuer through one credentials store register one
// client: the store keeps one client per issuer, the second caller waits for the registration
// in flight, and every caller ends with the client the store holds.
TEST_CASE("client registration: no caller of two concurrent dynamic registrations for one issuer uses a client the store does not hold", "[concurrency][gap][GAP-N-953]")
{
  struct Registrar
  {
    std::mutex mutex;
    int calls = 0;
    Latch firstEntered;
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

  // The second call starts while the first registration is held. It waits for that registration
  // instead of registering a client of its own; kBound is the window it is given to show that.
  second.emplace(resolve(secondResult));
  const bool secondReturnedWhileFirstHeld = second->waitFor(kBound);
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
  std::string firstError;
  std::string secondError;
  {
    const std::scoped_lock lock(firstResult->mutex);
    firstClient = firstResult->clientId;
    firstError = firstResult->error;
  }
  {
    const std::scoped_lock lock(secondResult->mutex);
    secondClient = secondResult->clientId;
    secondError = secondResult->error;
  }
  INFO("registration requests: " << calls << "; the second call returned while the first registration was held: " << secondReturnedWhileFirstHeld << "; first caller got "
                                 << firstClient.value_or("<error: " + firstError + ">") << "; second caller got " << secondClient.value_or("<error: " + secondError + ">")
                                 << "; store holds " << (stored.has_value() ? stored->clientId : std::string("<nothing>")));
  REQUIRE(firstClient.has_value());
  REQUIRE(secondClient.has_value());
  REQUIRE(stored.has_value());
  // Each caller uses the client the store holds for the issuer, and only one client was registered.
  CHECK(*firstClient == stored->clientId);
  CHECK(*secondClient == stored->clientId);
  CHECK(calls == 1);
}

// ---------------------------------------------------------------------------
// The test hooks of the token endpoint outlive static destruction: a strict
// pre-flight that runs while the process exits reads the host lookup hook. The
// child process installs a lookup after it registers its atexit handler, so the
// handler runs after every static object the hooks' first use creates is
// destroyed; the handler sends a token request through the pre-flight.
// ---------------------------------------------------------------------------

#if !defined(_WIN32)
namespace
{

constexpr std::string_view kExitLookupAnswered = "AUTH-EXIT-LOOKUP-CHILD: answered";

auto writeStderr(std::string_view text) -> void
{
  // The result is read only because glibc marks write() warn_unused_result; a failed write at process exit cannot be reported anywhere.
  if (::write(STDERR_FILENO, text.data(), text.size()) < 0)
  {
    return;
  }
}

/// atexit handler of the child: a token request whose strict pre-flight looks the host up
/// through the installed lookup.
auto requestTokenWhileExiting() -> void
{
  try
  {
    auth::OAuthTokenRequest request;
    request.authorizationServerMetadata.issuer = std::string(kIssuer);
    request.authorizationServerMetadata.tokenEndpoint = std::string(kIssuer) + "/token";
    request.grantType = std::string(auth::kGrantTypeClientCredentials);
    request.resource = std::string(kEndpoint);
    request.client.clientId = "gap-client";
    request.client.issuer = std::string(kIssuer);
    request.client.clientSecret = "gap-secret-7Fjfp0ZBr1KtDRbn";
    request.clock = fixedClock();
    const auth::OAuthTokenResult result = auth::requestToken(request, [](const auth::OAuthTokenHttpRequest &) -> auth::OAuthHttpResponse { return tokenEndpointResponse(); });
    if (!std::holds_alternative<auth::OAuthTokenSuccess>(result))
    {
      writeStderr("AUTH-EXIT-LOOKUP-CHILD: the token endpoint answered with an error\n");
      std::_Exit(4);
    }
    writeStderr(std::string(kExitLookupAnswered) + " with token '" + std::get<auth::OAuthTokenSuccess>(result).accessToken + "'\n");
    std::_Exit(0);
  }
  catch (const std::exception &error)
  {
    writeStderr(std::string("AUTH-EXIT-LOOKUP-CHILD: ") + error.what() + "\n");
    std::_Exit(3);
  }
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

// Child process of the exit pre-flight case; hidden, it runs only when that case selects it.
TEST_CASE("auth hooks: exit pre-flight child process", "[.][auth-exit-lookup-child]")
{
  // Before anything uses the token endpoint's test hooks: the handler then runs after every
  // static object their first use creates is destroyed.
  REQUIRE(std::atexit(&requestTokenWhileExiting) == 0);
  auth::detail::setTokenEndpointHostLookupHook(
    [addresses = std::vector<std::string> {"93.184.216.34"}, label = std::string("public address of the exit pre-flight")](const std::string &) -> std::vector<std::string>
    {
      static_cast<void>(label);
      return addresses;
    });
  // The case returns; Catch2's main returns and the process exits.
}
#endif

TEST_CASE("auth hooks: a token request whose pre-flight runs while the process exits uses the installed host lookup", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("POSIX only: the case runs this executable again as a child process");
#else
  const ChildOutcome child = runChild(currentExecutablePath(), "[auth-exit-lookup-child]", std::chrono::seconds {60});
  INFO("child output:\n" << child.output);
  REQUIRE(child.finished);
  INFO("child " << (WIFSIGNALED(child.status) ? "killed by signal " + std::to_string(WTERMSIG(child.status)) : "exited with " + std::to_string(WEXITSTATUS(child.status))));
  CHECK((WIFEXITED(child.status) && WEXITSTATUS(child.status) == 0));
  CHECK(child.output.find(kExitLookupAnswered) != std::string::npos);
#endif
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

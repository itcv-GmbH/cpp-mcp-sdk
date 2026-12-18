// Concurrency regressions of the JWKS cache and of the token verification that uses it: where
// key retrievals run, how long a lookup waits for one, what a lookup callback may do with the
// cache, and what a server request holds while the keys of its token are retrieved.
//
// A case tagged [cm-prefix] asserts behaviour the code does not have yet.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/transport/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"
#include "cm_runner_form.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
namespace mcp_http = mcp::transport::http;

using TaskExecutor = std::function<void(std::function<void()>)>;

/// Bound for an effect that must happen.
constexpr std::chrono::milliseconds kMustHappen {3000};
/// How long a callback the case holds waits before it gives up, so that a failing case never
/// leaves a thread blocked for good.
constexpr std::chrono::seconds kGateLimit {10};
/// Fetch timeout of the cases whose retrieval overruns it.
constexpr std::chrono::milliseconds kShortFetchTimeout {200};
constexpr std::uint16_t kStatusOk = 200;
/// Served before authorization.
constexpr std::string_view kMetadataPath = "/.well-known/oauth-protected-resource/mcp";

template<typename Result>
[[nodiscard]] auto isReady(const std::future<Result> &future, std::chrono::milliseconds limit) -> bool
{
  return future.wait_for(limit) == std::future_status::ready;
}

auto bearerRequest(const std::string &tokenText, std::int64_t id) -> mcp_http::ServerRequest
{
  mcp::jsonrpc::Request ping;
  ping.id = id;
  ping.method = "ping";

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {ping});
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + tokenText);
  return request;
}

auto deferrableRequest(const std::string &tokenText, std::int64_t id) -> std::shared_ptr<const mcp_http::ServerRequest>
{
  return std::make_shared<const mcp_http::ServerRequest>(bearerRequest(tokenText, id));
}

auto metadataRequest() -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kGet;
  request.path = std::string(kMetadataPath);
  return request;
}

auto authorizationOptions(std::shared_ptr<const mcp::auth::OAuthTokenVerifier> verifier) -> mcp::auth::OAuthServerAuthorizationOptions
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::move(verifier);
  authorization.protectedResourceMetadata.resource = std::string(kAudience);
  authorization.protectedResourceMetadata.authorizationServers = {std::string(kIssuer)};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read", "mcp:write"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};
  return authorization;
}

/// A Streamable HTTP server whose request handler answers every request with an empty result.
auto serverWith(mcp::auth::OAuthServerAuthorizationOptions authorization) -> std::shared_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = std::move(authorization);
  auto server = std::make_shared<mcp_http::StreamableHttpServer>(std::move(options));
  server->setRequestHandler(
    [](const mcp::jsonrpc::RequestContext & /*context*/, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      mcp_http::StreamableRequestResult result;
      result.response = response;
      return result;
    });
  return server;
}

/// Scope resolver whose first call requires "mcp:read" and every later call "mcp:read mcp:write".
/// The second pass of a deferred request then no longer matches the verification of its first
/// pass and verifies again.
auto changingScopeResolver() -> mcp::auth::OAuthRequiredScopeResolver
{
  const auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
  return [calls](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) -> mcp::auth::OAuthScopeSet
  { return calls->fetch_add(1U) == 0U ? scopes({"mcp:read"}) : scopes({"mcp:read", "mcp:write"}); };
}

auto cacheOptionsFor(const FakeJwksEndpoint &endpoint, const FakeClocks &clocks) -> jwt::JwksCacheOptions
{
  jwt::JwksCacheOptions options;
  options.jwksUri = std::string(kJwksUri);
  options.httpFetcher = endpoint.fetcher();
  options.dnsResolver = publicResolver();
  options.clock = clocks.steady();
  return options;
}

auto verifierFor(std::shared_ptr<const jwt::JwksCache> keys, const FakeClocks &clocks, jwt::SubjectAuthorizer subjectAuthorizer = {})
  -> std::shared_ptr<const jwt::AccessTokenVerifier>
{
  jwt::AccessTokenVerifierOptions options;
  options.issuer = std::string(kIssuer);
  options.clock = clocks.wall();
  options.keys = std::move(keys);
  options.subjectAuthorizer = std::move(subjectAuthorizer);
  return std::make_shared<const jwt::AccessTokenVerifier>(std::move(options));
}

auto verificationRequest(std::string tokenText) -> mcp::auth::OAuthTokenVerificationRequest
{
  mcp::auth::OAuthTokenVerificationRequest request;
  request.bearerToken = std::move(tokenText);
  request.expectedAudience = std::string(kAudience);
  return request;
}

/// A token for a key the default JWKS document does not contain.
auto unknownKeyToken() -> std::string
{
  return token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey());
}

auto contains(std::string_view text, std::string_view fragment) -> bool
{
  return text.find(fragment) != std::string_view::npos;
}

/// The text of a file below the repository root with comment markers dropped and whitespace
/// runs collapsed to one space, so that a sentence matches across line breaks.
auto normalizedSource(std::string_view relativePath) -> std::string
{
  std::ifstream input(std::string(MCP_TEST_SOURCE_ROOT) + "/" + std::string(relativePath), std::ios::binary);
  REQUIRE(input.good());
  const std::string text {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};

  std::string normalized;
  normalized.reserve(text.size());
  bool pendingSpace = false;
  for (std::size_t index = 0; index < text.size(); ++index)
  {
    const char character = text[index];
    if (character == '/' && index + 1U < text.size() && text[index + 1U] == '/')
    {
      while (index + 1U < text.size() && text[index + 1U] == '/')
      {
        ++index;
      }
      pendingSpace = true;
      continue;
    }

    if (character == ' ' || character == '\t' || character == '\r' || character == '\n')
    {
      pendingSpace = true;
      continue;
    }

    if (pendingSpace && !normalized.empty())
    {
      normalized.push_back(' ');
    }
    pendingSpace = false;
    normalized.push_back(character);
  }

  return normalized;
}

/// Stands in for the HTTP runtime behind handleRequestDeferrable(): keeps the continuations
/// handed to the resume function. Copies share them.
class ResumeLog
{
public:
  [[nodiscard]] auto function() const -> mcp_http::HttpResumeFunction
  {
    const std::shared_ptr<State> state = state_;
    return [state](mcp_http::HttpResponseContinuation continuation) -> void
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->continuations.push_back(std::move(continuation));
      }
      state->arrived.notify_all();
    };
  }

  /// Waits (at most five seconds) until `count` requests were resumed.
  [[nodiscard]] auto await(std::size_t count) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->arrived.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return state_->continuations.size() >= count; });
  }

  /// Runs the continuation of the `index`-th resume, as an I/O worker of the connection would.
  [[nodiscard]] auto run(std::size_t index) const -> mcp_http::ServerResponse
  {
    mcp_http::HttpResponseContinuation continuation;
    {
      const std::scoped_lock lock(state_->mutex);
      continuation = state_->continuations.at(index);
    }

    return continuation();
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable arrived;
    std::vector<mcp_http::HttpResponseContinuation> continuations;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// Counts the calls of a callback and lets the case wait for them.
class CallCounter
{
public:
  auto arrive() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      ++count_;
    }
    changed_.notify_all();
  }

  [[nodiscard]] auto awaitAtLeast(std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, kMustHappen, [this, count]() -> bool { return count_ >= count; });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t count_ = 0;
};

/// A callback that blocks until the case opens the gate: a slow callback whose window the case
/// controls. It gives up after kGateLimit.
class Gate
{
public:
  auto enterAndWait() -> void
  {
    std::unique_lock<std::mutex> lock(mutex_);
    entered_ = true;
    changed_.notify_all();
    static_cast<void>(changed_.wait_for(lock, kGateLimit, [this]() -> bool { return open_; }));
  }

  [[nodiscard]] auto awaitEntered() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, kMustHappen, [this]() -> bool { return entered_; });
  }

  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    changed_.notify_all();
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool entered_ = false;
  bool open_ = false;
};

/// The answer of one resolveAsync() lookup that had to wait, and the release of its callback.
struct AwaitedLookup
{
  std::promise<jwt::KeyResolution> answer;
  std::promise<void> released;
};

/// Owned by a lookup callback, as an HTTP completion owns its request and its I/O context:
/// reports when the cache lets go of the callback.
class ReleaseSignal
{
public:
  explicit ReleaseSignal(std::shared_ptr<AwaitedLookup> lookup)
    : lookup_(std::move(lookup))
  {
  }

  ReleaseSignal(const ReleaseSignal &) = delete;
  ReleaseSignal(ReleaseSignal &&) = delete;
  auto operator=(const ReleaseSignal &) -> ReleaseSignal & = delete;
  auto operator=(ReleaseSignal &&) -> ReleaseSignal & = delete;

  ~ReleaseSignal()
  {
    try
    {
      lookup_->released.set_value();
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - one signal per lookup; nothing else can set it
    {
    }
  }

private:
  std::shared_ptr<AwaitedLookup> lookup_;
};

/// onWait for resolveAsync(): the callback it returns records the answer and owns a ReleaseSignal.
auto awaitingCallback(const std::shared_ptr<AwaitedLookup> &lookup) -> std::function<jwt::KeyResolutionCallback()>
{
  return [lookup]() -> jwt::KeyResolutionCallback
  {
    const auto signal = std::make_shared<ReleaseSignal>(lookup);
    return [lookup, signal](jwt::KeyResolution resolution) -> void { lookup->answer.set_value(std::move(resolution)); };
  };
}

/// Refresh executor that keeps every task without running it, as a stopped thread pool keeps
/// its queued handlers until it is destroyed. drop() destroys them.
class ParkedTasks
{
public:
  [[nodiscard]] auto executor() const -> TaskExecutor
  {
    const std::shared_ptr<State> state = state_;
    return [state](std::function<void()> task) -> void
    {
      const std::scoped_lock lock(state->mutex);
      state->tasks.push_back(std::move(task));
    };
  }

  [[nodiscard]] auto count() const -> std::size_t
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->tasks.size();
  }

  auto drop() const -> void
  {
    std::vector<std::function<void()>> tasks;
    {
      const std::scoped_lock lock(state_->mutex);
      tasks.swap(state_->tasks);
    }
    // Destroyed here, outside the lock.
  }

private:
  struct State
  {
    std::mutex mutex;
    std::vector<std::function<void()>> tasks;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// One worker thread that runs tasks in the order they were handed over, like a pool of one.
/// runQueuedHere() runs the tasks still queued on the calling thread. The destructor lets the
/// worker run what is queued, then joins it.
class SerialExecutor
{
public:
  SerialExecutor()
    : worker_([state = state_]() -> void { state->run(); })
  {
  }

  SerialExecutor(const SerialExecutor &) = delete;
  SerialExecutor(SerialExecutor &&) = delete;
  auto operator=(const SerialExecutor &) -> SerialExecutor & = delete;
  auto operator=(SerialExecutor &&) -> SerialExecutor & = delete;

  ~SerialExecutor()
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->stopping = true;
    }
    state_->changed.notify_all();
    worker_.join();
  }

  [[nodiscard]] auto function() const -> TaskExecutor
  {
    const std::shared_ptr<State> state = state_;
    return [state](std::function<void()> task) -> void
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->tasks.push_back(std::move(task));
      }
      state->changed.notify_all();
    };
  }

  auto runQueuedHere() const -> void
  {
    std::deque<std::function<void()>> tasks;
    {
      const std::scoped_lock lock(state_->mutex);
      tasks.swap(state_->tasks);
    }

    for (std::function<void()> &task : tasks)
    {
      task();
    }
  }

private:
  struct State
  {
    auto run() -> void
    {
      while (true)
      {
        std::function<void()> task;
        {
          std::unique_lock<std::mutex> lock(mutex);
          changed.wait(lock, [this]() -> bool { return stopping || !tasks.empty(); });
          if (tasks.empty())
          {
            return;
          }

          task = std::move(tasks.front());
          tasks.pop_front();
        }

        task();
      }
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::function<void()>> tasks;
    bool stopping = false;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
  std::thread worker_;
};

/// Holds the verifier for a verification callback, which may own the state it uses, and reports
/// when releasing it returned.
class VerifierOwner
{
public:
  VerifierOwner(std::shared_ptr<const jwt::AccessTokenVerifier> verifier, std::shared_ptr<std::promise<void>> released)
    : verifier_(std::move(verifier))
    , released_(std::move(released))
  {
  }

  VerifierOwner(const VerifierOwner &) = delete;
  VerifierOwner(VerifierOwner &&) = delete;
  auto operator=(const VerifierOwner &) -> VerifierOwner & = delete;
  auto operator=(VerifierOwner &&) -> VerifierOwner & = delete;

  ~VerifierOwner()
  {
    verifier_.reset();
    try
    {
      released_->set_value();
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - one owner per promise; nothing else can set it
    {
    }
  }

  [[nodiscard]] auto verifier() const -> const jwt::AccessTokenVerifier & { return *verifier_; }

private:
  std::shared_ptr<const jwt::AccessTokenVerifier> verifier_;
  std::shared_ptr<std::promise<void>> released_;
};

/// One HTTP exchange with a server on the loopback interface; status 0 when it failed.
auto httpExchange(std::uint16_t port, boost::beast::http::verb verb, const std::string &target, const std::optional<std::string> &bearer, const std::string &body) -> unsigned
{
  namespace asio = boost::asio;
  namespace beast = boost::beast;
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(std::chrono::seconds(20));
    stream.connect({asio::ip::address_v4::loopback(), port});

    beast::http::request<beast::http::string_body> request {verb, target, 11};
    request.set(beast::http::field::host, "127.0.0.1");
    if (bearer.has_value())
    {
      request.set(beast::http::field::authorization, "Bearer " + *bearer);
    }
    if (!body.empty())
    {
      request.set(beast::http::field::content_type, "application/json");
      request.body() = body;
    }
    request.prepare_payload();
    beast::http::write(stream, request);

    beast::flat_buffer buffer;
    beast::http::response<beast::http::string_body> response;
    beast::http::read(stream, buffer, response);
    return response.result_int();
  }
  catch (const std::exception &)
  {
    return 0U;
  }
}

}  // namespace

// A synchronous handleRequest whose token needs a key retrieval waits for it on its own thread;
// the server's other requests do not wait with it.
TEST_CASE("auth jwks: another request is answered while handleRequest retrieves the keys for its token", "[concurrency][gap][GAP-P-901]")
{
  VerifierFixture fixture;
  fixture.build();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(authorizationOptions(fixture.verifier));
  const std::string tokenText = rsaToken();

  std::future<std::uint16_t> verifying;
  std::future<std::uint16_t> other;
  const EndpointRelease release(fixture.endpoint);
  fixture.endpoint.hold();
  verifying = std::async(std::launch::async, [server, tokenText]() -> std::uint16_t { return server->handleRequest(bearerRequest(tokenText, 1)).statusCode; });
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  other = std::async(std::launch::async, [server]() -> std::uint16_t { return server->handleRequest(metadataRequest()).statusCode; });
  const bool answeredDuringRetrieval = isReady(other, kMustHappen);
  fixture.endpoint.release();

  REQUIRE(isReady(verifying, kMustHappen));
  REQUIRE(verifying.get() == kStatusOk);
  REQUIRE(isReady(other, kMustHappen));
  REQUIRE(other.get() == kStatusOk);
  REQUIRE(answeredDuringRetrieval);
}

// A deferred request has started a retrieval; a synchronous request for the same key waits for
// that retrieval instead of starting one of its own. The server's other requests do not wait with
// it. The scope resolver tells the case when the synchronous request is being authorized.
TEST_CASE("auth jwks: another request is answered while handleRequest waits for a key retrieval in flight", "[concurrency][gap][GAP-P-902]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(60);
  fixture.build();
  const auto resolverCalls = std::make_shared<CallCounter>();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.requiredScopesResolver = [resolverCalls](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) -> mcp::auth::OAuthScopeSet
  {
    resolverCalls->arrive();
    return scopes({"mcp:read"});
  };
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));
  const ResumeLog resumes;
  const std::string tokenText = rsaToken();

  std::future<std::uint16_t> waiting;
  std::future<std::uint16_t> other;
  const EndpointRelease release(fixture.endpoint);
  fixture.endpoint.hold();
  REQUIRE_FALSE(server->handleRequestDeferrable(deferrableRequest(tokenText, 1), resumes.function()).has_value());
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  waiting = std::async(std::launch::async, [server, tokenText]() -> std::uint16_t { return server->handleRequest(bearerRequest(tokenText, 2)).statusCode; });
  REQUIRE(resolverCalls->awaitAtLeast(2U));

  other = std::async(std::launch::async, [server]() -> std::uint16_t { return server->handleRequest(metadataRequest()).statusCode; });
  const bool answeredDuringWait = isReady(other, kMustHappen);
  fixture.endpoint.release();

  REQUIRE(isReady(waiting, kMustHappen));
  REQUIRE(waiting.get() == kStatusOk);
  REQUIRE(isReady(other, kMustHappen));
  REQUIRE(other.get() == kStatusOk);
  REQUIRE(resumes.await(1U));
  // The synchronous request used the retrieval in flight; it did not start one of its own.
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  REQUIRE(answeredDuringWait);
}

// A refresh executor that runs its task inline runs the retrieval on the thread that asked for
// it. The server's other requests do not wait for that retrieval.
TEST_CASE("auth jwks: another request is answered while a deferred request's key retrieval runs on an inline refresh executor", "[concurrency][gap][GAP-P-903]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = [](const std::function<void()> &task) -> void { task(); };
  fixture.build();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(authorizationOptions(fixture.verifier));
  const ResumeLog resumes;
  const std::shared_ptr<const mcp_http::ServerRequest> request = deferrableRequest(rsaToken(), 1);
  const mcp_http::HttpResumeFunction resume = resumes.function();

  std::future<bool> deferring;
  std::future<std::uint16_t> other;
  const EndpointRelease release(fixture.endpoint);
  fixture.endpoint.hold();
  deferring = std::async(std::launch::async, [server, request, resume]() -> bool { return !server->handleRequestDeferrable(request, resume).has_value(); });
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  other = std::async(std::launch::async, [server]() -> std::uint16_t { return server->handleRequest(metadataRequest()).statusCode; });
  const bool answeredDuringRetrieval = isReady(other, kMustHappen);
  fixture.endpoint.release();

  REQUIRE(isReady(deferring, kMustHappen));
  REQUIRE(deferring.get());
  REQUIRE(resumes.await(1U));
  REQUIRE(resumes.run(0U).statusCode == kStatusOk);
  REQUIRE(isReady(other, kMustHappen));
  REQUIRE(other.get() == kStatusOk);
  REQUIRE(answeredDuringRetrieval);
}

// A second pass whose verification no longer matches its request (the scope resolver changed in
// between) verifies the token again. Without a channel to defer again it waits for the
// retrieval; the server's other requests do not wait with it.
TEST_CASE("auth jwks: another request is answered while a second pass that verifies again retrieves the keys", "[concurrency][gap][GAP-P-904]")
{
  VerifierFixture fixture;
  fixture.build();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.requiredScopesResolver = changingScopeResolver();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));
  const ResumeLog resumes;

  // First pass: the keys are retrieved and the request is handed back.
  REQUIRE_FALSE(server->handleRequestDeferrable(deferrableRequest(rsaToken(), 1), resumes.function()).has_value());
  REQUIRE(resumes.await(1U));

  // The key set passes its refresh interval, so verifying again needs a retrieval.
  fixture.clocks.advance(jwt::kDefaultJwksRefreshInterval + std::chrono::seconds(1));
  std::future<std::uint16_t> secondPass;
  std::future<std::uint16_t> other;
  const EndpointRelease release(fixture.endpoint);
  fixture.endpoint.hold();
  secondPass = std::async(std::launch::async, [resumes]() -> std::uint16_t { return resumes.run(0U).statusCode; });
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  other = std::async(std::launch::async, [server]() -> std::uint16_t { return server->handleRequest(metadataRequest()).statusCode; });
  const bool answeredDuringRetrieval = isReady(other, kMustHappen);
  fixture.endpoint.release();

  REQUIRE(isReady(secondPass, kMustHappen));
  REQUIRE(secondPass.get() == kStatusOk);
  REQUIRE(isReady(other, kMustHappen));
  REQUIRE(other.get() == kStatusOk);
  REQUIRE(answeredDuringRetrieval);
}

// A retrieval gets fetchTimeout, also when its fetcher ignores the deadline it is given: the
// lookups waiting for it are answered at the deadline and the cache lets go of their callbacks,
// which for the HTTP server hold the request.
TEST_CASE("auth jwks: a lookup waiting for a retrieval that overruns fetchTimeout is answered and lets go of its callback", "[concurrency][gap][GAP-P-905]")
{
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
  options.fetchTimeout = kShortFetchTimeout;
  const auto cache = std::make_shared<const jwt::JwksCache>(options);
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();
  std::future<void> released = lookup->released.get_future();
  // Lets the stalled fetch return before the case ends.
  const EndpointRelease release(endpoint);
  endpoint.hold();

  REQUIRE_FALSE(cache->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, awaitingCallback(lookup)).has_value());
  REQUIRE(endpoint.awaitFetches(1U));

  const bool answeredByDeadline = isReady(answer, kShortFetchTimeout + kMustHappen);
  const bool releasedByDeadline = answeredByDeadline && isReady(released, kMustHappen);
  endpoint.release();

  REQUIRE(isReady(answer, kMustHappen));
  const jwt::KeyResolution resolution = answer.get();
  REQUIRE(answeredByDeadline);
  REQUIRE(resolution.status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(releasedByDeadline);
}

// A refresh executor that keeps the retrieval's task unrun (as a stopped pool keeps its queued
// handlers) does not keep the lookups waiting for it past fetchTimeout.
TEST_CASE("auth jwks: a lookup waiting for a retrieval its refresh executor keeps unrun is answered by fetchTimeout", "[concurrency][gap][GAP-P-906]")
{
  const ParkedTasks parked;
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
  options.fetchTimeout = kShortFetchTimeout;
  options.refreshExecutor = parked.executor();
  const auto cache = std::make_shared<const jwt::JwksCache>(options);
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();

  REQUIRE_FALSE(cache->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, awaitingCallback(lookup)).has_value());
  REQUIRE(parked.count() == 1U);

  const bool answeredByDeadline = isReady(answer, kShortFetchTimeout + kMustHappen);
  // Destroying the task ends the retrieval as failed.
  parked.drop();

  REQUIRE(isReady(answer, kMustHappen));
  const jwt::KeyResolution resolution = answer.get();
  REQUIRE(answeredByDeadline);
  REQUIRE(resolution.status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(endpoint.fetchCount() == 0U);
}

// On a manual runtime that nobody drives, the retrieval's task stays queued and its deadline armed.
// Neither may keep the runtime alive: once the cache and the runtime are let go, the runtime is
// destroyed with them, and the lookup still waiting is answered and its callback released.
TEST_CASE("auth jwks: a lookup waiting on a manual runtime nobody drives is answered and released once every handle is dropped", "[concurrency][gap]")
{
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();
  std::future<void> released = lookup->released.get_future();
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  {
    const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::manual();
    runtimeAlive = runtime;
    jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
    options.runtime = runtime;
    const auto cache = std::make_shared<const jwt::JwksCache>(options);
    REQUIRE_FALSE(cache->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, awaitingCallback(lookup)).has_value());
  }

  REQUIRE(runtimeAlive.expired());
  REQUIRE(isReady(released, std::chrono::milliseconds(0)));
  REQUIRE(isReady(answer, std::chrono::milliseconds(0)));
  REQUIRE(answer.get().status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(endpoint.fetchCount() == 0U);
}

// The destructor may run while a lookup on another thread is still handing its retrieval to the
// refresh executor: the lookup holds what it uses, so the executor is not destroyed while it runs.
// The executor keeps the lookup inside it until the cache is destroyed, then drops the task, which
// ends the retrieval as failed.
TEST_CASE("auth jwks: a lookup still handing its retrieval to the refresh executor when the cache is destroyed keeps that executor until it returns", "[concurrency][gap]")
{
  struct ExecutorProbe
  {
    std::atomic<bool> running {false};
    std::atomic<bool> destroyed {false};
    std::atomic<bool> destroyedWhileRunning {false};
  };

  /// Owned by the executor only: reports when the executor is destroyed.
  class ExecutorLifetime
  {
  public:
    explicit ExecutorLifetime(std::shared_ptr<ExecutorProbe> probe)
      : probe_(std::move(probe))
    {
    }

    ExecutorLifetime(const ExecutorLifetime &) = delete;
    ExecutorLifetime(ExecutorLifetime &&) = delete;
    auto operator=(const ExecutorLifetime &) -> ExecutorLifetime & = delete;
    auto operator=(ExecutorLifetime &&) -> ExecutorLifetime & = delete;

    ~ExecutorLifetime()
    {
      probe_->destroyedWhileRunning = probe_->running.load();
      probe_->destroyed = true;
    }

  private:
    std::shared_ptr<ExecutorProbe> probe_;
  };

  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  const auto probe = std::make_shared<ExecutorProbe>();
  const auto handOver = std::make_shared<Gate>();
  jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
  options.refreshExecutor = [lifetime = std::make_shared<ExecutorLifetime>(probe), probe, handOver](std::function<void()> task) -> void
  {
    // Nothing of the executor is used past the gate: locals only.
    const std::shared_ptr<ExecutorProbe> watched = probe;
    const std::shared_ptr<Gate> gate = handOver;
    watched->running = true;
    gate->enterAndWait();
    task = nullptr;
    watched->running = false;
  };
  auto cache = std::make_unique<const jwt::JwksCache>(options);
  options.refreshExecutor = nullptr;
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();

  std::future<bool> lookedUp =
    std::async(std::launch::async,
               [keys = cache.get(), lookup]() -> bool { return keys->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, awaitingCallback(lookup)).has_value(); });
  REQUIRE(handOver->awaitEntered());
  cache.reset();
  const bool destroyedWithCache = probe->destroyed.load();
  handOver->open();

  REQUIRE(isReady(lookedUp, kMustHappen));
  REQUIRE_FALSE(lookedUp.get());
  REQUIRE_FALSE(destroyedWithCache);
  REQUIRE_FALSE(probe->destroyedWhileRunning.load());
  REQUIRE(probe->destroyed.load());
  REQUIRE(isReady(answer, kMustHappen));
  REQUIRE(answer.get().status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(endpoint.fetchCount() == 0U);
}

// A lookup callback may own the last verifier, and through it the cache. Releasing it there, while
// a lookup on another thread has started the next retrieval, returns promptly; the next lookup is
// still answered exactly once. The first callback is held open until the next retrieval has
// started: a slow callback whose window the case controls.
TEST_CASE("auth jwks: releasing the last verifier owner in a lookup callback while the next retrieval starts returns", "[concurrency][gap][GAP-P-908]")
{
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  jwt::JwksCacheOptions cacheOptions = cacheOptionsFor(endpoint, clocks);
  // The next retrieval may start as soon as the previous one has ended.
  cacheOptions.minimumFetchInterval = std::chrono::seconds(0);
  const auto releasedPromise = std::make_shared<std::promise<void>>();
  std::future<void> released = releasedPromise->get_future();
  auto owner = std::make_shared<VerifierOwner>(verifierFor(std::make_shared<const jwt::JwksCache>(cacheOptions), clocks), releasedPromise);
  const auto firstCallback = std::make_shared<Gate>();
  const auto secondCalls = std::make_shared<std::atomic<int>>(0);
  const auto secondPromise = std::make_shared<std::promise<void>>();
  std::future<void> secondAnswered = secondPromise->get_future();

  // The first retrieval's callback owns the verifier.
  const std::optional<mcp::auth::OAuthTokenVerificationResult> first = owner->verifier().verifyTokenAsync(
    verificationRequest(rsaToken()), [owner, firstCallback](const std::optional<mcp::auth::OAuthTokenVerificationResult> & /*result*/) -> void { firstCallback->enterAndWait(); });
  REQUIRE_FALSE(first.has_value());
  REQUIRE(firstCallback->awaitEntered());

  // A token for a key the set lacks starts the next retrieval.
  const std::optional<mcp::auth::OAuthTokenVerificationResult> second =
    owner->verifier().verifyTokenAsync(verificationRequest(unknownKeyToken()),
                                       [secondCalls, secondPromise](const std::optional<mcp::auth::OAuthTokenVerificationResult> & /*result*/) -> void
                                       {
                                         if (secondCalls->fetch_add(1) == 0)
                                         {
                                           secondPromise->set_value();
                                         }
                                       });
  REQUIRE_FALSE(second.has_value());

  // The first callback now owns the last verifier, and through it the cache.
  owner.reset();
  firstCallback->open();

  REQUIRE(isReady(released, kMustHappen));
  REQUIRE(isReady(secondAnswered, kMustHappen));
  REQUIRE(secondCalls->load() == 1);
}

// A lookup made on the refresh executor's only thread hands its retrieval to that executor,
// behind itself. With a fetchTimeout too large for the clock no deadline ends that wait, so the
// lookup must answer without waiting for a retrieval that cannot start before it returns.
TEST_CASE("auth jwks: a lookup on the refresh executor's thread with an unbounded fetchTimeout gets its key", "[concurrency][gap][cm-prefix][GAP-P-910]")
{
  const SerialExecutor executor;
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
  options.refreshExecutor = executor.function();
  options.fetchTimeout = std::chrono::milliseconds::max();
  const auto cache = std::make_shared<const jwt::JwksCache>(options);
  const auto result = std::make_shared<std::promise<jwt::KeyResolution>>();
  std::future<jwt::KeyResolution> answer = result->get_future();

  executor.function()([cache, result]() -> void { result->set_value(cache->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U)); });
  const bool answeredInTime = isReady(answer, kMustHappen);
  if (!answeredInTime)
  {
    // The executor's only thread waits for the retrieval queued behind it: run that one here.
    executor.runQueuedHere();
  }

  REQUIRE(isReady(answer, kMustHappen));
  REQUIRE(answeredInTime);
}

// The cache header says where key retrievals run. If it ties a server's retrievals to the token
// verification executor, it also has to name the synchronous handleRequest, which has none.
TEST_CASE("auth jwks: jwks_cache.hpp does not tie a server's key retrievals to its token verification executor without naming the synchronous handleRequest",
          "[concurrency][gap][GAP-N-902]")
{
  VerifierFixture fixture;
  fixture.build();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(authorizationOptions(fixture.verifier));

  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 1)).statusCode == kStatusOk);
  const std::vector<std::thread::id> fetchThreads = fixture.endpoint.threads();
  INFO("retrievals: " << fetchThreads.size()
                      << "; the first ran on the thread that called handleRequest: " << (!fetchThreads.empty() && fetchThreads.front() == std::this_thread::get_id()));

  const std::string cacheHeader = normalizedSource("include/mcp/auth/jwt/jwks_cache.hpp");
  REQUIRE(contains(cacheHeader, "class MCP_SDK_EXPORT JwksCache"));
  const bool tiesServerRetrievalsToExecutor = contains(cacheHeader, "with an HTTP server this is the token verification executor");
  const bool namesHandleRequest = contains(cacheHeader, "handleRequest");
  INFO("ties a server's retrievals to the token verification executor: " << tiesServerRetrievalsToExecutor << "; names handleRequest: " << namesHandleRequest);
  REQUIRE((!tiesServerRetrievalsToExecutor || namesHandleRequest));
}

namespace
{

/// What a client saw of one HTTP exchange; status 0 when it failed.
struct HttpAnswer
{
  unsigned status = 0U;
  std::string body;
};

/// One POST to /mcp with a bearer token to a server on the loopback interface.
auto bearerPost(std::uint16_t port, const std::string &bearer, const std::string &body) -> HttpAnswer
{
  namespace asio = boost::asio;
  namespace beast = boost::beast;
  HttpAnswer answer;
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(std::chrono::seconds(20));
    stream.connect({asio::ip::address_v4::loopback(), port});

    beast::http::request<beast::http::string_body> request {beast::http::verb::post, "/mcp", 11};
    request.set(beast::http::field::host, "127.0.0.1");
    request.set(beast::http::field::authorization, "Bearer " + bearer);
    request.set(beast::http::field::content_type, "application/json");
    request.body() = body;
    request.prepare_payload();
    beast::http::write(stream, request);

    beast::flat_buffer buffer;
    beast::http::response<beast::http::string_body> response;
    beast::http::read(stream, buffer, response);
    answer.status = response.result_int();
    answer.body = response.body();
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - status 0 reports the failed exchange
  {
  }

  return answer;
}

enum class SecondPassHop : std::uint8_t
{
  /// The second pass runs on the I/O worker of the request's connection.
  kNone,
  /// The runner's hop: the second pass runs on the handler executor, and its result reaches the
  /// connection only after the answer of the pass that runs with the repeated verification.
  kRunnersWithLateResult,
};

/// GAP-N-903: a second pass whose repeated verification needs a stalled key retrieval.
auto reverifyingSecondPass(SecondPassHop hop) -> void
{
  VerifierFixture fixture;
  fixture.build();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  // The first call is the first pass. The second, made by the second pass, requires "mcp:write"
  // as well; at that moment the key set passes its refresh interval while the endpoint stalls,
  // so verifying again needs a retrieval that does not end until the case releases it.
  const auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
  authorization.requiredScopesResolver =
    [calls, endpoint = fixture.endpoint, clocks = fixture.clocks](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) mutable -> mcp::auth::OAuthScopeSet
  {
    const std::size_t call = calls->fetch_add(1U);
    if (call == 0U)
    {
      return scopes({"mcp:read"});
    }

    if (call == 1U)
    {
      endpoint.hold();
      clocks.advance(jwt::kDefaultJwksRefreshInterval + std::chrono::seconds(1));
    }

    return scopes({"mcp:read", "mcp:write"});
  };
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));

  std::future<HttpAnswer> posted;
  std::future<unsigned> other;
  mcp::runtime::RuntimeOptions oneIoWorker;
  oneIoWorker.ioThreads = 1U;
  mcp_http::HttpServerOptions runtimeOptions;
  runtimeOptions.endpoint.bindAddress = "127.0.0.1";
  runtimeOptions.endpoint.bindLocalhostOnly = true;
  runtimeOptions.endpoint.port = 0;
  runtimeOptions.runtime = mcp::runtime::Runtime::create(oneIoWorker);
  mcp_http::HttpServerRuntime runtime(runtimeOptions);
  const cm_support::LateFirstPassResult order(kGateLimit);
  if (hop == SecondPassHop::kNone)
  {
    runtime.setFrameHoldingDeferrableRequestHandler(
      [server](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
      { return server->handleRequestDeferrable(request, resume); });
  }
  else
  {
    order.install(runtime, server);
  }
  runtime.start();
  const std::uint16_t port = runtime.localPort();
  // Lets a stalled fetch return before the runtime is stopped.
  const EndpointRelease release(fixture.endpoint);

  const std::string tokenText = rsaToken();
  const std::string body = bearerRequest(tokenText, 1).body;
  posted = std::async(std::launch::async, [port, tokenText, body]() -> HttpAnswer { return bearerPost(port, tokenText, body); });
  // The first retrieval served the first pass; the second is the second pass's, and it stalls.
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  other = std::async(std::launch::async, [port]() -> unsigned { return httpExchange(port, boost::beast::http::verb::get, std::string(kMetadataPath), std::nullopt, ""); });
  const bool workerFreeDuringRetrieval = isReady(other, kMustHappen);
  fixture.endpoint.release();

  REQUIRE(isReady(posted, kMustHappen));
  const HttpAnswer answer = posted.get();
  REQUIRE(answer.status == kStatusOk);
  REQUIRE(contains(answer.body, "\"jsonrpc\""));
  REQUIRE(contains(answer.body, "\"result\""));
  REQUIRE(isReady(other, kMustHappen));
  REQUIRE(other.get() == kStatusOk);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
  REQUIRE(workerFreeDuringRetrieval);
  if (hop == SecondPassHop::kRunnersWithLateResult)
  {
    REQUIRE(order.firstPostedLast());
  }
  runtime.stop();
}

}  // namespace

// A second pass whose verification no longer matches its request (the required scopes changed in
// between) verifies the token again. On the runner's request path, which can defer the request
// again, a re-verification that needs a key retrieval leaves the I/O worker that runs the second
// pass free: the server has a single I/O worker, and it answers another request while the
// retrieval stalls. The request is answered with the JSON-RPC result of the pass that runs with
// the repeated verification, also when the result of the pass that deferred it reaches the
// connection after that answer.
TEST_CASE("auth jwks: a second pass that verifies again does not hold the I/O worker that runs it while the keys are retrieved", "[concurrency][gap][GAP-N-903]")
{
  SECTION("without a second-pass hop")
  {
    reverifyingSecondPass(SecondPassHop::kNone);
  }

  SECTION("with the runner's second-pass hop")
  {
    reverifyingSecondPass(SecondPassHop::kRunnersWithLateResult);
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

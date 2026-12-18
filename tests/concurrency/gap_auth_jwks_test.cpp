// Regressions for the JWKS cache and token verification rows the T0 audits added
// to the gap inventory (.mydocs/plans/plan-concurrency-model.md, Appendix A,
// rows G-47 to G-51 and G-56; registry tests/extensions/registry/gap_auth_jwks.json).
// The interleavings are those of
// .docs/requirements/concurrency-audit-2026-12-06/auth-helpers.md, section 6.
//
// Every case asserts the behaviour the plan wants after its fix. A case tagged
// [cm-prefix] does not pass on the code it was written against.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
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

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"
#include "cm_support.hpp"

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
/// Served before authorization, but under the transport mutex (src/transport/http/server.cpp:386-391).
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
/// pass and verifies again (src/transport/http/streamable_http_server_authorization.cpp:575, :590-596).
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

/// Runs an action when the scope ends, also when a failed REQUIRE unwinds it: it releases what a
/// thread of the case is blocked on before anything that thread uses is destroyed.
class ScopeExit
{
public:
  explicit ScopeExit(std::function<void()> action)
    : action_(std::move(action))
  {
  }

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit(ScopeExit &&) = delete;
  auto operator=(const ScopeExit &) -> ScopeExit & = delete;
  auto operator=(ScopeExit &&) -> ScopeExit & = delete;
  ~ScopeExit() { action_(); }

private:
  std::function<void()> action_;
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

/// JWKS fetcher whose first GET hangs until release(), ignoring DiscoveryHttpRequest::timeout,
/// while every later GET answers at once with the default key set.
class FirstFetchStalls
{
public:
  [[nodiscard]] auto fetcher() const -> mcp::auth::DiscoveryHttpFetcher
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::auth::DiscoveryHttpRequest & /*request*/) -> mcp::auth::DiscoveryHttpResponse
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      const std::size_t call = ++state->fetches;
      state->changed.notify_all();
      if (call == 1U)
      {
        state->changed.wait(lock, [&state]() -> bool { return state->released; });
      }

      mcp::auth::DiscoveryHttpResponse response;
      response.statusCode = kStatusOk;
      response.body = state->document;
      return response;
    };
  }

  auto release() const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

  [[nodiscard]] auto awaitFetches(std::size_t count) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kMustHappen, [this, count]() -> bool { return state_->fetches >= count; });
  }

  [[nodiscard]] auto fetchCount() const -> std::size_t
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->fetches;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable changed;
    std::string document = defaultJwks();
    std::size_t fetches = 0;
    bool released = false;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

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

/// Where a pool was destroyed. The deleter never destroys the pool on its own worker: that would
/// join the running thread from itself and free the pool under it, so it hands the pool to a
/// helper thread and records the event instead.
struct PoolDestruction
{
  std::mutex mutex;
  std::condition_variable changed;
  std::thread::id workerId;
  bool destroyed = false;
  bool onOwnWorker = false;
  std::thread helper;
};

auto makeObservedPool(const std::shared_ptr<PoolDestruction> &destruction) -> std::shared_ptr<boost::asio::thread_pool>
{
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
  return std::shared_ptr<boost::asio::thread_pool>(new boost::asio::thread_pool(1),
                                                   [destruction](boost::asio::thread_pool *pool) -> void
                                                   {
                                                     std::unique_lock<std::mutex> lock(destruction->mutex);
                                                     const bool onOwnWorker = std::this_thread::get_id() == destruction->workerId;
                                                     if (onOwnWorker)
                                                     {
                                                       // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                                                       destruction->helper = std::thread([pool]() -> void { delete pool; });
                                                     }
                                                     destruction->destroyed = true;
                                                     destruction->onOwnWorker = onOwnWorker;
                                                     lock.unlock();
                                                     destruction->changed.notify_all();
                                                     if (!onOwnWorker)
                                                     {
                                                       // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                                                       delete pool;
                                                     }
                                                   });
}

/// An executor function that posts to `pool` and shares its ownership, as a consumer passes a
/// pool's post to both executor options.
auto postingTo(std::shared_ptr<boost::asio::thread_pool> pool) -> TaskExecutor
{
  return [pool = std::move(pool)](std::function<void()> task) -> void { boost::asio::post(*pool, std::move(task)); };
}

/// Holds the verifier for a verification callback, which owns the state it uses
/// (include/mcp/auth/jwt/access_token_verifier.hpp:37-40), and reports when releasing it returned.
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

}  // namespace

// G-47: StreamableHttpServer::handleRequest verifies through verifyBlocking with the transport
// mutex held (src/transport/http/server.cpp:386, :504-508; streamable_http_server_authorization.cpp
// :590-596, :474-478). Without a refresh executor JwksCache::resolve runs the JWKS GET inline
// (src/auth/jwt_jwks_cache.cpp:541-545), so every other request of the server waits for it.
TEST_CASE("auth jwks: another request is answered while handleRequest retrieves the keys for its token", "[concurrency][gap][cm-prefix][GAP-P-901]")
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

// G-47, the wait: a deferred request has started a retrieval on the cache's own thread, so the
// synchronous request waits for it, up to fetchTimeout (src/auth/jwt_jwks_cache.cpp:517-526),
// with the transport mutex held. The scope resolver runs under that mutex
// (streamable_http_server_authorization.cpp:449), which tells the case when the synchronous
// request holds it.
TEST_CASE("auth jwks: another request is answered while handleRequest waits for a key retrieval in flight", "[concurrency][gap][cm-prefix][GAP-P-902]")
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
  // From its scope resolution to the end of its verification the synchronous request holds the
  // transport mutex.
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

// G-47 with a refresh executor that runs the task inline, which the cache supports
// (src/auth/jwt_jwks_cache.cpp:468-472): the deferrable first pass then runs the JWKS GET in
// resolveAsync (:336), on the thread that holds the transport mutex.
TEST_CASE("auth jwks: another request is answered while a deferred request's key retrieval runs on an inline refresh executor", "[concurrency][gap][cm-prefix][GAP-P-903]")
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

// G-47, the second pass: a deferred request whose verification no longer matches its request
// (the scope resolver changed in between) verifies again with verifyBlocking on the I/O worker
// that runs the continuation, with the transport mutex held
// (src/transport/http/streamable_http_server_authorization.cpp:590-596).
TEST_CASE("auth jwks: another request is answered while a second pass that verifies again retrieves the keys", "[concurrency][gap][cm-prefix][GAP-P-904]")
{
  VerifierFixture fixture;
  fixture.build();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.requiredScopesResolver = changingScopeResolver();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));
  const ResumeLog resumes;

  // First pass: the keys are retrieved on the cache's thread and the request is handed back.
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

// G-48: nothing bounds `fetching` itself (src/auth/jwt_jwks_cache.cpp:169, cleared only at :248);
// fetchTimeout bounds lookups waiting in resolve() only. While a fetcher ignores
// DiscoveryHttpRequest::timeout, a resolveAsync() lookup stays queued (:458, :476) with the
// completion it owns, which for the HTTP server holds the request and its I/O context.
TEST_CASE("auth jwks: a lookup waiting for a retrieval that overruns fetchTimeout is answered and lets go of its callback", "[concurrency][gap][cm-prefix][GAP-P-905]")
{
  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  jwt::JwksCacheOptions options = cacheOptionsFor(endpoint, clocks);
  options.fetchTimeout = kShortFetchTimeout;
  const auto cache = std::make_shared<const jwt::JwksCache>(options);
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();
  std::future<void> released = lookup->released.get_future();
  // Released before the cache's destructor joins the retrieval thread.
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

// G-48 with a refresh executor that keeps the task unrun, as a stopped pool keeps queued handlers
// until it is destroyed. This is also the behavioural check of the claim at
// src/auth/jwt_jwks_cache.cpp:147-149 (G-56) that no failure path leaves the cache waiting for a
// retrieval that never finishes.
TEST_CASE("auth jwks: a lookup waiting for a retrieval its refresh executor keeps unrun is answered by fetchTimeout", "[concurrency][gap][cm-prefix][GAP-P-906]")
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

// G-48, the next retrieval: while the overrunning retrieval keeps `fetching` set, no lookup
// starts another one (src/auth/jwt_jwks_cache.cpp:451-460, :507-529), however long ago
// fetchTimeout passed; each resolve() waits a full fetchTimeout and is refused.
TEST_CASE("auth jwks: a lookup after a retrieval overran fetchTimeout starts a new retrieval", "[concurrency][gap][cm-prefix][GAP-P-907]")
{
  const FirstFetchStalls stalls;
  const FakeClocks clocks;
  jwt::JwksCacheOptions options;
  options.jwksUri = std::string(kJwksUri);
  options.httpFetcher = stalls.fetcher();
  options.dnsResolver = publicResolver();
  options.clock = clocks.steady();
  options.fetchTimeout = kShortFetchTimeout;
  options.minimumFetchInterval = std::chrono::seconds(0);
  const auto cache = std::make_shared<const jwt::JwksCache>(options);
  const auto lookup = std::make_shared<AwaitedLookup>();
  std::future<jwt::KeyResolution> answer = lookup->answer.get_future();
  // Released before the cache's destructor joins the retrieval thread.
  const ScopeExit release([&stalls]() -> void { stalls.release(); });

  REQUIRE_FALSE(cache->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, awaitingCallback(lookup)).has_value());
  REQUIRE(stalls.awaitFetches(1U));

  // This lookup returns once fetchTimeout has passed since the stalled retrieval began
  // (waitLimit), or once that retrieval has ended.
  static_cast<void>(cache->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U));
  const jwt::KeyResolution after = cache->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U);
  const std::size_t fetches = stalls.fetchCount();
  stalls.release();

  REQUIRE(isReady(answer, kMustHappen));
  REQUIRE(fetches == 2U);
  REQUIRE(after.status == jwt::KeyResolutionStatus::kFound);
}

// G-49: the thread of one retrieval (T1) runs the waiters' callbacks after `fetching` is cleared
// (src/auth/jwt_jwks_cache.cpp:248, :270-280). A lookup on another thread starts the next
// retrieval on T2, which first joins T1 (:404-416). When T1 then destroys the callback that owns
// the last verifier, and with it the cache (allowed: callbacks own the state they use,
// include/mcp/auth/jwt/access_token_verifier.hpp:37-40), ~Worker on T1 joins T2 (:388-395).
// The first callback is held open until T2 exists: a slow callback, whose window the case controls.
// Where pthread_join detects the mutual join (macOS does), std::thread::join throws in ~Worker and
// the process terminates; elsewhere both threads block.
TEST_CASE("auth jwks: releasing the last verifier owner in a lookup callback while the next retrieval starts returns", "[concurrency][gap][cm-prefix][GAP-P-908]")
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

  // T1 retrieves the keys and runs this callback, which owns the verifier.
  const std::optional<mcp::auth::OAuthTokenVerificationResult> first = owner->verifier().verifyTokenAsync(
    verificationRequest(rsaToken()), [owner, firstCallback](const std::optional<mcp::auth::OAuthTokenVerificationResult> & /*result*/) -> void { firstCallback->enterAndWait(); });
  REQUIRE_FALSE(first.has_value());
  REQUIRE(firstCallback->awaitEntered());

  // A token for a key the set lacks starts the next retrieval on T2, which joins T1 first.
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

  if (!isReady(released, kMustHappen))
  {
    // T1 is blocked in ~Worker joining T2, and T2 in joining T1: nothing can unwind.
    cm_support::failAndAbandon("GAP-P-908: destroying the JWKS cache in a lookup callback did not return; the retrieval thread joins the next one, which joins it");
  }

  REQUIRE(isReady(secondAnswered, kMustHappen));
  REQUIRE(secondCalls->load() == 1);
}

// G-50: ~JwksCache destroys refreshExecutor_ on the releasing thread
// (include/mcp/auth/jwt/jwks_cache.hpp:39-40, :86-88), and a token verification task shares the
// verifier (src/transport/http/streamable_http_server_authorization.cpp:527-541). With one pool
// behind both executors and the server gone, the task's thread releases the verifier, the cache
// and the pool's last reference: the pool is destroyed on its own worker (the self-join of G-20).
TEST_CASE("auth jwks: a pool shared by the token verification and refresh executors is not destroyed on its own worker", "[concurrency][gap][cm-prefix][GAP-N-901]")
{
  const auto destruction = std::make_shared<PoolDestruction>();
  const ScopeExit joinHelper(
    [destruction]() -> void
    {
      std::unique_lock<std::mutex> lock(destruction->mutex);
      static_cast<void>(destruction->changed.wait_for(lock, kMustHappen, [&destruction]() -> bool { return destruction->destroyed; }));
      lock.unlock();
      if (destruction->helper.joinable())
      {
        destruction->helper.join();
      }
    });
  std::shared_ptr<boost::asio::thread_pool> pool = makeObservedPool(destruction);
  {
    const auto recorded = std::make_shared<std::promise<void>>();
    std::future<void> recordedFuture = recorded->get_future();
    boost::asio::post(*pool,
                      [destruction, recorded]() -> void
                      {
                        {
                          const std::scoped_lock lock(destruction->mutex);
                          destruction->workerId = std::this_thread::get_id();
                        }
                        recorded->set_value();
                      });
    REQUIRE(isReady(recordedFuture, kMustHappen));
  }

  FakeJwksEndpoint endpoint;
  const FakeClocks clocks;
  std::shared_ptr<const jwt::JwksCache> cache;
  {
    jwt::JwksCacheOptions cacheOptions = cacheOptionsFor(endpoint, clocks);
    cacheOptions.refreshExecutor = postingTo(pool);
    cache = std::make_shared<const jwt::JwksCache>(cacheOptions);
  }
  // The keys are cached before the request, so its verification never waits for a retrieval.
  REQUIRE(cache->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U).status == jwt::KeyResolutionStatus::kFound);

  const auto gate = std::make_shared<Gate>();
  std::shared_ptr<mcp_http::StreamableHttpServer> server;
  {
    mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(verifierFor(std::move(cache),
                                                                                                clocks,
                                                                                                [gate](const jwt::AccessTokenClaims & /*claims*/) -> bool
                                                                                                {
                                                                                                  gate->enterAndWait();
                                                                                                  return true;
                                                                                                }));
    authorization.tokenVerificationExecutor = postingTo(pool);
    server = serverWith(std::move(authorization));
  }
  const ResumeLog resumes;
  REQUIRE_FALSE(server->handleRequestDeferrable(deferrableRequest(rsaToken(), 1), resumes.function()).has_value());
  // The verification task runs on the pool's worker, inside the subject authorizer.
  REQUIRE(gate->awaitEntered());

  server.reset();
  // The task owns the verifier, the verifier the cache, the cache the last pool reference.
  pool.reset();
  gate->open();

  REQUIRE(resumes.await(1U));
  bool destroyedPool = false;
  bool onOwnWorker = false;
  {
    std::unique_lock<std::mutex> lock(destruction->mutex);
    destroyedPool = destruction->changed.wait_for(lock, kMustHappen, [&destruction]() -> bool { return destruction->destroyed; });
    onOwnWorker = destruction->onOwnWorker;
  }
  REQUIRE(destroyedPool);
  REQUIRE_FALSE(onOwnWorker);
}

// G-51: a verification task on the token verification executor calls JwksCache::resolve, which
// hands the retrieval to the refresh executor and waits for it up to fetchTimeout
// (src/auth/jwt_jwks_cache.cpp:548, :517-526). With one thread behind both executors
// (include/mcp/auth/jwt/jwks_cache.hpp:20-23 suggests pairing them) the retrieval is queued
// behind its own waiter: the lookup stalls for fetchTimeout and the token is refused.
TEST_CASE("auth jwks: a request verified on an executor shared with the refresh executor is admitted", "[concurrency][gap][cm-prefix][GAP-P-909]")
{
  const SerialExecutor executor;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = executor.function();
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(1);
  fixture.build();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.tokenVerificationExecutor = executor.function();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));
  const ResumeLog resumes;

  const auto handedOver = std::chrono::steady_clock::now();
  REQUIRE_FALSE(server->handleRequestDeferrable(deferrableRequest(rsaToken(), 1), resumes.function()).has_value());
  REQUIRE(resumes.await(1U));
  INFO("the request was handed back after " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - handedOver).count()
                                            << " ms; fetchTimeout is 1000 ms");
  REQUIRE(resumes.run(0U).statusCode == kStatusOk);
}

// G-51, untimed: a fetchTimeout too large for the clock leaves waitLimit unset
// (src/auth/jwt_jwks_cache.cpp:171-180), so the lookup waits without a limit (:520) for the
// retrieval queued behind it on the same thread.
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
  const jwt::KeyResolution resolution = answer.get();
  REQUIRE(answeredInTime);
  REQUIRE(resolution.status == jwt::KeyResolutionStatus::kFound);
}

// G-56: include/mcp/auth/jwt/jwks_cache.hpp:20-23 says that without a refresh executor a
// retrieval runs on the thread that calls resolve(), and that with an HTTP server this is the
// token verification executor when one is configured. That is true, but it leaves out the
// server's synchronous handleRequest without such an executor, which retrieves the keys on its
// own calling thread with the transport mutex held (GAP-P-901). The header is complete once it
// names that case too, or once it no longer ties a server's retrievals to the token
// verification executor (plan Appendix D.4: the sentence is incomplete rather than false).
TEST_CASE("auth jwks: jwks_cache.hpp does not tie a server's key retrievals to its token verification executor without naming the synchronous handleRequest",
          "[concurrency][gap][cm-prefix][GAP-N-902]")
{
  VerifierFixture fixture;
  fixture.build();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(authorizationOptions(fixture.verifier));

  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 1)).statusCode == kStatusOk);
  // Observation only: where today's code ran the retrieval. Plan 8.11 moves retrievals to the runtime.
  const std::vector<std::thread::id> fetchThreads = fixture.endpoint.threads();
  INFO("retrievals: " << fetchThreads.size()
                      << "; the first ran on the thread that called handleRequest: " << (!fetchThreads.empty() && fetchThreads.front() == std::this_thread::get_id()));

  const std::string cacheHeader = normalizedSource("include/mcp/auth/jwt/jwks_cache.hpp");
  REQUIRE(contains(cacheHeader, "class MCP_SDK_EXPORT JwksCache"));
  const bool tiesServerRetrievalsToExecutor = contains(cacheHeader, "with an HTTP server this is the token verification executor");
  const bool namesHandleRequest = contains(cacheHeader, "handleRequest");
  INFO("ties a server's retrievals to the token verification executor: " << tiesServerRetrievalsToExecutor << "; names handleRequest: " << namesHandleRequest);
  // G-56, doc jwks_cache.hpp:20-23: a header that says where a server's retrievals run covers handleRequest too.
  REQUIRE((!tiesServerRetrievalsToExecutor || namesHandleRequest));
}

// G-47 against the promise of include/mcp/auth/jwt/access_token_verifier.hpp:33-35 ("a request
// whose token needs a retrieval holds no I/O worker") and oauth_server_authorization_options.hpp:22-24
// ("the request is parked meanwhile"). A second pass whose verification no longer matches its
// request verifies again with verifyBlocking on the I/O worker that runs it
// (src/transport/http/streamable_http_server_authorization.cpp:590-596) and retrieves the keys
// there, so that worker stays held for the whole retrieval. GAP-P-904 checks the transport mutex
// (another request of the server); this case checks the worker that runs the second pass. A fix
// that does not verify again at all also holds no worker, and passes.
TEST_CASE("auth jwks: a second pass that verifies again does not hold the I/O worker that runs it while the keys are retrieved", "[concurrency][gap][cm-prefix][GAP-N-903]")
{
  VerifierFixture fixture;
  fixture.build();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.requiredScopesResolver = changingScopeResolver();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization));
  const ResumeLog resumes;

  // First pass: the keys are retrieved on the cache's thread and the request is handed back.
  REQUIRE_FALSE(server->handleRequestDeferrable(deferrableRequest(rsaToken(), 1), resumes.function()).has_value());
  REQUIRE(resumes.await(1U));

  // The key set passes its refresh interval, so verifying again needs a retrieval.
  fixture.clocks.advance(jwt::kDefaultJwksRefreshInterval + std::chrono::seconds(1));
  std::future<std::pair<std::uint16_t, std::thread::id>> secondPass;
  const EndpointRelease release(fixture.endpoint);
  fixture.endpoint.hold();
  // A thread of the case runs the continuation, as an I/O worker of the connection would.
  secondPass = std::async(std::launch::async,
                          [resumes]() -> std::pair<std::uint16_t, std::thread::id>
                          {
                            const std::thread::id worker = std::this_thread::get_id();
                            return {resumes.run(0U).statusCode, worker};
                          });
  // The endpoint stays held, so a worker that waits for the retrieval does not return here.
  const bool workerFreeDuringRetrieval = isReady(secondPass, kMustHappen);
  const std::size_t fetchesWhileHeld = fixture.endpoint.fetchCount();
  fixture.endpoint.release();

  REQUIRE(isReady(secondPass, kMustHappen));
  const auto [status, worker] = secondPass.get();
  const std::vector<std::thread::id> fetchThreads = fixture.endpoint.threads();
  INFO("retrievals started while the endpoint was held: " << fetchesWhileHeld << "; the second pass answered " << status
                                                          << "; a retrieval ran on the worker that ran the second pass: "
                                                          << (fetchThreads.size() >= 2U && fetchThreads.back() == worker));
  // doc access_token_verifier.hpp:33-35: a request whose token needs a retrieval holds no I/O worker.
  REQUIRE(workerFreeDuringRetrieval);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

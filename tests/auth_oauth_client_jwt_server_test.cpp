// The JWT verifier behind the Streamable HTTP server: JWV-01 (opt-in), JWV-07 (insufficient_scope
// challenge), JWV-08 (invalid_token challenge, fail closed) and JWV-12 (verification and key
// retrieval off the I/O thread) of plan section 6.8.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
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
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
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
#include "concurrency/cm_runner_form.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
namespace mcp_http = mcp::transport::http;

constexpr std::string_view kResourceMetadataUrl = "https://mcp.example.com/.well-known/oauth-protected-resource/mcp";

auto bearerRequest(std::optional<std::string> tokenText, std::int64_t id) -> mcp_http::ServerRequest
{
  mcp::jsonrpc::Request ping;
  ping.id = id;
  ping.method = "ping";

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {ping});
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  if (tokenText.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + *tokenText);
  }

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

/// What the request handler saw; shared with the handler, which the server may call on its own
/// threads.
struct HandlerLog
{
  std::mutex mutex;
  std::vector<std::optional<std::string>> authContexts;

  [[nodiscard]] auto calls() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return authContexts.size();
  }
};

auto serverWith(mcp::auth::OAuthServerAuthorizationOptions authorization, const std::shared_ptr<HandlerLog> &log) -> std::unique_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = std::move(authorization);
  auto server = std::make_unique<mcp_http::StreamableHttpServer>(options);
  server->setRequestHandler(
    [log](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      {
        const std::scoped_lock lock(log->mutex);
        log->authContexts.push_back(context.authContext);
      }

      mcp_http::StreamableRequestResult result;
      mcp::jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = response;
      return result;
    });
  return server;
}

auto challengeOf(const mcp_http::ServerResponse &response) -> std::string
{
  return mcp_http::getHeader(response.headers, mcp_http::kHeaderWwwAuthenticate).value_or("");
}

auto contains(std::string_view text, std::string_view fragment) -> bool
{
  return text.find(fragment) != std::string_view::npos;
}

/// Application verifier that records the bearer tokens it receives and answers from a table.
class ApplicationVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit ApplicationVerifier(std::string acceptedToken)
    : acceptedToken_(std::move(acceptedToken))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    {
      const std::scoped_lock lock(mutex_);
      received_.push_back(request.bearerToken);
    }

    mcp::auth::OAuthTokenVerificationResult result;
    if (request.bearerToken == acceptedToken_)
    {
      result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
      result.audienceBound = true;
      result.authorizationContext.taskIsolationKey = "application-principal";
      result.authorizationContext.grantedScopes.values = {"mcp:read"};
    }

    return result;
  }

  [[nodiscard]] auto received() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return received_;
  }

private:
  std::string acceptedToken_;
  mutable std::mutex mutex_;
  mutable std::vector<std::string> received_;
};

/// Runs every verification task on a fresh worker thread and records both sides: the thread
/// that handed the task over (the I/O side) and the worker that ran it.
struct ExecutorLog
{
  std::mutex mutex;
  std::vector<std::thread::id> callers;
  std::vector<std::thread::id> workers;
};

auto recordingExecutor(const std::shared_ptr<ExecutorLog> &log) -> std::function<void(std::function<void()>)>
{
  return [log](std::function<void()> task) -> void
  {
    {
      const std::scoped_lock lock(log->mutex);
      log->callers.push_back(std::this_thread::get_id());
    }

    std::thread worker(
      [log, &task]() -> void
      {
        {
          const std::scoped_lock lock(log->mutex);
          log->workers.push_back(std::this_thread::get_id());
        }

        task();
      });
    worker.join();
  };
}

/// Runs `operation` on its own thread and waits at most five seconds. True when it finished;
/// a thread still blocked is left behind so the failure is reported instead of hanging.
auto finishesWithinFiveSeconds(std::function<void()> operation) -> bool
{
  auto done = std::make_shared<std::promise<void>>();
  std::future<void> finished = done->get_future();
  std::thread worker(
    [done, work = std::move(operation)]() -> void
    {
      work();
      done->set_value();
    });

  if (finished.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
  {
    worker.detach();
    return false;
  }

  worker.join();
  return true;
}

/// True when no element of `fetchThreads` is in `forbidden`.
auto noneOf(const std::vector<std::thread::id> &fetchThreads, const std::vector<std::thread::id> &forbidden) -> bool
{
  for (const std::thread::id fetchThread : fetchThreads)
  {
    for (const std::thread::id other : forbidden)
    {
      if (fetchThread == other)
      {
        return false;
      }
    }
  }

  return true;
}

/// Stands in for the HTTP runtime behind handleRequestDeferrable(): keeps the continuations
/// handed to the resume function and the threads that handed them over.
class ResumeLog
{
public:
  [[nodiscard]] auto function() const -> mcp_http::HttpResumeFunction
  {
    // The log is held weakly, as the runtime's resume holds its session: a stored
    // continuation keeps the server's second pass, and the second pass keeps this
    // function, so a strong reference here would cycle back into the log and outlive
    // the test case - with it the server, the verifier and the key cache. A resume
    // that finds the log gone does nothing.
    const std::weak_ptr<State> state = state_;
    return [state](mcp_http::HttpResponseContinuation continuation) -> void
    {
      const std::shared_ptr<State> log = state.lock();
      if (!log)
      {
        return;
      }

      {
        const std::scoped_lock lock(log->mutex);
        log->continuations.push_back(std::move(continuation));
        log->threads.push_back(std::this_thread::get_id());
      }
      log->arrived.notify_all();
    };
  }

  /// Waits (at most five seconds) until `count` requests were resumed.
  [[nodiscard]] auto await(std::size_t count) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->arrived.wait_for(lock, std::chrono::seconds(5), [this, count]() -> bool { return state_->continuations.size() >= count; });
  }

  [[nodiscard]] auto count() const -> std::size_t
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->continuations.size();
  }

  [[nodiscard]] auto threads() const -> std::vector<std::thread::id>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->threads;
  }

  /// Runs the continuation of the `index`-th resume, as an I/O worker would.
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
    std::vector<std::thread::id> threads;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// What handleRequestDeferrable() returned and on which thread it ran.
struct DeferrableCall
{
  std::optional<mcp_http::ServerResponse> response;
  std::thread::id thread;
};

/// Calls handleRequestDeferrable() on a thread of its own, so a call that waits for the
/// endpoint fails the test instead of hanging it. std::nullopt when it did not return.
auto callDeferrable(const std::shared_ptr<mcp_http::StreamableHttpServer> &server, mcp_http::ServerRequest request, const ResumeLog &resumes) -> std::optional<DeferrableCall>
{
  auto call = std::make_shared<DeferrableCall>();
  const auto sharedRequest = std::make_shared<const mcp_http::ServerRequest>(std::move(request));
  const mcp_http::HttpResumeFunction resume = resumes.function();
  if (!finishesWithinFiveSeconds(
        [server, call, sharedRequest, resume]() -> void
        {
          call->thread = std::this_thread::get_id();
          call->response = server->handleRequestDeferrable(sharedRequest, resume);
        }))
  {
    return std::nullopt;
  }

  return *call;
}

auto sharedServerWith(mcp::auth::OAuthServerAuthorizationOptions authorization, const std::shared_ptr<HandlerLog> &log) -> std::shared_ptr<mcp_http::StreamableHttpServer>
{
  return serverWith(std::move(authorization), log);
}

/// A token for a key the default JWKS document does not contain.
auto unknownKeyToken() -> std::string
{
  return token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey());
}

/// An application verifier that needs time: it answers through its callback on a thread of
/// its own, or throws before it starts.
class SlowApplicationVerifier final : public mcp::auth::OAuthAsyncTokenVerifier
{
public:
  explicit SlowApplicationVerifier(bool throwsAtOnce)
    : throwsAtOnce_(throwsAtOnce)
  {
  }

  SlowApplicationVerifier(const SlowApplicationVerifier &) = delete;
  SlowApplicationVerifier(SlowApplicationVerifier &&) = delete;
  auto operator=(const SlowApplicationVerifier &) -> SlowApplicationVerifier & = delete;
  auto operator=(SlowApplicationVerifier &&) -> SlowApplicationVerifier & = delete;

  ~SlowApplicationVerifier() override
  {
    for (std::thread &worker : workers_)
    {
      worker.join();
    }
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest & /*request*/) const -> mcp::auth::OAuthTokenVerificationResult override { return accepted(); }

  auto verifyTokenAsync(const mcp::auth::OAuthTokenVerificationRequest & /*request*/, mcp::auth::OAuthTokenVerificationCallback completion) const
    -> std::optional<mcp::auth::OAuthTokenVerificationResult> override
  {
    if (throwsAtOnce_)
    {
      throw std::runtime_error("introspection endpoint not configured");
    }

    const std::scoped_lock lock(mutex_);
    workers_.emplace_back([completion = std::move(completion)]() -> void { completion(accepted()); });
    return std::nullopt;
  }

private:
  static auto accepted() -> mcp::auth::OAuthTokenVerificationResult
  {
    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "slow-principal";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }

  bool throwsAtOnce_;
  mutable std::mutex mutex_;
  mutable std::vector<std::thread> workers_;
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

/// A deferring request handler that keeps the resume of the request it defers; the case answers
/// it. The handler shares the kept resume, and a kept resume reaches the server that keeps the
/// handler: the destructor drops it, which ends that cycle.
class KeptRequest
{
public:
  KeptRequest() = default;
  KeptRequest(const KeptRequest &) = delete;
  KeptRequest(KeptRequest &&) = delete;
  auto operator=(const KeptRequest &) -> KeptRequest & = delete;
  auto operator=(KeptRequest &&) -> KeptRequest & = delete;

  ~KeptRequest()
  {
    mcp_http::StreamableRequestResume dropped;
    const std::scoped_lock lock(state_->mutex);
    dropped.swap(state_->resume);
  }

  [[nodiscard]] auto handler() const -> mcp_http::StreamableDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::jsonrpc::RequestContext & /*context*/,
                   const mcp::jsonrpc::Request &request,
                   mcp_http::StreamableRequestResume resume) -> std::optional<mcp_http::StreamableRequestResult>
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->request = request;
        state->resume = std::move(resume);
      }
      state->arrived.notify_all();
      return std::nullopt;
    };
  }

  /// Waits (at most five seconds) until the handler deferred a request.
  [[nodiscard]] auto awaitDeferred() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->arrived.wait_for(lock, std::chrono::seconds(5), [this]() -> bool { return static_cast<bool>(state_->resume); });
  }

  /// Answers the kept request with an empty result, on the calling thread.
  auto answer() const -> void
  {
    mcp_http::StreamableRequestResume resume;
    mcp_http::StreamableRequestResult result;
    {
      const std::scoped_lock lock(state_->mutex);
      resume = state_->resume;
      mcp::jsonrpc::SuccessResponse response;
      response.id = state_->request.id;
      response.result = mcp::jsonrpc::JsonValue::object();
      result.response = response;
    }

    resume(result);
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable arrived;
    mcp::jsonrpc::Request request;
    mcp_http::StreamableRequestResume resume;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace

// ------------------------------------------------------------------------------ positive

TEST_CASE("JWV verifier installed on the HTTP server admits a valid JWT and binds its principal", "[jwv][JWV-P-400][JWV-01]")
{
  VerifierFixture fixture;
  fixture.build();
  const std::string tokenText = rsaToken();
  const jwt::VerificationOutcome expected = fixture.verifier->verify(tokenText, kAudience, scopes({"mcp:read"}));
  requireAccepted(expected);

  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(fixture.verifier), log);
  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(tokenText, 1));
  REQUIRE(response.statusCode == 200);
  REQUIRE(log->calls() == 1U);
  REQUIRE(log->authContexts.front() == expected.result.authorizationContext.taskIsolationKey);
}

TEST_CASE("JWV leaves application-supplied verifiers working unchanged", "[jwv][JWV-P-401][JWV-01]")
{
  auto verifier = std::make_shared<ApplicationVerifier>("opaque-application-token");
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(verifier), log);
  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(std::string("opaque-application-token"), 2));
  REQUIRE(response.statusCode == 200);
  REQUIRE(log->calls() == 1U);
  REQUIRE(log->authContexts.front() == std::string("application-principal"));
  REQUIRE(verifier->received() == std::vector<std::string> {"opaque-application-token"});
}

TEST_CASE("JWV insufficient scope yields one 403 challenge naming all required scopes", "[jwv][JWV-P-402][JWV-07]")
{
  VerifierFixture fixture;
  fixture.build();
  JsonValue readOnly = claims();
  readOnly["scope"] = "mcp:read";
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.requiredScopesResolver = [](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) -> mcp::auth::OAuthScopeSet
  { return scopes({"mcp:read", "mcp:write"}); };
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(std::move(authorization), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(rsaToken(readOnly), 3));
  REQUIRE(response.statusCode == 403);
  const std::string challenge = challengeOf(response);
  REQUIRE(contains(challenge, "Bearer error=\"insufficient_scope\""));
  REQUIRE(contains(challenge, "scope=\"mcp:read mcp:write\""));
  REQUIRE(contains(challenge, "resource_metadata=\"" + std::string(kResourceMetadataUrl) + "\""));
}

TEST_CASE("JWV refusals produce a 401 invalid_token challenge with resource_metadata", "[jwv][JWV-P-403][JWV-08]")
{
  VerifierFixture fixture;
  fixture.build();
  JsonValue expired = claims();
  expired["exp"] = kNow - 60;
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(fixture.verifier), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(rsaToken(expired), 4));
  REQUIRE(response.statusCode == 401);
  const std::string challenge = challengeOf(response);
  REQUIRE(contains(challenge, "error=\"invalid_token\""));
  REQUIRE(contains(challenge, "resource_metadata=\"" + std::string(kResourceMetadataUrl) + "\""));
  REQUIRE(contains(challenge, "scope=\"mcp:read\""));
}

TEST_CASE("JWV verification and a slow JWKS fetch run on the verification executor", "[jwv][JWV-P-404][JWV-12]")
{
  // Without a refresh executor the retrieval runs inline, on the verification worker.
  VerifierFixture fixture;
  fixture.endpoint.setDelay(std::chrono::milliseconds(250));
  fixture.build();
  auto executorLog = std::make_shared<ExecutorLog>();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.tokenVerificationExecutor = recordingExecutor(executorLog);
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(std::move(authorization), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(rsaToken(), 5));
  REQUIRE(response.statusCode == 200);
  REQUIRE(executorLog->workers.size() == 1U);
  REQUIRE(fixture.endpoint.threads() == std::vector<std::thread::id> {executorLog->workers.front()});
  REQUIRE(noneOf(fixture.endpoint.threads(), {std::this_thread::get_id()}));
}

TEST_CASE("JWV answers a request whose key is cached while the refresh executor's refresh stalls", "[jwv][JWV-P-405][JWV-12]")
{
  ThreadExecutor refresher;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = refresher.function();
  fixture.build();
  const EndpointRelease release(fixture.endpoint);
  auto executorLog = std::make_shared<ExecutorLog>();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.tokenVerificationExecutor = recordingExecutor(executorLog);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = serverWith(std::move(authorization), log);
  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 40)).statusCode == 200);

  // An inline refresh would hold this request on the stalled endpoint.
  fixture.endpoint.hold();
  fixture.clocks.advance(std::chrono::seconds(600));
  auto status = std::make_shared<std::atomic<int>>(0);
  const std::string tokenText = rsaToken();
  REQUIRE(finishesWithinFiveSeconds([server, status, tokenText]() -> void { status->store(server->handleRequest(bearerRequest(tokenText, 41)).statusCode); }));
  REQUIRE(status->load() == 200);
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  fixture.endpoint.release();
  refresher.join();
  REQUIRE(log->calls() == 2U);
  REQUIRE(fixture.endpoint.threads() == refresher.threadIds());
  REQUIRE(noneOf(fixture.endpoint.threads(), executorLog->workers));
  REQUIRE(noneOf(fixture.endpoint.threads(), {std::this_thread::get_id()}));
}

// ------------------------------------------------------------------------------ negative

TEST_CASE("JWV stays out of the request path unless it is installed", "[jwv][JWV-N-400][JWV-01]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  auto verifier = std::make_shared<ApplicationVerifier>("opaque-application-token");
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(verifier), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(tokenText, 6));
  REQUIRE(response.statusCode == 401);
  REQUIRE(log->calls() == 0U);
  REQUIRE(verifier->received() == std::vector<std::string> {tokenText});
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV insufficient scope never reaches the request handler", "[jwv][JWV-N-401][JWV-07]")
{
  VerifierFixture fixture;
  fixture.build();
  JsonValue noScope = claims();
  noScope.erase("scope");
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(fixture.verifier), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(rsaToken(noScope), 7));
  REQUIRE(response.statusCode == 403);
  REQUIRE(log->calls() == 0U);
  REQUIRE_FALSE(contains(challengeOf(response), "invalid_token"));
}

TEST_CASE("JWV forged and malformed tokens are refused without echoing them", "[jwv][JWV-N-402][JWV-08]")
{
  VerifierFixture fixture;
  fixture.build();
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(fixture.verifier), log);
  const std::vector<std::string> refusedTokens = {
    token(header(secondRsaKey(), kRsaKeyId), claims(), secondRsaKey()),
    b64(R"({"alg":"none"})") + "." + b64(compact(claims())) + "." + b64("x"),
    "eyJhbGciOiJSUzI1NiJ9.e30.c2ln",
  };

  std::int64_t id = 10;
  for (const std::string &tokenText : refusedTokens)
  {
    const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(tokenText, id++));
    REQUIRE(response.statusCode == 401);
    REQUIRE(contains(challengeOf(response), "error=\"invalid_token\""));
    for (const std::string &segment : segments(tokenText))
    {
      REQUIRE_FALSE(contains(response.body, segment));
      for (const mcp_http::Header &responseHeader : response.headers)
      {
        REQUIRE_FALSE(contains(responseHeader.value, segment));
      }
    }
  }

  REQUIRE(log->calls() == 0U);
}

TEST_CASE("JWV request without credentials gets a challenge without an error code", "[jwv][JWV-N-403][JWV-08]")
{
  VerifierFixture fixture;
  fixture.build();
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(authorizationOptions(fixture.verifier), log);

  const mcp_http::ServerResponse response = server->handleRequest(bearerRequest(std::nullopt, 20));
  REQUIRE(response.statusCode == 401);
  REQUIRE_FALSE(contains(challengeOf(response), "error="));
  REQUIRE(contains(challengeOf(response), "resource_metadata=\"" + std::string(kResourceMetadataUrl) + "\""));
  REQUIRE(log->calls() == 0U);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV never verifies or fetches keys on the request thread when an executor is configured", "[jwv][JWV-N-404][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  auto executorLog = std::make_shared<ExecutorLog>();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.tokenVerificationExecutor = recordingExecutor(executorLog);
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(std::move(authorization), log);

  // Initial retrieval, then a rotated key that forces a refetch.
  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 30)).statusCode == 200);
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.clocks.advance(std::chrono::seconds(31));
  REQUIRE(server->handleRequest(bearerRequest(token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey()), 31)).statusCode == 200);

  REQUIRE(fixture.endpoint.fetchCount() == 2U);
  const std::vector<std::thread::id> fetchThreads = fixture.endpoint.threads();
  for (const std::thread::id caller : executorLog->callers)
  {
    REQUIRE(caller == std::this_thread::get_id());
    for (const std::thread::id fetchThread : fetchThreads)
    {
      REQUIRE(fetchThread != caller);
    }
  }
}

TEST_CASE("JWV with a refresh executor never fetches keys on the request or verification threads", "[jwv][JWV-N-405][JWV-12]")
{
  ThreadExecutor refresher;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = refresher.function();
  fixture.build();
  auto executorLog = std::make_shared<ExecutorLog>();
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(fixture.verifier);
  authorization.tokenVerificationExecutor = recordingExecutor(executorLog);
  auto log = std::make_shared<HandlerLog>();
  auto server = serverWith(std::move(authorization), log);

  // The initial retrieval, a refetch for a rotated key, and a refresh of a stale set.
  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 50)).statusCode == 200);
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.clocks.advance(std::chrono::seconds(31));
  REQUIRE(server->handleRequest(bearerRequest(token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey()), 51)).statusCode == 200);
  fixture.clocks.advance(std::chrono::seconds(600));
  REQUIRE(server->handleRequest(bearerRequest(rsaToken(), 52)).statusCode == 200);
  refresher.join();

  REQUIRE(fixture.endpoint.fetchCount() == 3U);
  REQUIRE(fixture.endpoint.threads() == refresher.threadIds());
  REQUIRE(noneOf(fixture.endpoint.threads(), executorLog->workers));
  REQUIRE(noneOf(fixture.endpoint.threads(), executorLog->callers));
}

// ------------------------------------------------------------------ deferred authorization

TEST_CASE("JWV request whose key must be retrieved is deferred and continues after the retrieval", "[jwv][JWV-P-406][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  fixture.endpoint.hold();
  const EndpointRelease release(fixture.endpoint);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
  const ResumeLog resumes;

  // The retrieval is stalled, and the call returns all the same.
  const std::optional<DeferrableCall> call = callDeferrable(server, bearerRequest(rsaToken(), 60), resumes);
  REQUIRE(call.has_value());
  REQUIRE_FALSE(call->response.has_value());
  REQUIRE(fixture.endpoint.awaitFetches(1U));
  REQUIRE(noneOf(fixture.endpoint.threads(), {call->thread}));
  REQUIRE(log->calls() == 0U);
  REQUIRE(resumes.count() == 0U);

  fixture.endpoint.release();
  REQUIRE(resumes.await(1U));
  // The thread that ran the retrieval hands the request back; it does not handle it.
  REQUIRE(resumes.threads() == fixture.endpoint.threads());
  REQUIRE(log->calls() == 0U);

  const mcp_http::ServerResponse response = resumes.run(0U);
  REQUIRE(response.statusCode == 200);
  REQUIRE(log->calls() == 1U);
  REQUIRE(log->authContexts.front().has_value());
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV request whose key is cached is answered at once, also while a retrieval is stalled", "[jwv][JWV-P-407][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  const EndpointRelease release(fixture.endpoint);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
  const ResumeLog resumes;

  // The first request retrieves the keys and is deferred for it.
  const std::optional<DeferrableCall> first = callDeferrable(server, bearerRequest(rsaToken(), 61), resumes);
  REQUIRE(first.has_value());
  REQUIRE_FALSE(first->response.has_value());
  REQUIRE(resumes.await(1U));
  REQUIRE(resumes.run(0U).statusCode == 200);

  const std::optional<DeferrableCall> cached = callDeferrable(server, bearerRequest(rsaToken(), 62), resumes);
  REQUIRE(cached.has_value());
  REQUIRE(cached->response.has_value());
  REQUIRE(cached->response->statusCode == 200);

  // An unfamiliar "kid" starts a retrieval that stalls; the cached key keeps answering.
  fixture.clocks.advance(std::chrono::seconds(31));
  fixture.endpoint.hold();
  const std::optional<DeferrableCall> unknown = callDeferrable(server, bearerRequest(unknownKeyToken(), 63), resumes);
  REQUIRE(unknown.has_value());
  REQUIRE_FALSE(unknown->response.has_value());
  REQUIRE(fixture.endpoint.awaitFetches(2U));
  const std::optional<DeferrableCall> during = callDeferrable(server, bearerRequest(rsaToken(), 64), resumes);
  REQUIRE(during.has_value());
  REQUIRE(during->response.has_value());
  REQUIRE(during->response->statusCode == 200);

  REQUIRE(resumes.count() == 1U);
  REQUIRE(log->calls() == 3U);
}

TEST_CASE("JWV application verifier on the verification executor is asked once and holds no request thread", "[jwv][JWV-P-408][JWV-12]")
{
  ThreadExecutor verificationExecutor;
  const auto verifier = std::make_shared<ApplicationVerifier>("application-token");
  mcp::auth::OAuthServerAuthorizationOptions authorization = authorizationOptions(verifier);
  authorization.tokenVerificationExecutor = verificationExecutor.function();
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(std::move(authorization), log);
  const ResumeLog resumes;

  const std::optional<DeferrableCall> call = callDeferrable(server, bearerRequest(std::string("application-token"), 65), resumes);
  REQUIRE(call.has_value());
  REQUIRE_FALSE(call->response.has_value());
  REQUIRE(resumes.await(1U));
  verificationExecutor.join();
  REQUIRE(resumes.threads() == verificationExecutor.threadIds());
  REQUIRE(noneOf(verificationExecutor.threadIds(), {call->thread}));

  REQUIRE(resumes.run(0U).statusCode == 200);
  REQUIRE(log->calls() == 1U);
  // The second pass uses the result; it does not verify the token again.
  REQUIRE(verifier->received() == std::vector<std::string> {"application-token"});
}

TEST_CASE("JWV application verifier that answers through its callback admits the request afterwards", "[jwv][JWV-P-409][JWV-12]")
{
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(std::make_shared<SlowApplicationVerifier>(false)), log);
  const ResumeLog resumes;

  const std::optional<DeferrableCall> call = callDeferrable(server, bearerRequest(std::string("opaque"), 66), resumes);
  REQUIRE(call.has_value());
  REQUIRE_FALSE(call->response.has_value());
  REQUIRE(resumes.await(1U));
  REQUIRE(resumes.run(0U).statusCode == 200);
  REQUIRE(log->authContexts == std::vector<std::optional<std::string>> {std::string("slow-principal")});
}

TEST_CASE("JWV HTTP server answers other requests while more token verifications wait than it has threads", "[jwv][JWV-P-410][JWV-12]")
{
  constexpr std::size_t kWaitingRequests = 6U;
  VerifierFixture fixture;
  fixture.build();
  fixture.endpoint.hold();
  const EndpointRelease release(fixture.endpoint);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);

  mcp_http::HttpServerOptions runtimeOptions;
  runtimeOptions.endpoint.bindAddress = "127.0.0.1";
  runtimeOptions.endpoint.bindLocalhostOnly = true;
  runtimeOptions.endpoint.port = 0;
  mcp_http::HttpServerRuntime runtime(runtimeOptions);
  runtime.setDeferrableRequestHandler(
    [server](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    { return server->handleRequestDeferrable(request, resume); });
  runtime.start();
  const std::uint16_t port = runtime.localPort();

  // Every one of these needs the keys, and the endpoint does not answer.
  const std::string tokenText = rsaToken();
  const std::string body = bearerRequest(std::nullopt, 67).body;
  std::vector<std::future<unsigned>> waiting;
  for (std::size_t index = 0; index < kWaitingRequests; ++index)
  {
    waiting.push_back(
      std::async(std::launch::async, [port, tokenText, body]() -> unsigned { return httpExchange(port, boost::beast::http::verb::post, "/mcp", tokenText, body); }));
  }
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  // The metadata document and a request without credentials are still answered.
  std::future<unsigned> metadata = std::async(
    std::launch::async, [port]() -> unsigned { return httpExchange(port, boost::beast::http::verb::get, "/.well-known/oauth-protected-resource/mcp", std::nullopt, ""); });
  std::future<unsigned> anonymous =
    std::async(std::launch::async, [port, body]() -> unsigned { return httpExchange(port, boost::beast::http::verb::post, "/mcp", std::nullopt, body); });
  REQUIRE(metadata.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  REQUIRE(metadata.get() == 200U);
  REQUIRE(anonymous.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  REQUIRE(anonymous.get() == 401U);
  for (std::future<unsigned> &request : waiting)
  {
    REQUIRE(request.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
  }
  REQUIRE(log->calls() == 0U);

  fixture.endpoint.release();
  for (std::future<unsigned> &request : waiting)
  {
    REQUIRE(request.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    REQUIRE(request.get() == 200U);
  }
  REQUIRE(log->calls() == kWaitingRequests);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  runtime.stop();
}

TEST_CASE("JWV deferred request with a token the retrieved keys do not verify is refused", "[jwv][JWV-N-406][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  fixture.endpoint.hold();
  const EndpointRelease release(fixture.endpoint);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
  const ResumeLog resumes;

  // Two requests wait for the same retrieval; neither token is signed by a served key.
  const std::optional<DeferrableCall> first = callDeferrable(server, bearerRequest(unknownKeyToken(), 70), resumes);
  const std::optional<DeferrableCall> second = callDeferrable(server, bearerRequest(unknownKeyToken(), 71), resumes);
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  REQUIRE_FALSE(first->response.has_value());
  REQUIRE_FALSE(second->response.has_value());

  fixture.endpoint.release();
  REQUIRE(resumes.await(2U));
  for (std::size_t index = 0; index < 2U; ++index)
  {
    const mcp_http::ServerResponse response = resumes.run(index);
    REQUIRE(response.statusCode == 401);
    REQUIRE(contains(challengeOf(response), "error=\"invalid_token\""));
  }
  REQUIRE(log->calls() == 0U);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV deferred request is refused when the key endpoint is down", "[jwv][JWV-N-407][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  fixture.endpoint.setDown(true);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
  const ResumeLog resumes;

  const std::optional<DeferrableCall> call = callDeferrable(server, bearerRequest(rsaToken(), 72), resumes);
  REQUIRE(call.has_value());
  REQUIRE_FALSE(call->response.has_value());
  REQUIRE(resumes.await(1U));
  const mcp_http::ServerResponse response = resumes.run(0U);
  REQUIRE(response.statusCode == 401);
  REQUIRE(contains(challengeOf(response), "error=\"invalid_token\""));
  REQUIRE(log->calls() == 0U);
}

TEST_CASE("JWV verification task the executor drops, and a verifier that throws, refuse the request", "[jwv][JWV-N-408][JWV-12]")
{
  auto log = std::make_shared<HandlerLog>();
  const ResumeLog resumes;

  // An executor that discards its tasks: the request is handed back at once and refused.
  const auto verifier = std::make_shared<ApplicationVerifier>("application-token");
  mcp::auth::OAuthServerAuthorizationOptions dropping = authorizationOptions(verifier);
  dropping.tokenVerificationExecutor = [](const std::function<void()> & /*task*/) -> void {};
  const std::shared_ptr<mcp_http::StreamableHttpServer> droppingServer = sharedServerWith(std::move(dropping), log);
  const std::optional<DeferrableCall> dropped = callDeferrable(droppingServer, bearerRequest(std::string("application-token"), 73), resumes);
  REQUIRE(dropped.has_value());
  REQUIRE_FALSE(dropped->response.has_value());
  REQUIRE(resumes.await(1U));
  REQUIRE(resumes.run(0U).statusCode == 401);
  REQUIRE(verifier->received().empty());

  // A verifier that throws before it starts refuses the request without deferring it.
  const std::shared_ptr<mcp_http::StreamableHttpServer> throwingServer = sharedServerWith(authorizationOptions(std::make_shared<SlowApplicationVerifier>(true)), log);
  const std::optional<DeferrableCall> thrown = callDeferrable(throwingServer, bearerRequest(std::string("opaque"), 74), resumes);
  REQUIRE(thrown.has_value());
  REQUIRE(thrown->response.has_value());
  REQUIRE(thrown->response->statusCode == 401);
  REQUIRE(resumes.count() == 1U);
  REQUIRE(log->calls() == 0U);
}

TEST_CASE("JWV request without a token, or with a malformed one, is refused without waiting for keys", "[jwv][JWV-N-409][JWV-12]")
{
  VerifierFixture fixture;
  fixture.build();
  fixture.endpoint.hold();
  const EndpointRelease release(fixture.endpoint);
  auto log = std::make_shared<HandlerLog>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
  const ResumeLog resumes;

  for (const std::optional<std::string> &credentials : {std::optional<std::string> {}, std::optional<std::string> {"not.a.jwt"}, std::optional<std::string> {"a.b"}})
  {
    const std::optional<DeferrableCall> call = callDeferrable(server, bearerRequest(credentials, 75), resumes);
    REQUIRE(call.has_value());
    REQUIRE(call->response.has_value());
    REQUIRE(call->response->statusCode == 401);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 0U);
  REQUIRE(resumes.count() == 0U);
  REQUIRE(log->calls() == 0U);
}

TEST_CASE("JWV request that finds a key set past its refresh interval follows the cache's refresh rule", "[jwv][JWV-P-411][JWV-12]")
{
  // Without a refresh executor the set is refreshed before it is used: the request waits
  // for the refresh, parked, and a key withdrawn meanwhile is refused.
  {
    VerifierFixture fixture;
    fixture.build();
    auto log = std::make_shared<HandlerLog>();
    const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
    const ResumeLog resumes;
    REQUIRE(callDeferrable(server, bearerRequest(rsaToken(), 80), resumes).has_value());
    REQUIRE(resumes.await(1U));
    REQUIRE(resumes.run(0U).statusCode == 200);

    fixture.endpoint.serve(jwks({ecKey().publicJwk(std::string(kEcKeyId))}));
    fixture.clocks.advance(std::chrono::seconds(600));
    const std::optional<DeferrableCall> stale = callDeferrable(server, bearerRequest(rsaToken(), 81), resumes);
    REQUIRE(stale.has_value());
    REQUIRE_FALSE(stale->response.has_value());
    REQUIRE(resumes.await(2U));
    REQUIRE(resumes.run(1U).statusCode == 401);
    REQUIRE(fixture.endpoint.fetchCount() == 2U);
  }

  // With one, a key that is still cached answers at once and the refresh runs behind it.
  {
    ThreadExecutor refresher;
    VerifierFixture fixture;
    fixture.cacheOptions.refreshExecutor = refresher.function();
    fixture.build();
    auto log = std::make_shared<HandlerLog>();
    const std::shared_ptr<mcp_http::StreamableHttpServer> server = sharedServerWith(authorizationOptions(fixture.verifier), log);
    const ResumeLog resumes;
    REQUIRE(callDeferrable(server, bearerRequest(rsaToken(), 82), resumes).has_value());
    REQUIRE(resumes.await(1U));
    REQUIRE(resumes.run(0U).statusCode == 200);

    fixture.clocks.advance(std::chrono::seconds(600));
    const std::optional<DeferrableCall> stale = callDeferrable(server, bearerRequest(rsaToken(), 83), resumes);
    REQUIRE(stale.has_value());
    REQUIRE(stale->response.has_value());
    REQUIRE(stale->response->statusCode == 200);
    refresher.join();
    REQUIRE(fixture.endpoint.fetchCount() == 2U);
    REQUIRE(resumes.count() == 1U);
  }
}

TEST_CASE("JWV verification still waiting when its verifier is destroyed completes once and never owns the key cache", "[jwv][JWV-P-412][JWV-12]")
{
  // Reports the thread on which the cache lets go of its refresh executor, which is the
  // thread that destroys the cache.
  struct Probe
  {
    std::promise<std::thread::id> destroyedOn;
    Probe() = default;
    Probe(const Probe &) = delete;
    Probe(Probe &&) = delete;
    auto operator=(const Probe &) -> Probe & = delete;
    auto operator=(Probe &&) -> Probe & = delete;
    ~Probe() { destroyedOn.set_value(std::this_thread::get_id()); }
  };
  struct Completions
  {
    std::mutex mutex;
    std::vector<std::optional<mcp::auth::OAuthTokenVerificationResult>> results;
  };

  ThreadExecutor refresher;
  VerifierFixture fixture;
  auto probe = std::make_shared<Probe>();
  std::future<std::thread::id> cacheDestroyedOn = probe->destroyedOn.get_future();
  fixture.cacheOptions.refreshExecutor = [probe, run = refresher.function()](std::function<void()> task) -> void { run(std::move(task)); };
  probe.reset();
  fixture.build();
  // The verifier now owns the only reference to the cache, and the cache the only probe.
  fixture.cacheOptions.refreshExecutor = nullptr;
  fixture.options.keys.reset();
  fixture.endpoint.hold();
  const EndpointRelease release(fixture.endpoint);

  auto completions = std::make_shared<Completions>();
  mcp::auth::OAuthTokenVerificationRequest request;
  request.bearerToken = rsaToken();
  request.expectedAudience = std::string(kAudience);
  const std::optional<mcp::auth::OAuthTokenVerificationResult> immediate =
    fixture.verifier->verifyTokenAsync(request,
                                       [completions](std::optional<mcp::auth::OAuthTokenVerificationResult> result) -> void
                                       {
                                         const std::scoped_lock lock(completions->mutex);
                                         completions->results.push_back(std::move(result));
                                       });
  REQUIRE_FALSE(immediate.has_value());
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  // The waiting verification must not keep the cache: it would end up destroying the cache,
  // and with it the refresh executor, on the executor's own thread.
  fixture.verifier.reset();
  REQUIRE(cacheDestroyedOn.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(cacheDestroyedOn.get() == std::this_thread::get_id());

  fixture.endpoint.release();
  refresher.join();
  const std::scoped_lock lock(completions->mutex);
  REQUIRE(completions->results.size() == 1U);
  REQUIRE(completions->results.front().has_value());
  REQUIRE(completions->results.front()->status == mcp::auth::OAuthTokenVerificationStatus::kValid);
}

// On the runner's request form, a request whose asynchronous verification had to wait comes back
// in a second pass on the handler executor. When its handler defers, the pass defers the request
// again instead of waiting for the handler's answer on that thread: with a single handler thread,
// another request is answered while the handler still holds its answer.
TEST_CASE("JWV second pass after an asynchronous verification does not hold the only handler thread while its handler defers", "[jwv][JWV-12]")
{
  mcp::runtime::RuntimeOptions oneHandlerThread;
  oneHandlerThread.handlerThreads = 1U;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(oneHandlerThread);
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(std::make_shared<SlowApplicationVerifier>(false));
  const auto server = std::make_shared<mcp_http::StreamableHttpServer>(options);
  const KeptRequest kept;
  server->setDeferrableRequestHandler(kept.handler());

  std::future<unsigned> deferred;
  std::future<unsigned> other;
  mcp_http::HttpServerOptions runtimeOptions;
  runtimeOptions.endpoint.bindAddress = "127.0.0.1";
  runtimeOptions.endpoint.bindLocalhostOnly = true;
  runtimeOptions.endpoint.port = 0;
  runtimeOptions.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(runtimeOptions);
  cm_support::installRunnerForm(httpRuntime, server);
  httpRuntime.start();
  const std::uint16_t port = httpRuntime.localPort();

  const std::string body = bearerRequest(std::nullopt, 91).body;
  deferred = std::async(std::launch::async, [port, body]() -> unsigned { return httpExchange(port, boost::beast::http::verb::post, "/mcp", std::string("opaque"), body); });
  // The second pass ran the handler, which deferred the request.
  REQUIRE(kept.awaitDeferred());

  // Dispatched to the only handler thread, and refused there for its missing token.
  other = std::async(std::launch::async, [port, body]() -> unsigned { return httpExchange(port, boost::beast::http::verb::post, "/mcp", std::nullopt, body); });
  const bool otherAnsweredWhileDeferred = other.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
  kept.answer();

  REQUIRE(deferred.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  REQUIRE(deferred.get() == 200U);
  REQUIRE(other.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  REQUIRE(other.get() == 401U);
  REQUIRE(otherAnsweredWhileDeferred);
  httpRuntime.stop();
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

// The JWT verifier behind the Streamable HTTP server: JWV-01 (opt-in), JWV-07 (insufficient_scope
// challenge), JWV-08 (invalid_token challenge, fail closed) and JWV-12 (verification and key
// retrieval on the verification executor, not the I/O thread) of plan section 6.8.

#include <atomic>
#include <chrono>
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

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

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

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

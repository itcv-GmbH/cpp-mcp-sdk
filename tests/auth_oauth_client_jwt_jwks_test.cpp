// JWV-09 (JWKS retrieval, cache, refetch throttle, outage rule) of plan section 6.8, plus the
// cache side of JWV-12 (where retrievals run).

#include <algorithm>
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
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/discovery_header.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/transport/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::VerificationFailure;
using std::chrono::seconds;

/// Answers per URL, for redirect scenarios. Shared state, copied into the fetcher.
class RoutingEndpoint
{
public:
  struct Route
  {
    std::uint16_t status = 200;
    std::vector<mcp::auth::DiscoveryHeader> headers;
    std::string body;
  };

  struct State
  {
    std::mutex mutex;
    std::map<std::string, Route> routes;
    std::vector<std::string> urls;
  };

  RoutingEndpoint()
    : state_(std::make_shared<State>())
  {
  }

  auto route(std::string url, Route answer) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->routes[std::move(url)] = std::move(answer);
  }

  [[nodiscard]] auto fetcher() const -> mcp::auth::DiscoveryHttpFetcher
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
    {
      const std::scoped_lock lock(state->mutex);
      state->urls.push_back(request.url);
      const auto found = state->routes.find(request.url);
      mcp::auth::DiscoveryHttpResponse response;
      if (found == state->routes.end())
      {
        response.statusCode = 404;
        return response;
      }

      response.statusCode = found->second.status;
      response.headers = found->second.headers;
      response.body = found->second.body;
      return response;
    };
  }

  [[nodiscard]] auto urls() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->urls;
  }

private:
  std::shared_ptr<State> state_;
};

auto redirectTo(std::string location) -> RoutingEndpoint::Route
{
  RoutingEndpoint::Route route;
  route.status = 302;
  route.headers.push_back(mcp::auth::DiscoveryHeader {"Location", std::move(location)});
  return route;
}

auto serving(std::string body) -> RoutingEndpoint::Route
{
  RoutingEndpoint::Route route;
  route.body = std::move(body);
  return route;
}

auto rotatedToken() -> std::string
{
  return token(header(secondRsaKey(), "rsa-2"), claims(), secondRsaKey());
}

auto requireConstructionRefused(const jwt::JwksCacheOptions &options) -> void
{
  REQUIRE_THROWS_AS(jwt::JwksCache(options), std::invalid_argument);
}

/// Runs `operation` on its own thread and waits at most `limit`. True when it finished; a
/// thread still blocked after `limit` is left behind so the failure is reported, not hung.
auto finishesWithin(std::function<void()> operation, std::chrono::milliseconds limit) -> bool
{
  auto done = std::make_shared<std::promise<void>>();
  std::future<void> finished = done->get_future();
  std::thread worker(
    [done, work = std::move(operation)]() -> void
    {
      work();
      done->set_value();
    });

  if (finished.wait_for(limit) != std::future_status::ready)
  {
    worker.detach();
    return false;
  }

  worker.join();
  return true;
}

/// Verifies `tokenText` on another thread; std::nullopt when it did not finish within five
/// seconds.
auto verifyWithin(const std::shared_ptr<jwt::AccessTokenVerifier> &verifier, const std::string &tokenText) -> std::optional<jwt::VerificationOutcome>
{
  auto outcome = std::make_shared<jwt::VerificationOutcome>();
  if (!finishesWithin([verifier, outcome, tokenText]() -> void { *outcome = verifier->verify(tokenText, kAudience, {}); }, std::chrono::seconds(5)))
  {
    return std::nullopt;
  }

  return *outcome;
}

/// A loopback HTTP peer that accepts one connection, reads the request head, writes `answer`
/// and then keeps the connection open without sending anything more. Later connections wait
/// in the kernel backlog unanswered. awaitRequest() reports when the request head was read.
class StallingLoopbackServer
{
public:
  explicit StallingLoopbackServer(std::string answer)
    : acceptor_(io_, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , socket_(io_)
  {
    worker_ = std::thread(
      [this, reply = std::move(answer)]() -> void
      {
        boost::system::error_code error;
        acceptor_.accept(socket_, error);
        accepted_ = true;
        if (error)
        {
          return;
        }

        boost::asio::streambuf head;
        boost::asio::read_until(socket_, head, "\r\n\r\n", error);
        if (error)
        {
          return;
        }

        requestRead_.set_value();
        if (!reply.empty())
        {
          boost::asio::write(socket_, boost::asio::buffer(reply), error);
        }
      });
  }

  StallingLoopbackServer(const StallingLoopbackServer &) = delete;
  StallingLoopbackServer(StallingLoopbackServer &&) = delete;
  auto operator=(const StallingLoopbackServer &) -> StallingLoopbackServer & = delete;
  auto operator=(StallingLoopbackServer &&) -> StallingLoopbackServer & = delete;

  ~StallingLoopbackServer()
  {
    if (!accepted_)
    {
      // Unblock the pending accept with a connection of our own.
      boost::system::error_code error;
      boost::asio::ip::tcp::socket poke(io_);
      poke.connect(acceptor_.local_endpoint(), error);
    }

    boost::system::error_code error;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, error);
    worker_.join();
  }

  [[nodiscard]] auto uri() const -> std::string { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()) + "/jwks"; }

  /// Waits (at most five seconds) until the peer has read the head of the first request.
  [[nodiscard]] auto awaitRequest() const -> bool { return requestReadFuture_.wait_for(std::chrono::seconds(5)) == std::future_status::ready; }

private:
  boost::asio::io_context io_;
  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::ip::tcp::socket socket_;
  std::atomic<bool> accepted_ {false};
  std::promise<void> requestRead_;
  std::future<void> requestReadFuture_ = requestRead_.get_future();
  std::thread worker_;
};

/// The cache wired to the SDK's own fetcher for a plain-HTTP loopback jwks_uri.
auto builtInLoopbackFetcher(VerifierFixture &fixture, std::string uri) -> void
{
  fixture.cacheOptions.jwksUri = std::move(uri);
  fixture.cacheOptions.httpFetcher = {};
  fixture.cacheOptions.dnsResolver = {};
  fixture.cacheOptions.securityPolicy.allowLoopbackHttp = true;
}

}  // namespace

// ------------------------------------------------------------------------------ positive, JWV-09

TEST_CASE("JWV retrieves the JWKS once from the configured HTTPS URI and serves later tokens from cache", "[jwv][JWV-P-300][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  requireAccepted(fixture.verify(ecToken()));
  fixture.clocks.advance(seconds(599));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV picks up a rotated signing key with exactly one refetch", "[jwv][JWV-P-301][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);

  // The authorization server starts signing with a new key and publishes both.
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.clocks.advance(seconds(31));
  requireAccepted(fixture.verify(rotatedToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);

  // A still-valid token signed with the old key keeps verifying, without another fetch.
  requireAccepted(fixture.verify(rsaToken()));
  requireAccepted(fixture.verify(rotatedToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refreshes the key set once the refresh interval has passed", "[jwv][JWV-P-302][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(599));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  fixture.clocks.advance(seconds(1));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV keeps verifying with cached keys while the JWKS endpoint is down within the maximum age", "[jwv][JWV-P-303][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(700));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
  fixture.clocks.advance(seconds(2800));
  requireAccepted(fixture.verify(ecToken()));
}

TEST_CASE("JWV verifies again once the JWKS endpoint recovers after the maximum age", "[jwv][JWV-P-304][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(3600));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetExpired);
  fixture.endpoint.setDown(false);
  fixture.clocks.advance(seconds(30));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV follows a same-origin redirect under the discovery policy", "[jwv][JWV-P-305][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("/keys/current"));
  routes.route("https://as.example.com/keys/current", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri), "https://as.example.com/keys/current"});
}

TEST_CASE("JWV shares one in-flight retrieval between concurrent lookups of a new key", "[jwv][JWV-P-306][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.endpoint.setDelay(std::chrono::milliseconds(200));
  fixture.clocks.advance(seconds(31));

  const std::string tokenText = rotatedToken();
  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  auto outcomes = std::make_shared<std::vector<jwt::VerificationOutcome>>(8U);
  std::vector<std::thread> workers;
  for (std::size_t index = 0; index < outcomes->size(); ++index)
  {
    workers.emplace_back([verifier, outcomes, index, tokenText]() -> void { (*outcomes)[index] = verifier->verify(tokenText, kAudience, {}); });
  }

  for (std::thread &worker : workers)
  {
    worker.join();
  }

  for (const jwt::VerificationOutcome &outcome : *outcomes)
  {
    requireAccepted(outcome);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV uses a JWK's n and e and ignores its x5c chain", "[jwv][JWV-P-307][JWV-09]")
{
  VerifierFixture fixture;
  JsonValue jwk = rsaKey().publicJwk(std::string(kRsaKeyId));
  jwk["x5c"] = JsonValue::array();
  jwk["x5c"].push_back("MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAnot-a-certificate");
  jwk["x5t"] = "not-a-thumbprint";
  fixture.endpoint.serve(jwks({jwk}));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV retrieves keys on the thread that calls verify", "[jwv][JWV-P-308][JWV-12]")
{
  // Also when a thread of the runtime's blocking executor is free.
  mcp::runtime::RuntimeOptions oneBlockingThread;
  oneBlockingThread.blockingThreads = 1U;
  VerifierFixture fixture;
  fixture.cacheOptions.runtime = mcp::runtime::Runtime::create(oneBlockingThread);
  fixture.build();
  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  const std::string tokenText = rsaToken();
  auto outcome = std::make_shared<std::optional<jwt::VerificationOutcome>>();
  auto callerThread = std::make_shared<std::thread::id>();
  std::thread caller(
    [verifier, outcome, callerThread, tokenText]() -> void
    {
      *callerThread = std::this_thread::get_id();
      *outcome = verifier->verify(tokenText, kAudience, {});
    });
  caller.join();

  requireAccepted(**outcome);
  REQUIRE(fixture.endpoint.threads() == std::vector<std::thread::id> {*callerThread});
}

namespace
{

/// Occupies every thread of a runtime's blocking executor until release() or destruction, so
/// that a task queued there cannot start meanwhile.
class HeldBlockingThreads
{
public:
  HeldBlockingThreads(const std::shared_ptr<mcp::runtime::Runtime> &runtime, std::size_t threads)
  {
    for (std::size_t index = 0; index < threads; ++index)
    {
      auto entered = std::make_shared<std::promise<void>>();
      entered_.push_back(entered->get_future());
      boost::asio::post(runtime->blockingExecutor(),
                        [entered, released = released_]() -> void
                        {
                          entered->set_value();
                          released.wait();
                        });
    }
  }

  HeldBlockingThreads(const HeldBlockingThreads &) = delete;
  HeldBlockingThreads(HeldBlockingThreads &&) = delete;
  auto operator=(const HeldBlockingThreads &) -> HeldBlockingThreads & = delete;
  auto operator=(HeldBlockingThreads &&) -> HeldBlockingThreads & = delete;
  ~HeldBlockingThreads() { release(); }

  /// Waits (at most five seconds) until every thread is held.
  [[nodiscard]] auto awaitHeld() -> bool
  {
    for (std::future<void> &entered : entered_)
    {
      if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
      {
        return false;
      }
    }

    return true;
  }

  auto release() -> void
  {
    if (!open_)
    {
      open_ = true;
      release_.set_value();
    }
  }

private:
  std::promise<void> release_;
  std::shared_future<void> released_ = release_.get_future().share();
  std::vector<std::future<void>> entered_;
  bool open_ = false;
};

}  // namespace

TEST_CASE("JWV lookups on every thread of the runtime's blocking executor get the keys without waiting for a free thread", "[jwv][JWV-12]")
{
  static constexpr std::size_t kThreads = 4U;
  constexpr std::chrono::milliseconds kFetchTimeout {4000};
  mcp::transport::http::HttpServerOptions serverOptions;
  serverOptions.endpoint.path = "/jwks";
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.bindLocalhostOnly = true;
  serverOptions.endpoint.port = 0;
  mcp::transport::http::HttpServerRuntime server(serverOptions);
  auto requests = std::make_shared<std::atomic<int>>(0);
  server.setRequestHandler(
    [requests, document = defaultJwks()](const mcp::transport::http::ServerRequest & /*request*/) -> mcp::transport::http::ServerResponse
    {
      requests->fetch_add(1);
      mcp::transport::http::ServerResponse response;
      response.statusCode = 200;
      response.body = document;
      return response;
    });
  server.start();

  mcp::runtime::RuntimeOptions pool;
  pool.blockingThreads = kThreads;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(pool);
  jwt::JwksCacheOptions options;
  options.jwksUri = "http://127.0.0.1:" + std::to_string(server.localPort()) + "/jwks";
  options.securityPolicy.allowLoopbackHttp = true;
  options.fetchTimeout = kFetchTimeout;
  options.runtime = runtime;
  const auto cache = std::make_shared<const jwt::JwksCache>(options);

  // A lookup starts only once every blocking thread runs one of these tasks: no thread of the
  // pool is free for a retrieval queued there.
  struct Rendezvous
  {
    std::mutex mutex;
    std::condition_variable arrivals;
    std::size_t arrived = 0;
  };
  const auto rendezvous = std::make_shared<Rendezvous>();
  const auto started = std::chrono::steady_clock::now();
  std::vector<std::future<jwt::KeyResolution>> answers;
  for (std::size_t index = 0; index < kThreads; ++index)
  {
    auto answer = std::make_shared<std::promise<jwt::KeyResolution>>();
    answers.push_back(answer->get_future());
    boost::asio::post(runtime->blockingExecutor(),
                      [rendezvous, keys = cache, answer]() mutable -> void
                      {
                        {
                          std::unique_lock<std::mutex> lock(rendezvous->mutex);
                          ++rendezvous->arrived;
                          rendezvous->arrivals.notify_all();
                          rendezvous->arrivals.wait(lock, [&rendezvous]() -> bool { return rendezvous->arrived == kThreads; });
                        }

                        jwt::KeyResolution resolution = keys->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U);
                        // The case's own handles outlive this one: the runtime is never released on its own thread.
                        keys.reset();
                        answer->set_value(std::move(resolution));
                      });
  }

  for (std::future<jwt::KeyResolution> &answer : answers)
  {
    REQUIRE(answer.wait_for(kFetchTimeout + std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(answer.get().status == jwt::KeyResolutionStatus::kFound);
  }

  REQUIRE(std::chrono::steady_clock::now() - started < kFetchTimeout);
  server.stop();
  REQUIRE(requests->load() == 1);
}

TEST_CASE("JWV lookup runs a retrieval that an asynchronous lookup queued on a blocking executor without a free thread", "[jwv][JWV-12]")
{
  mcp::runtime::RuntimeOptions oneBlockingThread;
  oneBlockingThread.blockingThreads = 1U;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(oneBlockingThread);
  HeldBlockingThreads held(runtime, 1U);
  REQUIRE(held.awaitHeld());

  VerifierFixture fixture;
  fixture.cacheOptions.runtime = runtime;
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(3);
  const jwt::JwksCache cache(fixture.cacheOptions);
  const auto callbackAnswer = std::make_shared<std::promise<jwt::KeyResolution>>();
  std::future<jwt::KeyResolution> asyncAnswer = callbackAnswer->get_future();
  const auto onWait = [callbackAnswer]() -> jwt::KeyResolutionCallback
  { return [callbackAnswer](jwt::KeyResolution resolution) -> void { callbackAnswer->set_value(std::move(resolution)); }; };
  REQUIRE_FALSE(cache.resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, onWait).has_value());
  REQUIRE(fixture.endpoint.fetchCount() == 0U);

  // The only blocking thread is still held: this lookup runs the queued retrieval itself.
  const jwt::KeyResolution direct = cache.resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U);
  REQUIRE(direct.status == jwt::KeyResolutionStatus::kFound);
  REQUIRE(fixture.endpoint.threads() == std::vector<std::thread::id> {std::this_thread::get_id()});
  REQUIRE(asyncAnswer.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
  REQUIRE(asyncAnswer.get().status == jwt::KeyResolutionStatus::kFound);

  // The queued task, run once the thread is free, finds the retrieval taken and fetches nothing.
  held.release();
  const auto drained = std::make_shared<std::promise<void>>();
  std::future<void> queueDrained = drained->get_future();
  boost::asio::post(runtime->blockingExecutor(), [drained]() -> void { drained->set_value(); });
  REQUIRE(queueDrained.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV answers an asynchronous lookup at once when a lookup runs its retrieval before it is handed over", "[jwv][JWV-12]")
{
  mcp::runtime::RuntimeOptions oneBlockingThread;
  oneBlockingThread.blockingThreads = 1U;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(oneBlockingThread);
  HeldBlockingThreads held(runtime, 1U);
  REQUIRE(held.awaitHeld());

  VerifierFixture fixture;
  fixture.cacheOptions.runtime = runtime;
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(3);
  const jwt::JwksCache cache(fixture.cacheOptions);
  const auto direct = std::make_shared<std::optional<jwt::KeyResolution>>();
  const auto callbackAnswer = std::make_shared<std::promise<jwt::KeyResolution>>();
  std::future<jwt::KeyResolution> asyncAnswer = callbackAnswer->get_future();
  // onWait runs once the asynchronous lookup has begun the retrieval and before it hands the
  // retrieval over: the resolve() call made there runs it to its end.
  const auto onWait = [&cache, direct, callbackAnswer]() -> jwt::KeyResolutionCallback
  {
    *direct = cache.resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U);
    return [callbackAnswer](jwt::KeyResolution resolution) -> void { callbackAnswer->set_value(std::move(resolution)); };
  };
  REQUIRE_FALSE(cache.resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, onWait).has_value());
  REQUIRE(direct->has_value());
  REQUIRE((*direct)->status == jwt::KeyResolutionStatus::kFound);
  REQUIRE(asyncAnswer.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
  REQUIRE(asyncAnswer.get().status == jwt::KeyResolutionStatus::kFound);

  held.release();
  const auto drained = std::make_shared<std::promise<void>>();
  std::future<void> queueDrained = drained->get_future();
  boost::asio::post(runtime->blockingExecutor(), [drained]() -> void { drained->set_value(); });
  REQUIRE(queueDrained.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

namespace
{

/// Records the answers of resolveAsync() callbacks by index: how often each ran, with which
/// status and on which thread. Shared state, copied into the callbacks.
class CallbackAnswers
{
public:
  struct Answer
  {
    int calls = 0;
    jwt::KeyResolutionStatus status = jwt::KeyResolutionStatus::kUnavailable;
    std::thread::id thread;
  };

  explicit CallbackAnswers(std::size_t count)
    : state_(std::make_shared<State>())
  {
    state_->answers.resize(count);
  }

  /// The onWait of the lookup whose answer is recorded at @p index.
  [[nodiscard]] auto onWait(std::size_t index) const -> std::function<jwt::KeyResolutionCallback()>
  {
    const std::shared_ptr<State> state = state_;
    return [state, index]() -> jwt::KeyResolutionCallback
    {
      return [state, index](jwt::KeyResolution resolution) -> void
      {
        {
          const std::scoped_lock lock(state->mutex);
          Answer &answer = state->answers.at(index);
          ++answer.calls;
          answer.status = resolution.status;
          answer.thread = std::this_thread::get_id();
        }
        state->answered.notify_all();
      };
    };
  }

  /// Waits (at most five seconds) until every callback has run.
  [[nodiscard]] auto awaitAll() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->answered.wait_for(lock,
                                     std::chrono::seconds(5),
                                     [this]() -> bool
                                     { return std::all_of(state_->answers.begin(), state_->answers.end(), [](const Answer &answer) -> bool { return answer.calls > 0; }); });
  }

  [[nodiscard]] auto answers() const -> std::vector<Answer>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->answers;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable answered;
    std::vector<Answer> answers;
  };

  std::shared_ptr<State> state_;
};

/// Waits (at most five seconds) until the tasks queued on @p runtime's blocking executor so far have run.
[[nodiscard]] auto drainBlockingExecutor(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> bool
{
  const auto drained = std::make_shared<std::promise<void>>();
  std::future<void> queueDrained = drained->get_future();
  boost::asio::post(runtime->blockingExecutor(), [drained]() -> void { drained->set_value(); });
  return queueDrained.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
}

}  // namespace

TEST_CASE("JWV answers waiting asynchronous lookups once at the fetch timeout while a lookup runs the retrieval past it", "[jwv][JWV-12]")
{
  constexpr std::size_t kCallbacks = 3U;
  mcp::runtime::RuntimeOptions oneBlockingThread;
  oneBlockingThread.blockingThreads = 1U;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(oneBlockingThread);
  HeldBlockingThreads held(runtime, 1U);
  REQUIRE(held.awaitHeld());

  VerifierFixture fixture;
  fixture.cacheOptions.runtime = runtime;
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(500);
  fixture.endpoint.hold();
  const jwt::JwksCache cache(fixture.cacheOptions);
  const CallbackAnswers callbacks(kCallbacks);
  // The first of these lookups begins the retrieval and queues it on the held blocking thread.
  for (std::size_t index = 0; index < kCallbacks; ++index)
  {
    REQUIRE_FALSE(cache.resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, callbacks.onWait(index)).has_value());
  }

  std::future<jwt::KeyResolution> running;
  // Destroyed before `running`, which waits for its thread: a failed check cannot leave the fetch stalled.
  const EndpointRelease release(fixture.endpoint);
  // This lookup takes the queued retrieval and runs it on its own thread, where the fetch stalls.
  running = std::async(std::launch::async, [&cache]() -> jwt::KeyResolution { return cache.resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U); });
  REQUIRE(fixture.endpoint.awaitFetches(1U));
  const std::thread::id fetchThread = fixture.endpoint.threads().front();

  // The fetch timeout passes while the fetch still runs: each callback is answered once, as
  // during an outage with nothing cached, and not on the thread that runs the retrieval.
  REQUIRE(callbacks.awaitAll());
  REQUIRE(running.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
  for (const CallbackAnswers::Answer &answer : callbacks.answers())
  {
    REQUIRE(answer.calls == 1);
    REQUIRE(answer.status == jwt::KeyResolutionStatus::kUnavailable);
    REQUIRE(answer.thread != fetchThread);
  }

  // The retrieval ends: the lookup that ran it gets the key, and no callback is answered again.
  fixture.endpoint.release();
  REQUIRE(running.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(running.get().status == jwt::KeyResolutionStatus::kFound);
  for (const CallbackAnswers::Answer &answer : callbacks.answers())
  {
    REQUIRE(answer.calls == 1);
  }

  // The queued task, run once the thread is free, finds the retrieval taken and fetches nothing.
  held.release();
  REQUIRE(drainBlockingExecutor(runtime));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV destroyed while a lookup runs a retrieval returns a blocked lookup at once and answers waiting asynchronous lookups once when it ends", "[jwv][JWV-12]")
{
  constexpr std::size_t kCallbacks = 3U;
  mcp::runtime::RuntimeOptions oneBlockingThread;
  oneBlockingThread.blockingThreads = 1U;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(oneBlockingThread);
  HeldBlockingThreads held(runtime, 1U);
  REQUIRE(held.awaitHeld());

  VerifierFixture fixture;
  fixture.cacheOptions.runtime = runtime;
  // No deadline passes during the case: only the retrieval's end answers the callbacks.
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(60);
  // Once armed, reports the next clock reading: a lookup's first step after it holds what it uses.
  struct ClockReading
  {
    std::atomic<bool> armed {false};
    std::promise<void> taken;
  };
  const auto reading = std::make_shared<ClockReading>();
  fixture.cacheOptions.clock = [reading, steady = fixture.clocks.steady()]() -> std::chrono::steady_clock::time_point
  {
    if (reading->armed.exchange(false))
    {
      reading->taken.set_value();
    }
    return steady();
  };
  fixture.endpoint.hold();
  auto cache = std::make_unique<const jwt::JwksCache>(fixture.cacheOptions);
  const jwt::JwksCache *const keys = cache.get();
  const CallbackAnswers callbacks(kCallbacks);
  // The first of these lookups begins the retrieval and queues it on the held blocking thread.
  for (std::size_t index = 0; index < kCallbacks; ++index)
  {
    REQUIRE_FALSE(keys->resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, callbacks.onWait(index)).has_value());
  }

  std::future<jwt::KeyResolution> running;
  std::future<jwt::KeyResolution> blocked;
  // Destroyed before the futures, which wait for their threads: a failed check cannot leave the fetch stalled.
  const EndpointRelease release(fixture.endpoint);
  // This lookup takes the queued retrieval and runs it on its own thread, where the fetch stalls.
  running = std::async(std::launch::async, [keys]() -> jwt::KeyResolution { return keys->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U); });
  REQUIRE(fixture.endpoint.awaitFetches(1U));
  const std::thread::id fetchThread = fixture.endpoint.threads().front();

  // A second lookup waits for that retrieval; the cache is destroyed once it has begun. Nothing
  // else reads the clock meanwhile: the fetch stalls and the queued task cannot start.
  std::future<void> secondBegun = reading->taken.get_future();
  reading->armed.store(true);
  blocked = std::async(std::launch::async, [keys]() -> jwt::KeyResolution { return keys->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U); });
  REQUIRE(secondBegun.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  cache.reset();

  // The blocked lookup returns as unavailable while the retrieval still runs; the callbacks stay
  // with the retrieval.
  REQUIRE(blocked.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(blocked.get().status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(running.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
  for (const CallbackAnswers::Answer &answer : callbacks.answers())
  {
    REQUIRE(answer.calls == 0);
  }

  // The custom fetcher is not interrupted. When the retrieval ends, the lookup that ran it
  // returns and each callback is answered once, on that lookup's thread.
  fixture.endpoint.release();
  REQUIRE(running.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  REQUIRE(running.get().status == jwt::KeyResolutionStatus::kFound);
  for (const CallbackAnswers::Answer &answer : callbacks.answers())
  {
    REQUIRE(answer.calls == 1);
    REQUIRE(answer.status == jwt::KeyResolutionStatus::kFound);
    REQUIRE(answer.thread == fetchThread);
  }

  // The queued task, run once the thread is free, finds the retrieval taken and fetches nothing.
  held.release();
  REQUIRE(drainBlockingExecutor(runtime));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

// ------------------------------------------------------------------------------ negative, JWV-09

TEST_CASE("JWV refetches at most once per interval for unknown kids", "[jwv][JWV-N-300][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(31));
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-a"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);

  fixture.clocks.advance(seconds(10));
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-b"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  requireRefused(fixture.verify(token(header(rsaKey(), "rotated-a"), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses an uncached kid while the JWKS endpoint is down", "[jwv][JWV-N-301][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(31));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses every token once the cached set exceeds the maximum age during an outage", "[jwv][JWV-N-302][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(3599));
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(1));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetExpired);
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kKeySetExpired);
}

TEST_CASE("JWV refuses every token while the JWKS endpoint is down and nothing is cached", "[jwv][JWV-N-303][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.setDown(true);
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kKeySetUnavailable);
  // Retries are spaced by the minimum fetch interval.
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
  fixture.clocks.advance(seconds(30));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV refuses a plain-HTTP or non-HTTP jwks_uri before any fetch", "[jwv][JWV-N-304][JWV-09]")
{
  VerifierFixture fixture;
  for (const std::string_view uri : {std::string_view("http://as.example.com/jwks"),
                                     std::string_view("ftp://as.example.com/jwks"),
                                     std::string_view("file:///etc/passwd"),
                                     std::string_view("/jwks"),
                                     std::string_view("")})
  {
    CAPTURE(uri);
    jwt::JwksCacheOptions options = fixture.cacheOptions;
    options.jwksUri = std::string(uri);
    requireConstructionRefused(options);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a redirect from HTTPS to HTTP without contacting the target", "[jwv][JWV-N-305][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("http://as.example.com/jwks"));
  routes.route("http://as.example.com/jwks", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV refuses a cross-origin redirect without contacting the target", "[jwv][JWV-N-306][JWV-09]")
{
  VerifierFixture fixture;
  RoutingEndpoint routes;
  routes.route(std::string(kJwksUri), redirectTo("https://keys.attacker.example/jwks"));
  routes.route("https://keys.attacker.example/jwks", serving(defaultJwks()));
  fixture.cacheOptions.httpFetcher = routes.fetcher();
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(routes.urls() == std::vector<std::string> {std::string(kJwksUri)});
}

TEST_CASE("JWV refuses a JWKS response above the size limit", "[jwv][JWV-N-307][JWV-09]")
{
  VerifierFixture fixture;
  const std::string document = defaultJwks();
  fixture.cacheOptions.maxDocumentBytes = document.size() + 16U;
  fixture.endpoint.serve(document + std::string(17U, ' '));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  // Control: at the limit the same keys are accepted.
  fixture.endpoint.serve(document + std::string(16U, ' '));
  fixture.clocks.advance(seconds(30));
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV refuses a JWKS response with a status other than 200", "[jwv][JWV-N-308][JWV-09]")
{
  for (const std::uint16_t status : {std::uint16_t {204}, std::uint16_t {404}, std::uint16_t {500}, std::uint16_t {503}})
  {
    CAPTURE(status);
    VerifierFixture fixture;
    fixture.endpoint.respond(status, {}, defaultJwks());
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  }
}

TEST_CASE("JWV refuses a jwks_uri that resolves to a private or loopback address before fetching", "[jwv][JWV-N-309][JWV-09]")
{
  for (const std::string_view address : {std::string_view("10.0.0.5"), std::string_view("127.0.0.1"), std::string_view("169.254.169.254"), std::string_view("::1")})
  {
    CAPTURE(address);
    VerifierFixture fixture;
    const std::string resolved(address);
    fixture.cacheOptions.dnsResolver = [resolved](std::string_view /*host*/) -> std::vector<std::string> { return {resolved}; };
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
    REQUIRE(fixture.endpoint.fetchCount() == 0U);
  }
}

TEST_CASE("JWV cannot use a JWK that offers only an x5c chain", "[jwv][JWV-N-310][JWV-09]")
{
  VerifierFixture fixture;
  JsonValue jwk = JsonValue::object();
  jwk["kty"] = "RSA";
  jwk["kid"] = std::string(kRsaKeyId);
  jwk["x5c"] = JsonValue::array();
  jwk["x5c"].push_back("MIIC+DCCAeCgAwIBAgIJBIGjYW6hFpn2MA0GCSqGSIb3DQEBBQUAMCMxITAfBgNVBAMTGGN1c3RvbWVy");
  fixture.endpoint.serve(jwks({jwk}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV refuses a JWKS document with more members than the key limit", "[jwv][JWV-N-311][JWV-09]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.maxKeys = 4U;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)),
                               ecKey().publicJwk(std::string(kEcKeyId)),
                               secondRsaKey().publicJwk("a"),
                               secondEcKey().publicJwk("b"),
                               thirdEcKey().publicJwk("c")}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("JWV refuses inconsistent cache and verifier configuration", "[jwv][JWV-N-312][JWV-09]")
{
  VerifierFixture fixture;
  jwt::JwksCacheOptions options = fixture.cacheOptions;
  options.refreshInterval = seconds(0);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.maximumAge = seconds(599);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.minimumFetchInterval = seconds(-1);
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.maxDocumentBytes = 0U;
  requireConstructionRefused(options);
  options = fixture.cacheOptions;
  options.jwksUri = " https://as.example.com/jwks";
  requireConstructionRefused(options);

  jwt::AccessTokenVerifierOptions verifierOptions = fixture.options;
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.keys = std::make_shared<const jwt::JwksCache>(fixture.cacheOptions);
  verifierOptions.issuer = "  ";
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.issuer = std::string(kIssuer);
  verifierOptions.algorithms.clear();
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.algorithms = {jose::JwsAlgorithm::kRs256};
  verifierOptions.leeway = seconds(-1);
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  verifierOptions.leeway = seconds(0);
  verifierOptions.audiences = {""};
  REQUIRE_THROWS_AS(jwt::AccessTokenVerifier(verifierOptions), std::invalid_argument);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a key the authorization server removed once the cache refreshes", "[jwv][JWV-N-313][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  requireAccepted(fixture.verify(rotatedToken()));
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  fixture.clocks.advance(seconds(600));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV keeps the cached set when a refresh returns an unusable document", "[jwv][JWV-N-314][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}));
  requireAccepted(fixture.verify(rsaToken()));
  // A broken response must neither erase the cached keys nor introduce keys from it.
  fixture.endpoint.serve(R"({"keys":[)" + compact(secondRsaKey().publicJwk("rsa-2")) + R"(],"keys":[]})");
  fixture.clocks.advance(seconds(600));
  requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
  requireAccepted(fixture.verify(rsaToken()));
}

TEST_CASE("JWV refuses a plain-HTTP jwks_uri on any host but loopback, whatever requireHttps says", "[jwv][JWV-N-316][JWV-09]")
{
  VerifierFixture fixture;
  for (const bool loopbackOptIn : {false, true})
  {
    CAPTURE(loopbackOptIn);
    jwt::JwksCacheOptions options = fixture.cacheOptions;
    options.jwksUri = "http://as.example.com/jwks";
    options.securityPolicy.requireHttps = false;
    options.securityPolicy.allowLoopbackHttp = loopbackOptIn;
    requireConstructionRefused(options);
  }

  // Loopback over plain HTTP needs the explicit loopback opt-in.
  jwt::JwksCacheOptions loopback = fixture.cacheOptions;
  loopback.jwksUri = "http://127.0.0.1:9/jwks";
  requireConstructionRefused(loopback);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV retrieves a JWKS over plain HTTP from a loopback host with the loopback opt-in", "[jwv][JWV-P-310][JWV-09]")
{
  mcp::transport::http::HttpServerOptions serverOptions;
  serverOptions.endpoint.path = "/jwks";
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.bindLocalhostOnly = true;
  serverOptions.endpoint.port = 0;
  mcp::transport::http::HttpServerRuntime server(serverOptions);
  auto requests = std::make_shared<std::atomic<int>>(0);
  server.setRequestHandler(
    [requests, document = defaultJwks()](const mcp::transport::http::ServerRequest & /*request*/) -> mcp::transport::http::ServerResponse
    {
      requests->fetch_add(1);
      mcp::transport::http::ServerResponse response;
      response.statusCode = 200;
      response.body = document;
      return response;
    });
  server.start();

  VerifierFixture fixture;
  builtInLoopbackFetcher(fixture, "http://127.0.0.1:" + std::to_string(server.localPort()) + "/jwks");
  requireAccepted(fixture.verify(rsaToken()));
  server.stop();
  REQUIRE(requests->load() == 1);
}

TEST_CASE("JWV waits for an in-flight retrieval at most the fetch timeout, then applies the outage rule", "[jwv][JWV-N-317][JWV-09]")
{
  const ThreadExecutor background;
  VerifierFixture fixture;
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(300);
  fixture.endpoint.hold();
  fixture.build();
  const EndpointRelease release(fixture.endpoint);
  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  background.function()([verifier, first = rsaToken()]() -> void { static_cast<void>(verifier->verify(first, kAudience, {})); });
  REQUIRE(fixture.endpoint.awaitFetches(1U));

  const auto started = std::chrono::steady_clock::now();
  const std::optional<jwt::VerificationOutcome> waiting = verifyWithin(verifier, ecToken());
  REQUIRE(waiting.has_value());
  REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
  requireRefused(*waiting, VerificationFailure::kKeySetUnavailable);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV recovers when the clock throws while a retrieval completes", "[jwv][JWV-N-318][JWV-09]")
{
  VerifierFixture fixture;
  auto calls = std::make_shared<std::atomic<int>>(0);
  const std::function<std::chrono::steady_clock::time_point()> steady = fixture.clocks.steady();
  fixture.cacheOptions.clock = [calls, steady]() -> std::chrono::steady_clock::time_point
  {
    // The second reading is the one taken when the first retrieval finishes.
    if (calls->fetch_add(1) == 1)
    {
      throw std::runtime_error("clock failure");
    }

    return steady();
  };
  fixture.build();

  REQUIRE(fixture.verify(rsaToken()).failure.has_value());
  const std::optional<jwt::VerificationOutcome> next = verifyWithin(fixture.verifier, rsaToken());
  REQUIRE(next.has_value());
  requireRefused(*next, VerificationFailure::kKeySetUnavailable);

  fixture.clocks.advance(seconds(30));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("JWV's built-in fetcher gives up on a JWKS endpoint that accepts and never answers", "[jwv][JWV-N-319][JWV-09]")
{
  const StallingLoopbackServer silent {std::string()};
  VerifierFixture fixture;
  builtInLoopbackFetcher(fixture, silent.uri());
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(300);
  fixture.build();

  // A second retrieval after the throttle interval is bounded as well: the cache is not wedged.
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    const auto started = std::chrono::steady_clock::now();
    const std::optional<jwt::VerificationOutcome> outcome = verifyWithin(fixture.verifier, rsaToken());
    REQUIRE(outcome.has_value());
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
    requireRefused(*outcome, VerificationFailure::kKeySetUnavailable);
    fixture.clocks.advance(seconds(30));
  }
}

TEST_CASE("JWV ends a retrieval in flight when its cache is destroyed instead of holding the runtime until the fetch timeout", "[jwv][JWV-09]")
{
  // Accepts the GET and never answers: before its fetch timeout, only the cache's stop ends the exchange.
  const StallingLoopbackServer silent {std::string()};
  constexpr std::chrono::milliseconds kLongFetchTimeout {10000};
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto answers = std::make_shared<std::atomic<int>>(0);
  const auto answer = std::make_shared<std::promise<jwt::KeyResolution>>();
  std::future<jwt::KeyResolution> answered = answer->get_future();
  {
    jwt::JwksCacheOptions options;
    options.jwksUri = silent.uri();
    options.securityPolicy.allowLoopbackHttp = true;
    options.fetchTimeout = kLongFetchTimeout;
    options.runtime = runtime;
    const jwt::JwksCache cache(options);
    const auto onWait = [answers, answer]() -> jwt::KeyResolutionCallback
    {
      return [answers, answer](jwt::KeyResolution resolution) -> void
      {
        if (answers->fetch_add(1) == 0)
        {
          answer->set_value(std::move(resolution));
        }
      };
    };
    REQUIRE_FALSE(cache.resolveAsync(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U, onWait).has_value());
    // The retrieval runs: its GET has reached the peer.
    REQUIRE(silent.awaitRequest());
  }

  const auto started = std::chrono::steady_clock::now();
  runtime->shutdown();
  REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
  // The lookup still waiting was answered once, as during an outage.
  REQUIRE(answered.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
  REQUIRE(answered.get().status == jwt::KeyResolutionStatus::kUnavailable);
  REQUIRE(answers->load() == 1);
}

TEST_CASE("JWV stops reading a JWKS response whose announced size exceeds the limit", "[jwv][JWV-N-320][JWV-09]")
{
  // 1 MiB announced, a few bytes sent, then silence: only the size limit can end this early.
  const StallingLoopbackServer server {"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 1048576\r\n\r\n{\"keys\":["};
  VerifierFixture fixture;
  builtInLoopbackFetcher(fixture, server.uri());
  fixture.cacheOptions.maxDocumentBytes = 1024U;
  fixture.cacheOptions.fetchTimeout = std::chrono::seconds(10);
  fixture.build();

  const auto started = std::chrono::steady_clock::now();
  const std::optional<jwt::VerificationOutcome> outcome = verifyWithin(fixture.verifier, rsaToken());
  REQUIRE(outcome.has_value());
  REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
  requireRefused(*outcome, VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("JWV with a refresh executor answers a stale set whose key is cached at once and refreshes it in the background", "[jwv][JWV-P-311][JWV-12]")
{
  ThreadExecutor refresher;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = refresher.function();
  fixture.build();
  const EndpointRelease release(fixture.endpoint);
  requireAccepted(fixture.verify(rsaToken()));

  // The refresh stalls; the request whose key is cached must not wait for it.
  fixture.endpoint.hold();
  fixture.clocks.advance(seconds(600));
  const std::optional<jwt::VerificationOutcome> stale = verifyWithin(fixture.verifier, rsaToken());
  REQUIRE(stale.has_value());
  requireAccepted(*stale);
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  // The background refresh delivers the rotated set; no request fetched it.
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), secondRsaKey().publicJwk("rsa-2")}));
  fixture.endpoint.release();
  refresher.join();
  requireAccepted(fixture.verify(rotatedToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
  REQUIRE(fixture.endpoint.threads() == refresher.threadIds());
}

TEST_CASE("JWV applies the outage rule while a retrieval is stalled past the fetch timeout, and recovers when it ends", "[jwv][JWV-P-312][JWV-09]")
{
  ThreadExecutor refresher;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = refresher.function();
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(300);
  fixture.build();
  const EndpointRelease release(fixture.endpoint);
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.hold();
  fixture.clocks.advance(seconds(600));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  // An unknown key waits at most the fetch timeout for the stalled retrieval, then is refused.
  const auto started = std::chrono::steady_clock::now();
  const std::optional<jwt::VerificationOutcome> unknown = verifyWithin(fixture.verifier, rotatedToken());
  REQUIRE(unknown.has_value());
  REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
  requireRefused(*unknown, VerificationFailure::kUnknownKey);
  requireAccepted(fixture.verify(rsaToken()));

  // Past the maximum age every token is refused, without waiting.
  fixture.clocks.advance(seconds(3000));
  const std::optional<jwt::VerificationOutcome> expired = verifyWithin(fixture.verifier, rsaToken());
  REQUIRE(expired.has_value());
  requireRefused(*expired, VerificationFailure::kKeySetExpired);

  // Once the stalled retrieval ends the cache is fresh again: nothing stays wedged.
  fixture.endpoint.release();
  refresher.join();
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

namespace
{

/// A custom fetcher for kJwksUri: it answers a same-origin redirect after `firstHopTakes`,
/// then the default key set, and records the deadline each hop was given.
class TimedRedirect
{
public:
  struct Hop
  {
    std::string url;
    std::chrono::milliseconds timeout {0};
  };

  [[nodiscard]] auto fetcher(std::chrono::milliseconds firstHopTakes) const -> mcp::auth::DiscoveryHttpFetcher
  {
    const std::shared_ptr<State> state = state_;
    return [state, firstHopTakes](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->hops.push_back(Hop {request.url, request.timeout});
      }

      mcp::auth::DiscoveryHttpResponse response;
      if (request.url == kJwksUri)
      {
        std::this_thread::sleep_for(firstHopTakes);
        response.statusCode = 302;
        response.headers.push_back(mcp::auth::DiscoveryHeader {"Location", "/keys"});
        return response;
      }

      response.statusCode = 200;
      response.body = defaultJwks();
      return response;
    };
  }

  [[nodiscard]] auto hops() const -> std::vector<Hop>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->hops;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::vector<Hop> hops;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace

TEST_CASE("JWV gives a redirect hop only the time left of the fetch timeout", "[jwv][JWV-P-313][JWV-09]")
{
  const TimedRedirect web;
  VerifierFixture fixture;
  fixture.cacheOptions.httpFetcher = web.fetcher(std::chrono::milliseconds(150));
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(400);
  requireAccepted(fixture.verify(rsaToken()));

  const std::vector<TimedRedirect::Hop> hops = web.hops();
  REQUIRE(hops.size() == 2U);
  REQUIRE(hops[0].url == kJwksUri);
  REQUIRE(hops[0].timeout > std::chrono::milliseconds(250));
  REQUIRE(hops[0].timeout <= std::chrono::milliseconds(400));
  // The first hop took 150 ms of the 400.
  REQUIRE(hops[1].url == "https://as.example.com/keys");
  REQUIRE(hops[1].timeout > std::chrono::milliseconds(0));
  REQUIRE(hops[1].timeout <= std::chrono::milliseconds(250));
}

TEST_CASE("JWV never requests a redirect hop once the fetch timeout has passed", "[jwv][JWV-N-321][JWV-09]")
{
  const TimedRedirect web;
  VerifierFixture fixture;
  fixture.cacheOptions.httpFetcher = web.fetcher(std::chrono::milliseconds(150));
  fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds(100);
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);

  const std::vector<TimedRedirect::Hop> hops = web.hops();
  REQUIRE(hops.size() == 1U);
  REQUIRE(hops[0].url == kJwksUri);
}

TEST_CASE("JWV with a fetch timeout as large as the clock's range waits for the retrieval in flight", "[jwv][JWV-P-314][JWV-09]")
{
  ThreadExecutor background;
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = background.function();
  // now() plus this overflows the clock's representation.
  fixture.cacheOptions.fetchTimeout = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration::max());
  fixture.endpoint.setDelay(std::chrono::milliseconds(100));
  fixture.build();

  const std::optional<jwt::VerificationOutcome> outcome = verifyWithin(fixture.verifier, rsaToken());
  REQUIRE(outcome.has_value());
  requireAccepted(*outcome);
  background.join();
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV never destroys the refresh executor on an executor thread when a background refresh outlives the cache", "[jwv][JWV-N-322][JWV-12]")
{
  /// Stands for a thread pool the executor owns: destroying it on one of its own threads would
  /// join that thread from itself. It records the thread that destroys it instead.
  class OwnedPool
  {
  public:
    struct Record
    {
      std::mutex mutex;
      std::optional<std::thread::id> destroyedOn;
    };

    explicit OwnedPool(std::shared_ptr<Record> record)
      : record_(std::move(record))
    {
    }

    OwnedPool(const OwnedPool &) = delete;
    OwnedPool(OwnedPool &&) = delete;
    auto operator=(const OwnedPool &) -> OwnedPool & = delete;
    auto operator=(OwnedPool &&) -> OwnedPool & = delete;

    ~OwnedPool()
    {
      const std::scoped_lock lock(record_->mutex);
      record_->destroyedOn = std::this_thread::get_id();
    }

  private:
    std::shared_ptr<Record> record_;
  };

  ThreadExecutor refresher;
  const auto record = std::make_shared<OwnedPool::Record>();
  VerifierFixture fixture;
  fixture.cacheOptions.refreshExecutor = [pool = std::make_shared<OwnedPool>(record), post = refresher.function()](std::function<void()> task) -> void { post(std::move(task)); };
  fixture.build();
  // The cache holds the only copy of the executor, and so the only owner of the pool.
  fixture.cacheOptions.refreshExecutor = nullptr;
  const EndpointRelease release(fixture.endpoint);
  requireAccepted(fixture.verify(rsaToken()));

  // A stale set: its refresh runs in the background and stalls.
  fixture.endpoint.hold();
  fixture.clocks.advance(seconds(600));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.awaitFetches(2U));

  // The last owner lets the cache go while the refresh still runs, which then finishes.
  fixture.verifier.reset();
  fixture.options.keys.reset();
  fixture.endpoint.release();
  refresher.join();
  const std::scoped_lock lock(record->mutex);
  REQUIRE(record->destroyedOn == std::this_thread::get_id());
}

TEST_CASE("JWV never waits on a second background retrieval started after its own retrieval finished", "[jwv][JWV-N-722][JWV-09][JWV-12]")
{
  struct RaceState
  {
    std::atomic<int> executorCalls {0};
    std::atomic<int> fetchCalls {0};
    std::atomic<bool> secondFetchCompleted {false};
    std::promise<void> secondAttemptInFlight;
    std::promise<void> releaseSecondAttempt;
    std::shared_future<void> releaseSecondFuture {releaseSecondAttempt.get_future().share()};
    std::weak_ptr<const jwt::JwksCache> cache;
    std::mutex threadsMutex;
    std::vector<std::thread> workers;
    std::optional<jwt::KeyResolution> secondCallerResult;
  };
  const auto state = std::make_shared<RaceState>();

  class Cleanup
  {
  public:
    explicit Cleanup(std::shared_ptr<RaceState> raceState)
      : state_(std::move(raceState))
    {
    }

    Cleanup(const Cleanup &) = delete;
    Cleanup(Cleanup &&) = delete;
    auto operator=(const Cleanup &) -> Cleanup & = delete;
    auto operator=(Cleanup &&) -> Cleanup & = delete;

    auto release() -> void
    {
      if (!released_)
      {
        released_ = true;
        state_->releaseSecondAttempt.set_value();
      }
    }

    ~Cleanup()
    {
      release();
      std::vector<std::thread> toJoin;
      {
        const std::scoped_lock lock(state_->threadsMutex);
        toJoin.swap(state_->workers);
      }
      for (std::thread &worker : toJoin)
      {
        if (worker.joinable())
        {
          worker.join();
        }
      }
    }

  private:
    std::shared_ptr<RaceState> state_;
    bool released_ = false;
  };

  FakeClocks clocks;
  jwt::JwksCacheOptions options;
  options.jwksUri = std::string(kJwksUri);
  options.dnsResolver = publicResolver();
  options.clock = clocks.steady();
  options.minimumFetchInterval = seconds(0);
  options.fetchTimeout = seconds(30);
  options.httpFetcher = [state](const mcp::auth::DiscoveryHttpRequest & /*request*/) -> mcp::auth::DiscoveryHttpResponse
  {
    const int attempt = state->fetchCalls.fetch_add(1) + 1;
    mcp::auth::DiscoveryHttpResponse response;
    if (attempt == 1)
    {
      // Attempt 1 fails immediately so the cache stays empty.
      response.statusCode = 503;
      return response;
    }

    // Attempt 2 succeeds with valid keys once released.
    response.statusCode = 200;
    response.body = defaultJwks();
    return response;
  };
  options.refreshExecutor = [state](std::function<void()> task) -> void
  {
    const int callNumber = state->executorCalls.fetch_add(1) + 1;
    if (callNumber == 1)
    {
      // Run attempt 1 to completion and release its task handle so ~Attempt() calls finish()
      // while caller 1 still has the cache mutex unlocked.
      {
        const std::function<void()> firstAttempt = std::move(task);
        firstAttempt();
      }
      // Start caller 2 before caller 1 reacquires the cache mutex.
      std::future<void> secondStarted = state->secondAttemptInFlight.get_future();
      {
        const std::scoped_lock lock(state->threadsMutex);
        state->workers.emplace_back(
          [state]() -> void
          {
            if (const std::shared_ptr<const jwt::JwksCache> cacheRef = state->cache.lock(); cacheRef != nullptr)
            {
              state->secondCallerResult = cacheRef->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U);
            }
          });
      }

      // Wait deterministically until attempt 2 is in flight, then return to caller 1.
      static_cast<void>(secondStarted.wait_for(seconds(10)));
      return;
    }

    // Hold attempt 2 on a worker thread until the test opens the gate.
    {
      const std::scoped_lock lock(state->threadsMutex);
      state->workers.emplace_back(
        [state, work = std::move(task)]() -> void
        {
          static_cast<void>(state->releaseSecondFuture.wait_for(seconds(10)));
          work();
          state->secondFetchCompleted.store(true);
        });
    }
    state->secondAttemptInFlight.set_value();
  };

  std::weak_ptr<const jwt::JwksCache> cacheLifetimeObserver;
  {
    const auto cache = std::make_shared<const jwt::JwksCache>(std::move(options));
    cacheLifetimeObserver = cache;
    state->cache = cache;
    Cleanup cleanup(state);

    auto firstDone = std::make_shared<std::promise<jwt::KeyResolution>>();
    std::future<jwt::KeyResolution> firstFuture = firstDone->get_future();
    {
      const std::scoped_lock lock(state->threadsMutex);
      state->workers.emplace_back([cache, firstDone]() -> void { firstDone->set_value(cache->resolve(jose::JwsAlgorithm::kRs256, std::string(kRsaKeyId), 3U)); });
    }

    // Caller 1 must return immediately with its own failed retrieval's outcome while attempt 2 is
    // still held in flight; waiting on attempt 2 blocks until cleanup releases the gate.
    const std::future_status firstStatus = firstFuture.wait_for(seconds(5));
    const bool completedBeforeSecondReleased = (firstStatus == std::future_status::ready) && !state->secondFetchCompleted.load();

    cleanup.release();
    REQUIRE(firstFuture.wait_for(seconds(5)) == std::future_status::ready);
    const jwt::KeyResolution firstOutcome = firstFuture.get();

    REQUIRE(completedBeforeSecondReleased);
    REQUIRE(firstOutcome.status == jwt::KeyResolutionStatus::kUnavailable);
  }

  // Every worker has joined and no shared_ptr cycle keeps JwksCache or its Impl alive.
  REQUIRE(cacheLifetimeObserver.expired());
  REQUIRE(state->fetchCalls.load() == 2);
  REQUIRE(state->secondCallerResult.has_value());
  REQUIRE(state->secondCallerResult->status == jwt::KeyResolutionStatus::kFound);
}

TEST_CASE("JWV serves cached keys when refreshInterval, maximumAge, minimumFetchInterval and fetchTimeout are at chrono maxima", "[jwv][JWV-P-723][JWV-09]")
{
  // All four durations at their representation limits must neither overflow nor disable the cache.
  {
    VerifierFixture fixture;
    fixture.cacheOptions.refreshInterval = std::chrono::seconds::max();
    fixture.cacheOptions.maximumAge = std::chrono::seconds::max();
    fixture.cacheOptions.minimumFetchInterval = std::chrono::seconds::max();
    fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds::max();

    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 1U);

    fixture.clocks.advance(seconds(36000));
    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 1U);

    // Unknown kid stays throttled because minimumFetchInterval did not wrap negative.
    requireRefused(fixture.verify(rotatedToken()), VerificationFailure::kUnknownKey);
    REQUIRE(fixture.endpoint.fetchCount() == 1U);
  }

  // Normal refreshInterval with maximumAge at seconds::max() keeps serving cached keys during an outage.
  {
    VerifierFixture fixture;
    fixture.cacheOptions.refreshInterval = seconds(600);
    fixture.cacheOptions.maximumAge = std::chrono::seconds::max();
    fixture.cacheOptions.minimumFetchInterval = seconds(30);
    fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds::max();

    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 1U);

    fixture.endpoint.setDown(true);
    fixture.clocks.advance(seconds(10000));
    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 2U);
  }

  // Durations above int64_t nanoseconds (~292 years) must not overflow in seconds-to-nanoseconds comparisons.
  {
    VerifierFixture fixture;
    fixture.cacheOptions.refreshInterval = seconds(10000000000LL);
    fixture.cacheOptions.maximumAge = seconds(20000000000LL);
    fixture.cacheOptions.minimumFetchInterval = seconds(10000000000LL);

    requireAccepted(fixture.verify(rsaToken()));
    fixture.clocks.advance(seconds(3600));
    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 1U);
  }

  // Background retrieval with fetchTimeout == milliseconds::max() waits without overflowing waitLimit.
  {
    ThreadExecutor background;
    VerifierFixture fixture;
    fixture.cacheOptions.refreshExecutor = background.function();
    fixture.cacheOptions.fetchTimeout = std::chrono::milliseconds::max();
    fixture.endpoint.hold();
    fixture.build();
    const EndpointRelease release(fixture.endpoint);

    auto outcomePromise = std::make_shared<std::promise<jwt::VerificationOutcome>>();
    std::future<jwt::VerificationOutcome> outcomeFuture = outcomePromise->get_future();
    const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
    std::thread caller([verifier, outcomePromise, tok = rsaToken()]() -> void { outcomePromise->set_value(verifier->verify(tok, kAudience, {})); });

    REQUIRE(fixture.endpoint.awaitFetches(1U));
    fixture.endpoint.release();
    caller.join();
    background.join();

    requireAccepted(outcomeFuture.get());
    REQUIRE(fixture.endpoint.fetchCount() == 1U);
  }
}

TEST_CASE("JWV refuses a jwks_uri containing a fragment before any fetch", "[jwv][JWV-N-724][JWV-09]")
{
  VerifierFixture fixture;
  for (const std::string_view uri :
       {std::string_view("https://as.example.com/jwks#section"), std::string_view("https://as.example.com/jwks#"), std::string_view("https://as.example.com/jwks?v=1#frag")})
  {
    CAPTURE(uri);
    jwt::JwksCacheOptions options = fixture.cacheOptions;
    options.jwksUri = std::string(uri);
    requireConstructionRefused(options);
  }

  jwt::JwksCacheOptions loopback = fixture.cacheOptions;
  loopback.jwksUri = "http://127.0.0.1:8080/jwks#frag";
  loopback.securityPolicy.allowLoopbackHttp = true;
  requireConstructionRefused(loopback);

  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

#if MCP_SDK_ENABLE_TLS

namespace
{

auto tlsFixturePath(const std::string &name) -> std::string
{
  return std::string(MCP_TEST_TLS_FIXTURE_DIR) + "/" + name;
}

/// A loopback HTTPS server presenting the test certificate for "localhost", issued by the test
/// CA that no system trust store contains. It counts the HTTP requests that reach it.
struct LoopbackJwksServer
{
  LoopbackJwksServer()
    : requests(std::make_shared<std::atomic<int>>(0))
  {
    mcp::transport::http::HttpServerOptions options;
    options.endpoint.path = "/jwks";
    options.endpoint.bindAddress = "127.0.0.1";
    options.endpoint.bindLocalhostOnly = true;
    options.endpoint.port = 0;
    mcp::transport::http::ServerTlsConfiguration tls;
    tls.certificateChainFile = tlsFixturePath("tls-localhost-cert.pem");
    tls.privateKeyFile = tlsFixturePath("tls-localhost-key.pem");
    options.tls = std::move(tls);
    server = std::make_unique<mcp::transport::http::HttpServerRuntime>(std::move(options));
    const std::shared_ptr<std::atomic<int>> counter = requests;
    const std::string document = defaultJwks();
    server->setRequestHandler(
      [counter, document](const mcp::transport::http::ServerRequest & /*request*/) -> mcp::transport::http::ServerResponse
      {
        counter->fetch_add(1);
        mcp::transport::http::ServerResponse response;
        response.statusCode = 200;
        response.body = document;
        mcp::transport::http::setHeader(response.headers, mcp::transport::http::kHeaderContentType, "application/jwk-set+json");
        return response;
      });
    server->start();
  }

  [[nodiscard]] auto uri() const -> std::string { return "https://localhost:" + std::to_string(server->localPort()) + "/jwks"; }

  std::shared_ptr<std::atomic<int>> requests;
  std::unique_ptr<mcp::transport::http::HttpServerRuntime> server;
};

/// Loopback test fixture policy: HTTPS still required, private addresses allowed.
auto loopbackFixture(const LoopbackJwksServer &server) -> VerifierFixture
{
  VerifierFixture fixture;
  fixture.cacheOptions.jwksUri = server.uri();
  fixture.cacheOptions.securityPolicy.allowPrivateAndLocalAddresses = true;
  fixture.cacheOptions.dnsResolver = {};
  return fixture;
}

}  // namespace

TEST_CASE("JWV retrieves a JWKS over HTTPS when the fetcher trusts the server certificate", "[jwv][JWV-P-309][JWV-09]")
{
  LoopbackJwksServer server;
  VerifierFixture fixture = loopbackFixture(server);
  // The same discovery policy path as the SDK fetcher, with the test CA as the trust anchor.
  fixture.cacheOptions.httpFetcher = [](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    mcp::transport::http::HttpClientOptions options;
    options.endpointUrl = request.url;
    options.tls.caCertificateFile = tlsFixturePath("tls-ca-cert.pem");
    const mcp::transport::http::HttpClientRuntime client(std::move(options));
    mcp::transport::http::ServerRequest get;
    get.method = mcp::transport::http::ServerRequestMethod::kGet;
    const mcp::transport::http::ServerResponse answer = client.execute(get);
    mcp::auth::DiscoveryHttpResponse response;
    response.statusCode = answer.statusCode;
    response.body = answer.body;
    return response;
  };
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(server.requests->load() == 1);
}

TEST_CASE("JWV refuses a JWKS endpoint whose certificate the SDK fetcher does not trust", "[jwv][JWV-N-315][JWV-09]")
{
  LoopbackJwksServer server;
  VerifierFixture fixture = loopbackFixture(server);
  fixture.cacheOptions.httpFetcher = {};
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  // The TLS handshake failed: no HTTP request reached the server.
  REQUIRE(server.requests->load() == 0);
}
TEST_CASE("JWV blocks DNS rebinding on the built-in JWKS fetcher before connecting", "[jwv][JWV-N-325][JWV-09]")
{
  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::acceptor acceptor(ioContext, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
  const std::uint16_t port = acceptor.local_endpoint().port();
  const auto acceptedConnections = std::make_shared<std::atomic<int>>(0);
  auto socket = std::make_shared<boost::asio::ip::tcp::socket>(ioContext);
  acceptor.async_accept(*socket,
                        [socket, acceptedConnections](const boost::system::error_code &error) -> void
                        {
                          if (!error)
                          {
                            acceptedConnections->fetch_add(1);
                            boost::system::error_code closeError;
                            socket->close(closeError);
                          }
                        });
  std::thread acceptThread([&ioContext]() -> void { ioContext.run(); });

  const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
  VerifierFixture fixture;
  fixture.cacheOptions.jwksUri = "https://rebind.example:" + std::to_string(port) + "/jwks";
  fixture.cacheOptions.httpFetcher = {};
  fixture.cacheOptions.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
  {
    resolverCalls->fetch_add(1);
    return std::vector<std::string> {"127.0.0.1"};
  };

  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);

  boost::system::error_code ignored;
  acceptor.close(ignored);
  ioContext.stop();
  acceptThread.join();

  REQUIRE(resolverCalls->load() == 1);
  REQUIRE(acceptedConnections->load() == 0);
}

TEST_CASE("JWV ignores allowLoopbackHttp on redirects from a non-loopback jwks_uri", "[jwv][JWV-N-730][JWV-09]")
{
  const auto loopbackRequests = std::make_shared<std::atomic<int>>(0);
  VerifierFixture fixture;
  fixture.cacheOptions.jwksUri = std::string(kJwksUri);
  fixture.cacheOptions.securityPolicy.allowLoopbackHttp = true;
  fixture.cacheOptions.securityPolicy.requireSameOriginRedirects = false;
  fixture.cacheOptions.httpFetcher = [loopbackRequests](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    mcp::auth::DiscoveryHttpResponse response;
    if (request.url == kJwksUri)
    {
      response.statusCode = 302;
      response.headers.push_back(mcp::auth::DiscoveryHeader {"Location", "http://127.0.0.1:8080/jwks"});
      return response;
    }

    loopbackRequests->fetch_add(1);
    response.statusCode = 200;
    response.body = defaultJwks();
    return response;
  };

  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(loopbackRequests->load() == 0);
}

#endif

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

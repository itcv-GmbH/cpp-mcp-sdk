// Regressions for the HTTP server transport and runtime rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-01, G-13, G-26, G-27, G-34, G-74.
//
// Every case asserts the behaviour the plan wants after the fix. A case tagged
// [cm-prefix] does not pass on the code it was written against; the registry
// (tests/extensions/registry/gap_http_server.json) records which ones.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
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
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/transport/all.hpp>

#include "cm_support.hpp"

// Allocation failure injection for G-13 (serverThread_ and worker-thread spawn
// failures in HttpServerRuntime::start()). Not under AddressSanitizer (which
// owns the global allocation functions) or Windows DLL builds.
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define MCP_GAP_NO_ALLOCATION_INJECTION 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(MCP_GAP_NO_ALLOCATION_INJECTION)
#  define MCP_GAP_NO_ALLOCATION_INJECTION 1
#endif
#if defined(_WIN32) && defined(MCP_SDK_SHARED) && !defined(MCP_GAP_NO_ALLOCATION_INJECTION)
#  define MCP_GAP_NO_ALLOCATION_INJECTION 1
#endif

#ifndef MCP_GAP_NO_ALLOCATION_INJECTION
#  include <cstdlib>
#  include <new>

namespace gap_http_allocation
{
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - per-thread injection switch
thread_local long failAfter = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - per-thread allocation counter
thread_local long allocations = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - cross-thread arming for run() on serverThread_
std::atomic<long> foreignFailAfter {0};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - caller thread excluded from foreign arming
std::thread::id callerThreadId;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) - arms only the first foreign thread (serverThread_)
std::atomic<bool> armNextForeignThread {false};
}  // namespace gap_http_allocation

auto operator new(std::size_t size) -> void *
{
  ++gap_http_allocation::allocations;
  long &failAfter = gap_http_allocation::failAfter;
  if (failAfter == 0 && gap_http_allocation::armNextForeignThread.load(std::memory_order_acquire) && std::this_thread::get_id() != gap_http_allocation::callerThreadId)
  {
    if (gap_http_allocation::armNextForeignThread.exchange(false, std::memory_order_acq_rel))
    {
      failAfter = gap_http_allocation::foreignFailAfter.load(std::memory_order_relaxed);
    }
  }
  if (failAfter > 0)
  {
    --failAfter;
    if (failAfter == 0)
    {
      throw std::bad_alloc();
    }
  }
  void *memory = std::malloc(size == 0 ? 1 : size);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
  if (memory == nullptr)
  {
    throw std::bad_alloc();
  }
  return memory;
}

auto operator new[](std::size_t size) -> void *
{
  return ::operator new(size);
}

auto operator delete(void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete(void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}
#endif

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = boost::beast::http;
namespace mcp_http = mcp::transport::http;

/// Bound for something that must happen.
constexpr std::chrono::seconds kWait {5};
/// Bound for HttpServerRuntime::stop(), which may spend two internal 2 s waits before its joins.
constexpr std::chrono::seconds kStopBound {10};
constexpr std::chrono::seconds kClientTimeout {10};

// --- StreamableHttpServer fixtures --------------------------------------------------------

/// Accepts every token, grants mcp:read, and records each call. An optional hook runs inside
/// verifyToken() (set before the server is built; it reaches the server through Reentry).
class RecordingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit RecordingVerifier(std::function<void()> duringVerify = {})
    : duringVerify_(std::move(duringVerify))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    {
      const std::scoped_lock lock(mutex_);
      ++calls_;
      lastToken_ = request.bearerToken;
    }

    if (duringVerify_)
    {
      duringVerify_();
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }

  [[nodiscard]] auto calls() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return calls_;
  }

  [[nodiscard]] auto lastToken() const -> std::string
  {
    const std::scoped_lock lock(mutex_);
    return lastToken_;
  }

private:
  std::function<void()> duringVerify_;
  mutable std::mutex mutex_;
  mutable std::size_t calls_ = 0;
  mutable std::string lastToken_;
};

auto authorizationOptions(std::shared_ptr<const mcp::auth::OAuthTokenVerifier> verifier) -> mcp::auth::OAuthServerAuthorizationOptions
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::move(verifier);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};
  return authorization;
}

auto pingBody(std::int64_t id) -> std::string
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = "ping";
  return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {request});
}

/// A session-less POST of a ping carrying a bearer token.
auto bearerPost(std::string_view token) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = pingBody(1);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + std::string(token));
  return request;
}

/// A stateless (2026-07-28) subscriptions/listen POST.
auto listenRequest(std::int64_t id) -> mcp_http::ServerRequest
{
  mcp::jsonrpc::Request listen;
  listen.id = id;
  listen.method = "subscriptions/listen";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);
  params["notifications"] = mcp::jsonrpc::JsonValue::object();
  listen.params = std::move(params);

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {listen});
  mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
  mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, "subscriptions/listen");
  return request;
}

/// Answers every request at once.
auto pingHandler() -> mcp_http::StreamableRequestHandler
{
  return [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
  {
    mcp_http::StreamableRequestResult result;
    mcp::jsonrpc::SuccessResponse response;
    response.id = request.id;
    response.result = mcp::jsonrpc::JsonValue::object();
    result.response = response;
    return result;
  };
}

/// Opens a stream with the given handler-chosen id that stays open after its acknowledgment
/// (the subscriptions/listen seam): the response carries a live tail.
auto listenHandler(std::string streamId) -> mcp_http::StreamableRequestHandler
{
  return [streamId = std::move(streamId)](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &) -> mcp_http::StreamableRequestResult
  {
    mcp_http::StreamableRequestResult result;
    result.useSse = true;
    result.terminateSseAfterResponse = false;
    result.streamId = streamId;
    mcp::jsonrpc::Notification ack;
    ack.method = "notifications/subscriptions/acknowledged";
    result.preResponseMessages.push_back(mcp::jsonrpc::Message {ack});
    return result;
  };
}

auto changeNotification() -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Notification change;
  change.method = "notifications/tools/list_changed";
  return mcp::jsonrpc::Message {change};
}

/// The stream ids the stream-closed handler received, in order.
class ClosedReports
{
public:
  [[nodiscard]] auto handler() const -> mcp_http::StreamClosedHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const std::string &streamId) -> void
    {
      const std::scoped_lock lock(state->mutex);
      state->ids.push_back(streamId);
    };
  }

  [[nodiscard]] auto ids() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->ids;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::vector<std::string> ids;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// A call back into the server from inside a callback the server invokes. Records what the
/// call returned, or what it threw.
struct Reentry
{
  std::atomic<mcp_http::StreamableHttpServer *> server {nullptr};
  std::mutex mutex;
  std::optional<std::string> returned;
  std::string failure;

  auto call(const std::function<std::string(mcp_http::StreamableHttpServer &)> &action) -> void
  {
    mcp_http::StreamableHttpServer *const target = server.load();
    if (target == nullptr)
    {
      const std::scoped_lock lock(mutex);
      failure = "no server";
      return;
    }

    try
    {
      std::string value = action(*target);
      const std::scoped_lock lock(mutex);
      returned = std::move(value);
    }
    catch (const std::exception &error)
    {
      const std::scoped_lock lock(mutex);
      failure = error.what();
    }
  }

  [[nodiscard]] auto result() -> std::optional<std::string>
  {
    const std::scoped_lock lock(mutex);
    return returned;
  }

  [[nodiscard]] auto error() -> std::string
  {
    const std::scoped_lock lock(mutex);
    return failure;
  }
};

/// Verification tasks an executor kept instead of running them.
class KeptTasks
{
public:
  auto keep(std::function<void()> task) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      tasks_.push_back(std::move(task));
    }
    arrived_.notify_all();
  }

  [[nodiscard]] auto awaitOne() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, kWait, [this]() -> bool { return !tasks_.empty(); });
  }

  [[nodiscard]] auto take() -> std::function<void()>
  {
    const std::scoped_lock lock(mutex_);
    if (tasks_.empty())
    {
      return {};
    }

    std::function<void()> task = std::move(tasks_.front());
    tasks_.erase(tasks_.begin());
    return task;
  }

private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::vector<std::function<void()>> tasks_;
};

auto wwwAuthenticate(const mcp_http::ServerResponse &response) -> std::string
{
  return mcp_http::getHeader(response.headers, mcp_http::kHeaderWwwAuthenticate).value_or("");
}

// --- HttpServerRuntime fixtures ------------------------------------------------------------

auto runtimeOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options;
  options.endpoint.path = "/mcp";
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.bindLocalhostOnly = true;
  options.endpoint.port = 0;
  options.workerThreadCount = 1U;
  return options;
}

auto textResponse(std::uint16_t status, std::string body) -> mcp_http::ServerResponse
{
  mcp_http::ServerResponse response;
  response.statusCode = status;
  response.body = std::move(body);
  return response;
}

/// What one client saw: the status and body, or nothing when the connection ended without a response.
struct Reply
{
  bool answered = false;
  unsigned status = 0;
  std::string body;
};

auto post(std::uint16_t port, std::string body = "{}", std::optional<std::string> bearerToken = std::nullopt, const std::string &target = "/mcp") -> Reply
{
  Reply reply;
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(kClientTimeout);
    stream.connect({asio::ip::address_v4::loopback(), port});

    beast_http::request<beast_http::string_body> request {beast_http::verb::post, target, 11};
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::content_type, "application/json");
    if (bearerToken.has_value())
    {
      request.set(beast_http::field::authorization, "Bearer " + *bearerToken);
    }
    request.body() = std::move(body);
    request.prepare_payload();
    beast_http::write(stream, request);

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> response;
    beast_http::read(stream, buffer, response);
    reply.answered = true;
    reply.status = response.result_int();
    reply.body = response.body();
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the connection ended without a response
  {
  }

  return reply;
}

auto postAsync(std::uint16_t port, std::string body = "{}", std::optional<std::string> bearerToken = std::nullopt, std::string target = "/mcp") -> std::future<Reply>
{
  return std::async(std::launch::async,
                    [port, body = std::move(body), bearerToken = std::move(bearerToken), target = std::move(target)]() -> Reply { return post(port, body, bearerToken, target); });
}

/// True when a TCP connection to the port is accepted.
auto connectionAccepted(std::uint16_t port) -> bool
{
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(kWait);
    stream.connect({asio::ip::address_v4::loopback(), port});
    return true;
  }
  catch (const std::exception &)
  {
    return false;
  }
}

/// The resume functions a deferrable handler kept.
class KeptResumes
{
public:
  [[nodiscard]] auto handler() const -> mcp_http::HttpDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const std::shared_ptr<const mcp_http::ServerRequest> &, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      {
        const std::scoped_lock lock(state->mutex);
        state->resume = resume;
      }
      state->arrived.notify_all();
      return std::nullopt;
    };
  }

  [[nodiscard]] auto awaitOne() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->arrived.wait_for(lock, kWait, [this]() -> bool { return static_cast<bool>(state_->resume); });
  }

  /// Moves the kept resume function out: afterwards the caller holds the only copy.
  [[nodiscard]] auto take() const -> mcp_http::HttpResumeFunction
  {
    const std::scoped_lock lock(state_->mutex);
    return std::exchange(state_->resume, mcp_http::HttpResumeFunction {});
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable arrived;
    mcp_http::HttpResumeFunction resume;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace

// --- G-01: verifyBlocking -------------------------------------------------------------------

TEST_CASE("http server: handleRequest refuses the token when the verification executor drops the task", "[concurrency][gap][GAP-P-301]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(std::make_shared<RecordingVerifier>());
  options.http.authorization->tokenVerificationExecutor = [](const std::function<void()> &) -> void
  {
    // Dropped unrun: the documented contract says this refuses the token.
  };
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(pingHandler());

  std::optional<mcp_http::ServerResponse> response;
  if (!cm_support::completesWithin(kWait, [&server, &response]() -> void { response = server.handleRequest(bearerPost("dropped-token")); }))
  {
    cm_support::failAndAbandon("handleRequest() still waits for a verification task the executor dropped (inside the transport lock)");
  }

  REQUIRE(response.has_value());
  CHECK(response->statusCode == 401);
  CHECK(wwwAuthenticate(*response).find("error=\"invalid_token\"") != std::string::npos);
}

TEST_CASE("http server: a verification task the executor kept after throwing still verifies the request's token when it runs later", "[concurrency][gap][GAP-P-302]")
{
  auto verifier = std::make_shared<RecordingVerifier>();
  auto kept = std::make_shared<KeptTasks>();
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(verifier);
  options.http.authorization->tokenVerificationExecutor = [kept](std::function<void()> task) -> void
  {
    kept->keep(std::move(task));
    throw std::runtime_error("verification queue is full");
  };
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(pingHandler());

  // The thread that runs the kept task exists before the request, so it never runs on the
  // stack the request used.
  std::promise<void> runLate;
  std::shared_future<void> runLateSignal = runLate.get_future().share();
  std::atomic<bool> lateTaskThrew {false};
  std::thread lateRunner(
    [runLateSignal, kept, &lateTaskThrew]() -> void
    {
      runLateSignal.wait();
      const std::function<void()> task = kept->take();
      if (!task)
      {
        return;
      }

      try
      {
        task();
      }
      catch (...)
      {
        lateTaskThrew.store(true);
      }
    });

  std::optional<mcp_http::ServerResponse> response;
  std::thread requester([&server, &response]() -> void { response = server.handleRequest(bearerPost("late-token")); });
  requester.join();

  runLate.set_value();
  lateRunner.join();

  REQUIRE(response.has_value());
  CHECK(response->statusCode == 401);
  CHECK(verifier->calls() == 1U);
  CHECK(verifier->lastToken() == "late-token");
  CHECK_FALSE(lateTaskThrew.load());
}

TEST_CASE("http server: a verification waiting on its executor does not block other calls into the transport", "[concurrency][gap][cm-prefix][GAP-N-301]")
{
  auto kept = std::make_shared<KeptTasks>();
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(std::make_shared<RecordingVerifier>());
  options.http.authorization->tokenVerificationExecutor = [kept](std::function<void()> task) -> void { kept->keep(std::move(task)); };
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(pingHandler());

  std::future<mcp_http::ServerResponse> verifying =
    std::async(std::launch::async, [&server]() -> mcp_http::ServerResponse { return server.handleRequest(bearerPost("parked-token")); });
  if (!kept->awaitOne())
  {
    cm_support::failAndAbandon("the verification never reached the executor");
  }

  // The verification is parked on the executor. Another caller reads the transport.
  std::future<std::size_t> probe = std::async(std::launch::async, [&server]() -> std::size_t { return server.streamCount(); });
  const bool probeAnsweredWhileParked = probe.wait_for(kWait) == std::future_status::ready;

  // Run the parked task either way, so the case ends normally.
  std::thread runner(kept->take());
  runner.join();
  if (verifying.wait_for(kWait) != std::future_status::ready || probe.wait_for(kWait) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the verification or the probe did not finish after the task ran");
  }

  CHECK(probeAnsweredWhileParked);
  CHECK(probe.get() == 0U);
  CHECK(verifying.get().statusCode == 200);
}

// --- G-26: callbacks under the transport lock --------------------------------------------------

TEST_CASE("http server: a required-scopes resolver may call back into the transport", "[concurrency][gap][cm-prefix][GAP-P-303]")
{
  auto reentry = std::make_shared<Reentry>();
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(std::make_shared<RecordingVerifier>());
  options.http.authorization->requiredScopesResolver = [reentry](const mcp::auth::OAuthAuthorizationRequestContext &) -> mcp::auth::OAuthScopeSet
  {
    reentry->call([](mcp_http::StreamableHttpServer &server) -> std::string
                  { return server.sessionState("no-such-session") == mcp_http::SessionLookupState::kUnknown ? "unknown" : "known"; });
    mcp::auth::OAuthScopeSet scopes;
    scopes.values = {"mcp:read"};
    return scopes;
  };
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(pingHandler());
  reentry->server.store(&server);

  std::optional<mcp_http::ServerResponse> response;
  if (!cm_support::completesWithin(kWait, [&server, &response]() -> void { response = server.handleRequest(bearerPost("valid-token")); }))
  {
    cm_support::failAndAbandon("the resolver's call back into the transport deadlocked (the transport lock is held around the resolver)");
  }

  REQUIRE(response.has_value());
  CHECK(response->statusCode == 200);
  CHECK(reentry->error().empty());
  CHECK(reentry->result() == std::optional<std::string> {"unknown"});
}

TEST_CASE("http server: a token verifier may call back into the transport", "[concurrency][gap][cm-prefix][GAP-P-304]")
{
  auto reentry = std::make_shared<Reentry>();
  auto verifier = std::make_shared<RecordingVerifier>(
    [reentry]() -> void { reentry->call([](mcp_http::StreamableHttpServer &server) -> std::string { return std::to_string(server.streamCount()); }); });
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(verifier);
  mcp_http::StreamableHttpServer server(options);
  server.setRequestHandler(pingHandler());
  reentry->server.store(&server);

  std::optional<mcp_http::ServerResponse> response;
  if (!cm_support::completesWithin(kWait, [&server, &response]() -> void { response = server.handleRequest(bearerPost("valid-token")); }))
  {
    cm_support::failAndAbandon("the verifier's call back into the transport deadlocked (the transport lock is held around the verifier)");
  }

  REQUIRE(response.has_value());
  CHECK(response->statusCode == 200);
  CHECK(verifier->calls() == 1U);
  CHECK(reentry->error().empty());
  CHECK(reentry->result() == std::optional<std::string> {"0"});
}

TEST_CASE("http server: a stream-opened handler may call back into the transport", "[concurrency][gap][cm-prefix][GAP-P-305]")
{
  auto reentry = std::make_shared<Reentry>();
  mcp_http::StreamableHttpServer server;
  reentry->server.store(&server);
  server.setRequestHandler(listenHandler("listen-open"));
  server.setStreamOpenedHandler([reentry](const std::string &) -> void
                                { reentry->call([](mcp_http::StreamableHttpServer &target) -> std::string { return std::to_string(target.streamCount()); }); });

  std::optional<mcp_http::ServerResponse> response;
  if (!cm_support::completesWithin(kWait, [&server, &response]() -> void { response = server.handleRequest(listenRequest(301)); }))
  {
    cm_support::failAndAbandon("the stream-opened handler's call back into the transport deadlocked (the transport lock is held around it)");
  }

  REQUIRE(response.has_value());
  CHECK(response->statusCode == 200);
  CHECK(reentry->error().empty());
  // The stream exists when its opened handler runs.
  CHECK(reentry->result() == std::optional<std::string> {"1"});
}

// --- G-27: skipped not-opened reports ---------------------------------------------------------

TEST_CASE("http server: a request refused with 409 for a stream id in use leaves the open stream with that id untouched", "[concurrency][gap][GAP-P-307]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(listenHandler("listen-dup"));

  const mcp_http::ServerResponse first = server.handleRequest(listenRequest(303));
  REQUIRE(first.statusCode == 200);
  REQUIRE(first.sse.has_value());
  REQUIRE(first.sse->live != nullptr);

  const mcp_http::ServerResponse second = server.handleRequest(listenRequest(304));
  REQUIRE(second.statusCode == 409);

  // The open stream of the first request is untouched: whatever reports the refused stream as not
  // opened (row G-27) must not free or cancel the stream that holds the id.
  CHECK(server.enqueueServerMessageToStream("listen-dup", changeNotification()));
}

TEST_CASE("http server: a throwing stream-opened handler still reports the stream as not opened", "[concurrency][gap][cm-prefix][GAP-P-308]")
{
  const ClosedReports closed;
  mcp_http::StreamableHttpServer server;
  server.setStreamClosedHandler(closed.handler());
  server.setRequestHandler(listenHandler("listen-throw"));
  server.setStreamOpenedHandler([](const std::string &) -> void { throw std::runtime_error("activation failed"); });

  try
  {
    static_cast<void>(server.handleRequest(listenRequest(305)));
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a refusal by exception or by response is fine here
  {
  }

  CHECK(closed.ids() == std::vector<std::string> {"listen-throw"});
}

TEST_CASE("http server: a throwing stream-opened handler leaves no stream record behind", "[concurrency][gap][cm-prefix][GAP-N-302]")
{
  mcp_http::StreamableHttpServer server;
  server.setRequestHandler(listenHandler("listen-leak"));
  server.setStreamOpenedHandler([](const std::string &) -> void { throw std::runtime_error("activation failed"); });

  try
  {
    static_cast<void>(server.handleRequest(listenRequest(306)));
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a refusal by exception or by response is fine here
  {
  }

  CHECK(server.streamCount() == 0U);
}

// --- G-13: HttpServerRuntime lifecycle ----------------------------------------------------------

TEST_CASE("http runtime: stop() called from a request handler returns and the runtime stops", "[concurrency][gap][cm-prefix][GAP-P-309]")
{
  mcp_http::HttpServerRuntime runtime(runtimeOptions());
  auto entered = std::make_shared<std::promise<void>>();
  auto stopReturned = std::make_shared<std::promise<void>>();
  std::future<void> enteredSignal = entered->get_future();
  std::future<void> stopReturnedSignal = stopReturned->get_future();
  runtime.setRequestHandler(
    [&runtime, entered, stopReturned](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      entered->set_value();
      runtime.stop();
      stopReturned->set_value();
      return textResponse(200, "stopping");
    });
  runtime.start();

  std::future<Reply> reply = postAsync(runtime.localPort());
  if (enteredSignal.wait_for(kWait) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the request handler never ran");
  }

  if (stopReturnedSignal.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("stop() called on an I/O thread did not return: it joins the thread pool it runs on");
  }

  // A stop from outside afterwards completes the shutdown.
  if (!cm_support::completesWithin(kStopBound, [&runtime]() -> void { runtime.stop(); }))
  {
    cm_support::failAndAbandon("stop() from outside did not return after an I/O thread had called stop()");
  }

  CHECK_FALSE(runtime.isRunning());
  CHECK(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
}

TEST_CASE("http runtime: stop() called from a request handler while another handler runs returns after that handler finished", "[concurrency][gap][cm-prefix][GAP-P-312]")
{
  // Two workers plus the server thread. With workerThreadCount = 1 the second request below is not
  // served at all while the first handler is parked, which is a different defect.
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.workerThreadCount = 2U;
  mcp_http::HttpServerRuntime runtime(options);
  auto parkedEntered = std::make_shared<std::promise<void>>();
  auto stopperEntered = std::make_shared<std::promise<void>>();
  // Set when the stopping handler's stop() returned, to whether the parked handler had finished by then.
  auto stopReturned = std::make_shared<std::promise<bool>>();
  auto parkedFinished = std::make_shared<std::atomic<bool>>(false);
  auto release = std::make_shared<std::promise<void>>();
  std::future<void> parkedEnteredSignal = parkedEntered->get_future();
  std::future<void> stopperEnteredSignal = stopperEntered->get_future();
  std::future<bool> stopReturnedSignal = stopReturned->get_future();
  std::shared_future<void> releaseSignal = release->get_future().share();
  runtime.setRequestHandler(
    [&runtime, parkedEntered, stopperEntered, stopReturned, parkedFinished, releaseSignal](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.path == "/park")
      {
        parkedEntered->set_value();
        static_cast<void>(releaseSignal.wait_for(kStopBound * 3));
        parkedFinished->store(true);
        return textResponse(200, "parked");
      }

      stopperEntered->set_value();
      runtime.stop();
      stopReturned->set_value(parkedFinished->load());
      return textResponse(200, "stopping");
    });
  runtime.start();

  // One I/O thread is parked in a handler; another one calls stop().
  std::future<Reply> parkedReply = postAsync(runtime.localPort(), "{}", std::nullopt, "/park");
  if (parkedEnteredSignal.wait_for(kWait) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the parked handler never ran");
  }

  std::future<Reply> stopperReply = postAsync(runtime.localPort(), "{}", std::nullopt, "/stop");
  if (stopperEnteredSignal.wait_for(kWait) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the stopping handler never ran");
  }

  // stop() waits for a user handler that is running (plan 6.5, decision D8), so the parked handler is
  // released once the stopping handler is on its way into stop(). After that only the stopping
  // handler's own frame is left, and join() from inside a callback does not wait for it (plan 6.3).
  release->set_value();
  // plan 6.5: stop() is legal on every thread, including a handler; it must neither terminate nor self-join.
  if (stopReturnedSignal.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("stop() called on an I/O thread did not return after the other handler finished: it joins the thread pool it runs on");
  }

  // plan 6.5: when stop() returns, no handler is running except frames inside stop().
  CHECK(stopReturnedSignal.get());

  // A stop from outside afterwards completes the shutdown.
  if (!cm_support::completesWithin(kStopBound, [&runtime]() -> void { runtime.stop(); }))
  {
    cm_support::failAndAbandon("stop() from outside did not return after an I/O thread had called stop()");
  }

  CHECK_FALSE(runtime.isRunning());
  CHECK(parkedReply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK(stopperReply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
}

TEST_CASE("http runtime: destroying a moved-from runtime is harmless and the moved-to runtime serves", "[concurrency][gap][GAP-P-310]")
{
  auto movedFrom = std::make_unique<mcp_http::HttpServerRuntime>(runtimeOptions());
  movedFrom->setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "moved"); });
  mcp_http::HttpServerRuntime movedTo(std::move(*movedFrom));
  movedFrom.reset();

  movedTo.start();
  const Reply reply = post(movedTo.localPort());
  movedTo.stop();

  CHECK(reply.answered);
  CHECK(reply.status == 200U);
  CHECK(reply.body == "moved");
}

TEST_CASE("http runtime: move-assigning over a running runtime stops it before replacing it", "[concurrency][gap][GAP-P-311]")
{
  mcp_http::HttpServerRuntime target(runtimeOptions());
  target.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "old"); });
  target.start();
  const std::uint16_t oldPort = target.localPort();
  REQUIRE(post(oldPort).body == "old");

  mcp_http::HttpServerRuntime replacement(runtimeOptions());
  replacement.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "new"); });
  target = std::move(replacement);

  // The replaced runtime was stopped: its port no longer accepts connections.
  CHECK_FALSE(connectionAccepted(oldPort));

  target.start();
  const Reply reply = post(target.localPort());
  target.stop();
  CHECK(reply.body == "new");
}

// --- G-74: stop() latency ---------------------------------------------------------------------

namespace
{

/// Bound for a stop() with nothing to wait for (plan 6.5: no user callback runs and SDK waits are
/// cancellable, so the wait is bounded and short). A late stop today waits out a timed 2 s wait inside
/// stop() and cannot return sooner; a stop that has nothing to wait for stays far below this even on
/// a loaded sanitizer runner.
constexpr std::chrono::milliseconds kPromptStop {1500};
/// Start/stop cycles per case: whether stop() is late depends on a race inside stop() that the
/// test cannot force, so each case repeats the cycle and fails on the first late stop.
constexpr int kStopCycles = 5;

/// The runtime's default worker count (hardware concurrency), as a runner uses it.
auto defaultWorkerOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.workerThreadCount = 0U;
  return options;
}

auto timedStop(mcp_http::HttpServerRuntime &runtime) -> std::chrono::milliseconds
{
  const auto started = std::chrono::steady_clock::now();
  runtime.stop();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
}

}  // namespace

TEST_CASE("http runtime: stop() of a started idle runtime returns without waiting out the 2 s internal wait", "[concurrency][gap][cm-prefix][GAP-P-313]")
{
  for (int cycle = 0; cycle < kStopCycles; ++cycle)
  {
    mcp_http::HttpServerRuntime runtime(defaultWorkerOptions());
    runtime.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });
    runtime.start();

    const std::chrono::milliseconds elapsed = timedStop(runtime);
    UNSCOPED_INFO("cycle " << cycle << ": stop() of an idle runtime took " << elapsed.count() << " ms");
    REQUIRE_FALSE(runtime.isRunning());
    REQUIRE(elapsed < kPromptStop);
  }
}

TEST_CASE("http runtime: stop() after a served and finished request returns without waiting out the 2 s internal wait", "[concurrency][gap][cm-prefix][GAP-P-314]")
{
  for (int cycle = 0; cycle < kStopCycles; ++cycle)
  {
    mcp_http::HttpServerRuntime runtime(defaultWorkerOptions());
    runtime.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });
    runtime.start();
    const Reply reply = post(runtime.localPort());
    REQUIRE(reply.answered);
    REQUIRE(reply.body == "ok");

    const std::chrono::milliseconds elapsed = timedStop(runtime);
    UNSCOPED_INFO("cycle " << cycle << ": stop() after a finished request took " << elapsed.count() << " ms");
    REQUIRE_FALSE(runtime.isRunning());
    REQUIRE(elapsed < kPromptStop);
  }
}

TEST_CASE("http runtime: stop() with an open idle connection returns without waiting out the 2 s internal wait", "[concurrency][gap][GAP-P-315]")
{
  for (int cycle = 0; cycle < kStopCycles; ++cycle)
  {
    mcp_http::HttpServerRuntime runtime(defaultWorkerOptions());
    runtime.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });
    runtime.start();

    // A connection that never sends a request keeps a session read pending on the event loop.
    asio::io_context clientContext {1};
    beast::tcp_stream idle {clientContext};
    idle.expires_after(kClientTimeout);
    idle.connect({asio::ip::address_v4::loopback(), runtime.localPort()});
    // A finished request proves the runtime has accepted connections; the idle one was accepted first.
    REQUIRE(post(runtime.localPort()).body == "ok");

    const std::chrono::milliseconds elapsed = timedStop(runtime);
    UNSCOPED_INFO("cycle " << cycle << ": stop() with an open idle connection took " << elapsed.count() << " ms");
    REQUIRE_FALSE(runtime.isRunning());
    REQUIRE(elapsed < kPromptStop);

    // The stop closed the idle connection.
    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> response;
    beast::error_code readError;
    beast_http::read(idle, buffer, response, readError);
    CHECK(readError);
  }
}

// --- G-76: I/O threads the event loop does not use --------------------------------------------

namespace
{

/// What a second connection saw while the first connection's handler was parked.
struct ParkedProbe
{
  bool parkedEntered = false;
  bool secondAnsweredWhileParked = false;
  Reply second;
  Reply parked;
};

/// Releases the parked handler, at the latest when it goes out of scope.
class ReleaseLatch
{
public:
  ReleaseLatch() = default;
  ~ReleaseLatch() { open(); }
  ReleaseLatch(const ReleaseLatch &) = delete;
  ReleaseLatch(ReleaseLatch &&) = delete;
  auto operator=(const ReleaseLatch &) -> ReleaseLatch & = delete;
  auto operator=(ReleaseLatch &&) -> ReleaseLatch & = delete;

  [[nodiscard]] auto signal() const -> std::shared_future<void> { return signal_; }

  auto open() noexcept -> void
  {
    if (std::exchange(opened_, true))
    {
      return;
    }

    try
    {
      promise_.set_value();
    }
    catch (...)  // NOLINT(bugprone-empty-catch) - set at most once; nothing else can fail here
    {
    }
  }

private:
  std::promise<void> promise_;
  std::shared_future<void> signal_ = promise_.get_future().share();
  bool opened_ = false;
};

/// Parks the handler of a first connection on a latch, then sends a request on a second
/// connection and records whether it is answered while the first handler is still parked.
auto probeWhileParked(std::size_t workerThreadCount) -> ParkedProbe
{
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.workerThreadCount = workerThreadCount;
  mcp_http::HttpServerRuntime runtime(options);
  // Declared after the runtime: on any exit the latch opens before the runtime's stop() joins.
  ReleaseLatch release;
  auto parkedEntered = std::make_shared<std::promise<void>>();
  std::future<void> parkedEnteredSignal = parkedEntered->get_future();
  runtime.setRequestHandler(
    [parkedEntered, releaseSignal = release.signal()](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.path == "/park")
      {
        parkedEntered->set_value();
        static_cast<void>(releaseSignal.wait_for(kStopBound * 3));
        return textResponse(200, "parked");
      }

      return textResponse(200, "now");
    });
  runtime.start();

  ParkedProbe probe;
  std::future<Reply> parkedReply = postAsync(runtime.localPort(), "{}", std::nullopt, "/park");
  probe.parkedEntered = parkedEnteredSignal.wait_for(kWait) == std::future_status::ready;
  if (probe.parkedEntered)
  {
    std::future<Reply> secondReply = postAsync(runtime.localPort(), "{}", std::nullopt, "/now");
    probe.secondAnsweredWhileParked = secondReply.wait_for(kWait) == std::future_status::ready;
    release.open();
    probe.second = secondReply.get();
  }

  release.open();
  probe.parked = parkedReply.get();
  runtime.stop();
  return probe;
}

}  // namespace

TEST_CASE("http runtime: with one worker a second connection is answered while another connection's handler is parked", "[concurrency][gap][cm-prefix][GAP-P-316]")
{
  const ParkedProbe probe = probeWhileParked(1U);
  REQUIRE(probe.parkedEntered);
  CHECK(probe.secondAnsweredWhileParked);
  // Once the parked handler returns, the second request is answered: it was held, not lost.
  CHECK(probe.second.answered);
  CHECK(probe.second.body == "now");
  CHECK(probe.parked.body == "parked");
}

TEST_CASE("http runtime: with two workers a second connection is answered while another connection's handler is parked", "[concurrency][gap][GAP-P-317]")
{
  const ParkedProbe probe = probeWhileParked(2U);
  REQUIRE(probe.parkedEntered);
  CHECK(probe.secondAnsweredWhileParked);
  CHECK(probe.second.answered);
  CHECK(probe.second.body == "now");
  CHECK(probe.parked.body == "parked");
}

// --- G-34: resume functions that outlive the runtime ----------------------------------------------

TEST_CASE("http runtime: a resume function kept past stop and destruction runs nothing when called and dropped on another thread", "[concurrency][gap][GAP-N-303]")
{
  const KeptResumes kept;
  auto runtime = std::make_unique<mcp_http::HttpServerRuntime>(runtimeOptions());
  runtime->setDeferrableRequestHandler(kept.handler());
  runtime->start();

  std::future<Reply> reply = postAsync(runtime->localPort());
  REQUIRE(kept.awaitOne());

  runtime->stop();
  REQUIRE(reply.wait_for(kWait) == std::future_status::ready);
  runtime.reset();

  mcp_http::HttpResumeFunction resume = kept.take();
  REQUIRE(resume);
  auto ran = std::make_shared<std::atomic<bool>>(false);
  auto token = std::make_shared<int>(0);
  const std::weak_ptr<int> continuationAlive = token;
  std::thread foreign(
    [resume = std::move(resume), ran, token = std::move(token)]() mutable -> void
    {
      resume(
        [ran, token]() -> mcp_http::ServerResponse
        {
          ran->store(true);
          return textResponse(200, "late");
        });
      token.reset();
      // The last reference to the resume function, and with it to the stopped runtime's event loop, ends here.
      resume = nullptr;
    });
  foreign.join();

  CHECK_FALSE(ran->load());
  CHECK(continuationAlive.expired());
  CHECK_FALSE(reply.get().status == 200U);
}

TEST_CASE("http runtime: a verification task kept past stop and destruction runs no request handler when it completes on another thread", "[concurrency][gap][GAP-N-304]")
{
  auto verifier = std::make_shared<RecordingVerifier>();
  auto kept = std::make_shared<KeptTasks>();
  auto handlerRan = std::make_shared<std::atomic<bool>>(false);

  mcp_http::StreamableHttpServerOptions transportOptions;
  transportOptions.http.authorization = authorizationOptions(verifier);
  transportOptions.http.authorization->tokenVerificationExecutor = [kept](std::function<void()> task) -> void { kept->keep(std::move(task)); };
  auto transport = std::make_unique<mcp_http::StreamableHttpServer>(transportOptions);
  transport->setRequestHandler(
    [handlerRan](const mcp::jsonrpc::RequestContext &context, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      handlerRan->store(true);
      return pingHandler()(context, request);
    });

  auto runtime = std::make_unique<mcp_http::HttpServerRuntime>(runtimeOptions());
  mcp_http::StreamableHttpServer *const transportPointer = transport.get();
  runtime->setDeferrableRequestHandler(
    [transportPointer](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    { return transportPointer->handleRequestDeferrable(request, resume); });
  runtime->start();

  std::future<Reply> reply = postAsync(runtime->localPort(), pingBody(7), std::string("kept-token"));
  REQUIRE(kept->awaitOne());

  // Torn down in the runner's order: the runtime first, then the transport.
  runtime->stop();
  REQUIRE(reply.wait_for(kWait) == std::future_status::ready);
  runtime.reset();
  transport.reset();

  std::function<void()> task = kept->take();
  REQUIRE(task);
  std::thread executor(
    [task = std::move(task)]() mutable -> void
    {
      task();
      // The last reference to the completion, its resume function and the stopped runtime's event loop ends here.
      task = nullptr;
    });
  executor.join();

  // Whether the verifier still runs for a task its executor kept is row G-79, not this case: nothing is asserted about it here.
  CHECK_FALSE(handlerRan->load());
  CHECK_FALSE(reply.get().status == 200U);
}

// --- G-13: failed serverThread_ and worker-thread creation in start() ------------------------------

TEST_CASE("http runtime: start throws without terminating or leaving a bound port when a server or worker thread cannot be created", "[concurrency][gap][GAP-P-318]")
{
#ifdef MCP_GAP_NO_ALLOCATION_INJECTION
  SUCCEED("not under AddressSanitizer or Windows DLL builds: the case needs the replaced global operator new");
#else
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.workerThreadCount = 4U;
  mcp_http::HttpServerRuntime runtime(options);
  runtime.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });

  // Part 1: failure on the caller thread while creating serverThread_ or its startup promise.
  int callerThrowCount = 0;
  for (long failAt = 1; failAt <= 6; ++failAt)
  {
    bool threw = false;
    gap_http_allocation::failAfter = failAt;
    try
    {
      runtime.start();
    }
    catch (const std::exception &)
    {
      threw = true;
    }
    gap_http_allocation::failAfter = 0;

    if (threw)
    {
      ++callerThrowCount;
      INFO("caller failAt=" << failAt);
      CHECK_FALSE(runtime.isRunning());
      CHECK(runtime.localPort() == 0U);
    }
    else
    {
      runtime.stop();
    }
  }
  CHECK(callerThrowCount >= 1);

  // Part 2: failure on serverThread_ after io_context + acceptor + acceptStrand
  // are constructed (Boost.Asio 1.90's strand_executor_service::create_implementation
  // leaves strand_impl::service_ null if `new detail::mutex` throws before line 78,
  // so the sweep starts right after the strand's construction allocations).
  const long beforeCalibration = gap_http_allocation::allocations;
  {
    const auto calibrationContext = std::make_shared<asio::io_context>(4);
    asio::ip::tcp::acceptor calibrationAcceptor(*calibrationContext);
    const auto calibrationStrand = asio::make_strand(calibrationContext->get_executor());
    static_cast<void>(calibrationAcceptor);
    static_cast<void>(calibrationStrand);
  }
  const long afterStrandAllocations = gap_http_allocation::allocations - beforeCalibration;

  int workerSpawnThrowCount = 0;
  gap_http_allocation::callerThreadId = std::this_thread::get_id();
  for (long failAt = afterStrandAllocations + 1; failAt <= afterStrandAllocations + 24; ++failAt)
  {
    bool threw = false;
    gap_http_allocation::foreignFailAfter.store(failAt, std::memory_order_relaxed);
    gap_http_allocation::armNextForeignThread.store(true, std::memory_order_release);
    try
    {
      runtime.start();
    }
    catch (const std::exception &)
    {
      threw = true;
    }
    gap_http_allocation::armNextForeignThread.store(false, std::memory_order_release);
    gap_http_allocation::foreignFailAfter.store(0, std::memory_order_relaxed);

    if (threw)
    {
      ++workerSpawnThrowCount;
      INFO("serverThread failAt=" << failAt);
      CHECK_FALSE(runtime.isRunning());
      CHECK(runtime.localPort() == 0U);
    }
    else
    {
      runtime.stop();
    }
  }
  CHECK(workerSpawnThrowCount >= 4);

  // After all failed starts, the same runtime starts cleanly and serves requests.
  runtime.start();
  REQUIRE(runtime.isRunning());
  REQUIRE(runtime.localPort() != 0U);
  const Reply reply = postAsync(runtime.localPort()).get();
  CHECK(reply.answered);
  CHECK(reply.status == 200U);
  CHECK(reply.body == "ok");
  runtime.stop();
  CHECK_FALSE(runtime.isRunning());
#endif
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

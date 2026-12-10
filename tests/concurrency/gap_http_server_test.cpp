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
/// Bound for HttpServerRuntime::stop(): it waits for cancellable SDK operations and
/// for running request-handler frames, never for a fixed duration.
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
  // workerThreadCount is runner-only since the runtime migration: the standalone
  // runtime takes its I/O thread count from the runtime it is given.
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

TEST_CASE("http server: a verification waiting on its executor does not block other calls into the transport", "[concurrency][gap][GAP-N-301]")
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

TEST_CASE("http server: a required-scopes resolver may call back into the transport", "[concurrency][gap][GAP-P-303]")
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

TEST_CASE("http server: a token verifier may call back into the transport", "[concurrency][gap][GAP-P-304]")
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

TEST_CASE("http server: a stream-opened handler may call back into the transport", "[concurrency][gap][GAP-P-305]")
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

TEST_CASE("http server: a throwing stream-opened handler still reports the stream as not opened", "[concurrency][gap][GAP-P-308]")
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

TEST_CASE("http server: a throwing stream-opened handler leaves no stream record behind", "[concurrency][gap][GAP-N-302]")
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

TEST_CASE("http runtime: stop() called from a request handler returns and the runtime stops", "[concurrency][gap][GAP-P-309]")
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

TEST_CASE("http runtime: stop() called from a request handler while another handler runs returns after that handler finished", "[concurrency][gap][GAP-P-312]")
{
  mcp_http::HttpServerRuntime runtime(runtimeOptions());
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

TEST_CASE("http runtime: a stop called from the runtime's single I/O thread returns and the port is released", "[concurrency][gap][cm-prefix][GAP-P-319]")
{
  // G-13 residual (single I/O thread): stop() dispatches the acceptor close to the
  // accept strand and used to wait for it on the handler-scope join. A caller that is
  // itself running an I/O handler of the runtime is the thread the queued close needs:
  // waiting for it blocked the very thread that had to deliver the close, so the stop
  // self-deadlocked. The legal configuration is a standalone runtime on exactly one I/O
  // thread; the stop reaches that thread through a resume continuation, which the
  // session strand (the runtime's single I/O thread) runs.
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> ioRuntime = mcp::runtime::Runtime::create(runtimeConfig);

  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = ioRuntime;
  mcp_http::HttpServerRuntime runtime(options);
  // Declared after the runtime: the single-I/O runtime outlives every operation of it.
  auto stopReturned = std::make_shared<std::promise<void>>();
  std::future<void> stopReturnedSignal = stopReturned->get_future();
  runtime.setDeferrableRequestHandler(
    [&runtime, stopReturned](const std::shared_ptr<const mcp_http::ServerRequest> &, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      // The resume posts the continuation to the session strand, so it runs on the
      // runtime's single I/O thread - the stop below is called from that thread.
      resume(
        [&runtime, stopReturned]() -> mcp_http::ServerResponse
        {
          runtime.stop();
          stopReturned->set_value();
          return textResponse(200, "stopped");
        });
      return std::nullopt;
    });
  runtime.start();

  std::future<Reply> reply = postAsync(runtime.localPort());
  if (stopReturnedSignal.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("stop() called from the single I/O thread did not return: it waits for the acceptor close that only that thread can run");
  }

  CHECK_FALSE(runtime.isRunning());

  // The dispatched close runs when the I/O thread next yields to the event loop: the
  // port stops accepting within the bound.
  bool portReleased = false;
  const auto deadline = std::chrono::steady_clock::now() + kStopBound;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (!connectionAccepted(runtime.localPort()))
    {
      portReleased = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(portReleased);
  CHECK(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
}

TEST_CASE("http runtime: a stop called from inside a frame-holding handler returns and the handler's answer is delivered", "[concurrency][gap][cm-prefix][GAP-P-320]")
{
  // G-13 family (frame-hold self-join, H3b backlog invariant 3): the frame-holding
  // deferral form holds a handler-scope lease across the deferral; a stop() called
  // from inside the handler used to wait for that lease and self-deadlock (the
  // deferred-token matrix cells' origin family). The invocation now covers its
  // handler with a stack frame, so the stop's join excludes the caller's own frame
  // and returns; the handler's own request is then answered: its delivery proceeds
  // (cancel() skips the in-flight invocation).
  mcp_http::HttpServerRuntime runtime(runtimeOptions());
  auto stopReturned = std::make_shared<std::promise<void>>();
  std::future<void> stopReturnedSignal = stopReturned->get_future();
  runtime.setFrameHoldingDeferrableRequestHandler(
    [&runtime, stopReturned](const std::shared_ptr<const mcp_http::ServerRequest> &, const mcp_http::HttpResumeFunction &) -> std::optional<mcp_http::ServerResponse>
    {
      runtime.stop();
      stopReturned->set_value();
      return textResponse(200, "stopping");
    });
  runtime.start();

  std::future<Reply> reply = postAsync(runtime.localPort());
  if (stopReturnedSignal.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("stop() called from inside a frame-holding handler did not return: it waits for the caller's own handler-scope lease");
  }

  CHECK_FALSE(runtime.isRunning());

  // The handler's own request is answered after the stop: its delivery proceeds.
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  // future::get() moves the value out and empties the future: read it once.
  const Reply received = reply.get();
  CHECK(received.answered);
  CHECK(received.status == 200U);
  CHECK(received.body == "stopping");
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

/// The default options of a standalone runtime: workerThreadCount is runner-only since
/// the runtime migration, so the default (0) governs nothing here.
auto defaultWorkerOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options = runtimeOptions();
  return options;
}

auto timedStop(mcp_http::HttpServerRuntime &runtime) -> std::chrono::milliseconds
{
  const auto started = std::chrono::steady_clock::now();
  runtime.stop();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
}

}  // namespace

TEST_CASE("http runtime: stop() of a started idle runtime returns without waiting out the 2 s internal wait", "[concurrency][gap][GAP-P-313]")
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

TEST_CASE("http runtime: stop() after a served and finished request returns without waiting out the 2 s internal wait", "[concurrency][gap][GAP-P-314]")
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
/// The server runs on an explicit runtime with @p ioThreads I/O threads: workerThreadCount
/// is runner-only since the runtime migration, so a standalone runtime takes its I/O thread
/// count from the runtime it is given (the G-76 re-point).
auto probeWhileParked(std::size_t ioThreads) -> ParkedProbe
{
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = ioThreads;
  const std::shared_ptr<mcp::runtime::Runtime> ioRuntime = mcp::runtime::Runtime::create(runtimeConfig);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = ioRuntime;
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

// The single-I/O-thread claim is real since the re-point: the runtime runs its I/O on one
// thread, yet a parked handler (off the I/O thread) does not stop the second connection
// from being accepted and answered.
TEST_CASE("http runtime: with one I/O thread a second connection is answered while another connection's handler is parked", "[concurrency][gap][cm-prefix][GAP-P-316]")
{
  const ParkedProbe probe = probeWhileParked(1U);
  REQUIRE(probe.parkedEntered);
  CHECK(probe.secondAnsweredWhileParked);
  // Once the parked handler returns, the second request is answered: it was held, not lost.
  CHECK(probe.second.answered);
  CHECK(probe.second.body == "now");
  CHECK(probe.parked.body == "parked");
}

TEST_CASE("http runtime: with two I/O threads a second connection is answered while another connection's handler is parked", "[concurrency][gap][GAP-P-317]")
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

// --- G-13: a failed start leaves nothing behind --------------------------------------------------

TEST_CASE("http runtime: a start that cannot bind throws and leaves no bound port behind, and the runtime starts cleanly afterwards", "[concurrency][gap][GAP-P-318]")
{
  // Occupy a port with a first runtime so a second bind to it must fail. The migration removed
  // the thread-spawn failures this case used to inject; a failed start must equally leave nothing
  // behind — no listening socket, no stale port, no half-built accept chain.
  mcp_http::HttpServerRuntime blocker(runtimeOptions());
  blocker.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });
  blocker.start();
  const std::uint16_t occupiedPort = blocker.localPort();
  REQUIRE(occupiedPort != 0U);

  mcp_http::HttpServerOptions options = runtimeOptions();
  options.endpoint.port = occupiedPort;
  mcp_http::HttpServerRuntime runtime(options);
  runtime.setRequestHandler([](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return textResponse(200, "ok"); });

  bool threw = false;
  try
  {
    runtime.start();
  }
  catch (const std::exception &)
  {
    threw = true;
  }
  REQUIRE(threw);
  REQUIRE_FALSE(runtime.isRunning());
  REQUIRE(runtime.localPort() == 0U);

  // The failed start did not disturb the runtime that holds the port.
  const Reply occupied = post(occupiedPort);
  REQUIRE(occupied.answered);
  REQUIRE(occupied.body == "ok");

  // Once the port is free, the same runtime starts cleanly and serves requests.
  blocker.stop();
  runtime.start();
  REQUIRE(runtime.isRunning());
  REQUIRE(runtime.localPort() == occupiedPort);
  const Reply reply = postAsync(runtime.localPort()).get();
  REQUIRE(reply.answered);
  REQUIRE(reply.status == 200U);
  REQUIRE(reply.body == "ok");
  runtime.stop();
  REQUIRE_FALSE(runtime.isRunning());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

// Regressions for the HTTP server transport and runtime rows of the gap inventory
// (.mydocs/plans/plan-concurrency-model.md, Appendix A): G-01, G-13, G-26, G-27, G-34, G-74.
//
// Every case asserts the behaviour the plan wants after the fix. A case tagged
// [cm-prefix] does not pass on the code it was written against; the registry
// (tests/extensions/registry/gap_http_server.json) records which ones.

#include <array>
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

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/transport/all.hpp>

#include "cm_runner_form.hpp"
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

/// What one client saw: the status, body and WWW-Authenticate challenge, or nothing when the
/// connection ended without a response.
struct Reply
{
  bool answered = false;
  unsigned status = 0;
  std::string body;
  std::string challenge;
};

auto roundTrip(beast_http::verb method, std::uint16_t port, std::string body, std::optional<std::string> bearerToken, const std::string &target) -> Reply
{
  Reply reply;
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(kClientTimeout);
    stream.connect({asio::ip::address_v4::loopback(), port});

    beast_http::request<beast_http::string_body> request {method, target, 11};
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
    reply.challenge = std::string(response[beast_http::field::www_authenticate]);
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the connection ended without a response
  {
  }

  return reply;
}

auto post(std::uint16_t port, std::string body = "{}", std::optional<std::string> bearerToken = std::nullopt, const std::string &target = "/mcp") -> Reply
{
  return roundTrip(beast_http::verb::post, port, std::move(body), std::move(bearerToken), target);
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

TEST_CASE("http runtime: a stop called from the runtime's single I/O thread returns and the port is released", "[concurrency][gap][GAP-P-319]")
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

TEST_CASE("http runtime: a stop called from inside a frame-holding handler returns and the handler's answer is delivered", "[concurrency][gap][GAP-P-320]")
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
TEST_CASE("http runtime: with one I/O thread a second connection is answered while another connection's handler is parked", "[concurrency][gap][GAP-P-316]")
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

// --- Second-pass re-deferral on the runner's request form -------------------------------------------

namespace
{

/// Bound for the hold of a pass's result (cm_support::LateFirstPassResult).
constexpr std::chrono::milliseconds kHoldLimit {5000};
/// How long a case holds a pass of a deferred request on its way before it concludes that stop()
/// waits for that pass: stop()'s cancel reaches the request's connection well within it, and a
/// stop() that settled the request under the pass returns within it.
constexpr std::chrono::milliseconds kStopRaceHold {500};

/// Accepts every token, grants mcp:read and mcp:write, and counts its calls.
class GrantingVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest & /*request*/) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    calls_.fetch_add(1U);
    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    result.authorizationContext.grantedScopes.values = {"mcp:read", "mcp:write"};
    return result;
  }

  [[nodiscard]] auto calls() const -> std::size_t { return calls_.load(); }

private:
  mutable std::atomic<std::size_t> calls_ {0U};
};

/// A server whose verification executor runs each task at once on the thread that hands it over:
/// every request is deferred for its verification and resumed before the pass that deferred it
/// returns.
auto deferringServer(const std::shared_ptr<GrantingVerifier> &verifier, mcp::auth::OAuthRequiredScopeResolver scopes = {}) -> std::shared_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(verifier);
  options.http.authorization->protectedResourceMetadata.scopesSupported.values = {"mcp:read", "mcp:write"};
  options.http.authorization->tokenVerificationExecutor = [](const std::function<void()> &task) -> void { task(); };
  options.http.authorization->requiredScopesResolver = std::move(scopes);
  return std::make_shared<mcp_http::StreamableHttpServer>(options);
}

auto scopeSet(std::vector<std::string> values) -> mcp::auth::OAuthScopeSet
{
  mcp::auth::OAuthScopeSet scopes;
  scopes.values = std::move(values);
  return scopes;
}

/// The first call requires "mcp:read", every later call "mcp:read mcp:write": the second pass of a
/// deferred request no longer matches its verification and verifies again, once.
auto scopesWidenedAfterFirstCall() -> mcp::auth::OAuthRequiredScopeResolver
{
  const auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
  return [calls](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) -> mcp::auth::OAuthScopeSet
  { return calls->fetch_add(1U) == 0U ? scopeSet({"mcp:read"}) : scopeSet({"mcp:read", "mcp:write"}); };
}

/// Every call requires other scopes than the call before it: no verification matches the pass
/// that follows it.
auto scopesChangingOnEveryCall() -> mcp::auth::OAuthRequiredScopeResolver
{
  const auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
  return [calls](const mcp::auth::OAuthAuthorizationRequestContext & /*request*/) -> mcp::auth::OAuthScopeSet
  { return calls->fetch_add(1U) % 2U == 0U ? scopeSet({"mcp:read"}) : scopeSet({"mcp:read", "mcp:write"}); };
}

auto pingResult(const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
{
  mcp_http::StreamableRequestResult result;
  mcp::jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = mcp::jsonrpc::JsonValue::object();
  result.response = response;
  return result;
}

/// Defers every request and answers it from a task on the runtime's handler executor, as the
/// runner's ServerCore::asyncHandleRequest does. Holds the runtime weakly: the server must not
/// own the runtime its continuations run on.
auto answerOnHandlerExecutor(const std::shared_ptr<mcp::runtime::Runtime> &runtime) -> mcp_http::StreamableDeferrableRequestHandler
{
  const std::weak_ptr<mcp::runtime::Runtime> weakRuntime = runtime;
  return [weakRuntime](const mcp::jsonrpc::RequestContext & /*context*/,
                       const mcp::jsonrpc::Request &request,
                       mcp_http::StreamableRequestResume resume) -> std::optional<mcp_http::StreamableRequestResult>
  {
    const std::shared_ptr<mcp::runtime::Runtime> owner = weakRuntime.lock();
    if (!owner)
    {
      return pingResult(request);
    }

    asio::post(owner->handlerExecutor(), [request, resume = std::move(resume)]() -> void { resume(pingResult(request)); });
    return std::nullopt;
  };
}

/// A request handler that defers every request and answers it only when the case calls
/// answerAll(). Requests still deferred when this object is destroyed are never answered.
class HeldStreamableAnswers
{
public:
  HeldStreamableAnswers() = default;
  HeldStreamableAnswers(const HeldStreamableAnswers &) = delete;
  HeldStreamableAnswers(HeldStreamableAnswers &&) = delete;
  auto operator=(const HeldStreamableAnswers &) -> HeldStreamableAnswers & = delete;
  auto operator=(HeldStreamableAnswers &&) -> HeldStreamableAnswers & = delete;

  /// A kept resume reaches the server that keeps this handler; dropping the resumes ends that cycle.
  ~HeldStreamableAnswers()
  {
    std::vector<Held> held;
    {
      const std::scoped_lock lock(state_->mutex);
      held.swap(state_->held);
    }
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
        state->held.push_back(Held {request, std::move(resume)});
      }
      state->changed.notify_all();
      return std::nullopt;
    };
  }

  /// Waits (at most kWait) until the handler deferred a request.
  [[nodiscard]] auto awaitDeferred() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kWait, [this]() -> bool { return !state_->held.empty(); });
  }

  /// Answers every deferred request with its ping result, on the calling thread.
  auto answerAll() const -> void
  {
    std::vector<Held> held;
    {
      const std::scoped_lock lock(state_->mutex);
      held.swap(state_->held);
    }

    for (const Held &entry : held)
    {
      entry.resume(pingResult(entry.request));
    }
  }

private:
  struct Held
  {
    mcp::jsonrpc::Request request;
    mcp_http::StreamableRequestResume resume;
  };

  struct State
  {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Held> held;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

auto hasJsonRpcResult(const Reply &reply) -> bool
{
  return reply.body.find("\"jsonrpc\"") != std::string::npos && reply.body.find("\"result\"") != std::string::npos;
}

}  // namespace

TEST_CASE("http runtime: a second pass whose handler defers delivers the handler's answer when the pass's own result reaches the connection after it", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier);
  server->setDeferrableRequestHandler(answerOnHandlerExecutor(runtime));
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const cm_support::LateFirstPassResult order(kHoldLimit);
  order.install(httpRuntime, server);
  httpRuntime.start();

  const Reply reply = post(httpRuntime.localPort(), pingBody(1), std::string("token"));
  // The second pass deferred the request again (its handler defers), and its result reached
  // the connection after the handler's answer had.
  const bool ordered = order.firstPostedLast();
  httpRuntime.stop();

  REQUIRE(ordered);
  REQUIRE(reply.answered);
  CHECK(reply.status == 200U);
  CHECK(hasJsonRpcResult(reply));
  CHECK(verifier->calls() == 1U);
}

TEST_CASE("http runtime: a second pass that verifies again delivers the answer when the pass's own result reaches the connection after it", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier, scopesWidenedAfterFirstCall());
  server->setRequestHandler(pingHandler());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const cm_support::LateFirstPassResult order(kHoldLimit);
  order.install(httpRuntime, server);
  httpRuntime.start();

  const Reply reply = post(httpRuntime.localPort(), pingBody(1), std::string("token"));
  // The second pass deferred the request again (it verifies again), and its result reached the
  // connection after the answer of the pass that ran with the repeated verification.
  const bool ordered = order.firstPostedLast();
  httpRuntime.stop();

  REQUIRE(ordered);
  REQUIRE(reply.answered);
  CHECK(reply.status == 200U);
  CHECK(hasJsonRpcResult(reply));
  CHECK(verifier->calls() == 2U);
}

TEST_CASE("http runtime: a request whose repeated verification does not match it either is refused with 401 invalid_token instead of being verified again", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier, scopesChangingOnEveryCall());
  server->setRequestHandler(pingHandler());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  // Ends a request that is verified over and over well before the client gives up.
  options.deferredRequestTimeout = std::chrono::seconds(5);
  mcp_http::HttpServerRuntime httpRuntime(options);
  cm_support::installRunnerForm(httpRuntime, server);
  httpRuntime.start();

  const Reply reply = post(httpRuntime.localPort(), pingBody(1), std::string("token"));
  httpRuntime.stop();

  REQUIRE(reply.answered);
  CHECK(reply.status == 401U);
  CHECK(reply.challenge.find("error=\"invalid_token\"") != std::string::npos);
  // The first pass's verification and the second pass's repeated one.
  CHECK(verifier->calls() == 2U);
}

// --- What a deferred pass holds, and the answers application results enter the delivery as ---------

namespace
{

/// Grants every token, never at once: each verification is parked with its completion until
/// completeAll() completes it, which a case may never do.
class ParkingVerifier final : public mcp::auth::OAuthAsyncTokenVerifier
{
public:
  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest & /*request*/) const -> mcp::auth::OAuthTokenVerificationResult override { return granted(); }

  auto verifyTokenAsync(const mcp::auth::OAuthTokenVerificationRequest & /*request*/, mcp::auth::OAuthTokenVerificationCallback completion) const
    -> std::optional<mcp::auth::OAuthTokenVerificationResult> override
  {
    {
      const std::scoped_lock lock(mutex_);
      parked_.push_back(std::move(completion));
    }
    arrived_.notify_all();
    return std::nullopt;
  }

  [[nodiscard]] auto parked() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return parked_.size();
  }

  /// Waits (at most kWait) until a verification is parked.
  [[nodiscard]] auto awaitParked() const -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, kWait, [this]() -> bool { return !parked_.empty(); });
  }

  /// Completes every parked verification on the calling thread.
  auto completeAll() const -> void
  {
    std::vector<mcp::auth::OAuthTokenVerificationCallback> completions;
    {
      const std::scoped_lock lock(mutex_);
      completions.swap(parked_);
    }

    for (const mcp::auth::OAuthTokenVerificationCallback &completion : completions)
    {
      completion(granted());
    }
  }

private:
  static auto granted() -> mcp::auth::OAuthTokenVerificationResult
  {
    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "principal-a";
    result.authorizationContext.grantedScopes.values = {"mcp:read", "mcp:write"};
    return result;
  }

  mutable std::mutex mutex_;
  mutable std::condition_variable arrived_;
  mutable std::vector<mcp::auth::OAuthTokenVerificationCallback> parked_;
};

/// A server whose verifications go to @p verifier, so that every request is deferred until it
/// completes them. The verifier is reachable only through @p verifier and the server.
auto parkingServer(const std::shared_ptr<ParkingVerifier> &verifier, mcp::auth::OAuthRequiredScopeResolver scopes = {}) -> std::shared_ptr<mcp_http::StreamableHttpServer>
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(verifier);
  options.http.authorization->protectedResourceMetadata.scopesSupported.values = {"mcp:read", "mcp:write"};
  options.http.authorization->requiredScopesResolver = std::move(scopes);
  return std::make_shared<mcp_http::StreamableHttpServer>(options);
}

constexpr std::string_view kStatusZeroRoutePath = "/mcp/status-zero";

/// A GET route behind authorization whose handler answers status 0, which is no HTTP status code.
auto statusZeroRoute() -> mcp_http::HttpRoute
{
  mcp_http::HttpRoute route;
  route.path = std::string(kStatusZeroRoutePath);
  route.handler = [](const mcp_http::ServerRequest & /*request*/) -> mcp_http::ServerResponse { return textResponse(0, "status zero"); };
  return route;
}

auto getStatusZeroRoute(std::uint16_t port) -> Reply
{
  return roundTrip(beast_http::verb::get, port, {}, std::string("token"), std::string(kStatusZeroRoutePath));
}

/// Bound for a request the deferred wait keeps standing: it then ends in the deadline's 503,
/// well before the client gives up.
constexpr std::chrono::seconds kStandingWaitDeadline {5};

}  // namespace

TEST_CASE("http server: a request parked on a verification that never completes keeps neither the server nor its verifier alive once every handle is dropped", "[concurrency][gap]")
{
  auto verifier = std::make_shared<ParkingVerifier>();
  const std::weak_ptr<const ParkingVerifier> verifierAlive = verifier;
  std::shared_ptr<mcp_http::StreamableHttpServer> server = parkingServer(verifier);
  // Owned by the server's request handler: it lives as long as the server's state does.
  auto serverToken = std::make_shared<int>(0);
  const std::weak_ptr<int> serverAlive = serverToken;
  server->setRequestHandler(
    [serverToken](const mcp::jsonrpc::RequestContext & /*context*/, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      static_cast<void>(serverToken);
      return pingResult(request);
    });
  serverToken.reset();
  // Owned by the request's resume function: it lives as long as the request's connection does.
  auto connectionToken = std::make_shared<int>(0);
  const std::weak_ptr<int> connectionAlive = connectionToken;

  const auto request = std::make_shared<const mcp_http::ServerRequest>(bearerPost("token"));
  const std::optional<mcp_http::ServerResponse> answer =
    server->handleRequestDeferrable(request, [connectionToken](const mcp_http::HttpResponseContinuation & /*continuation*/) -> void { static_cast<void>(connectionToken); });
  connectionToken.reset();
  REQUIRE_FALSE(answer.has_value());
  REQUIRE(verifier->parked() == 1U);

  server.reset();
  verifier.reset();

  CHECK(serverAlive.expired());
  CHECK(verifierAlive.expired());
  CHECK(connectionAlive.expired());
}

TEST_CASE("http server: a verification that completes after the server's last handle was dropped answers its request 503 shutting down", "[concurrency][gap]")
{
  const auto verifier = std::make_shared<ParkingVerifier>();
  std::shared_ptr<mcp_http::StreamableHttpServer> server = parkingServer(verifier);
  server->setRequestHandler(pingHandler());
  const auto delivered = std::make_shared<std::vector<mcp_http::HttpResponseContinuation>>();

  const auto request = std::make_shared<const mcp_http::ServerRequest>(bearerPost("token"));
  const std::optional<mcp_http::ServerResponse> answer =
    server->handleRequestDeferrable(request, [delivered](mcp_http::HttpResponseContinuation continuation) -> void { delivered->push_back(std::move(continuation)); });
  REQUIRE_FALSE(answer.has_value());
  REQUIRE(verifier->parked() == 1U);

  server.reset();
  verifier->completeAll();

  REQUIRE(delivered->size() == 1U);
  // The continuation reaches the resume function that delivered it: taken out first, so that
  // nothing is left holding it once it ran.
  const mcp_http::HttpResponseContinuation continuation = std::move(delivered->front());
  delivered->clear();
  const mcp_http::ServerResponse late = continuation();
  CHECK(late.statusCode == 503U);
  CHECK(late.body == "Server is shutting down.");
}

TEST_CASE("http server: releasing the server's last handle inside the token verifier lets the request run to its answer", "[concurrency][gap]")
{
  // The server's only handle; the verifier releases it while the request is being authorized. The
  // request goes on on the server's state after the verifier returned (plan 6.5: dropping the last
  // handle inside one of the object's own callbacks neither crashes nor defers).
  using ServerHandle = std::shared_ptr<mcp_http::StreamableHttpServer>;
  const auto handle = std::make_shared<ServerHandle>();
  const auto verifier = std::make_shared<RecordingVerifier>(
    [weakHandle = std::weak_ptr<ServerHandle>(handle)]() -> void
    {
      if (const std::shared_ptr<ServerHandle> owner = weakHandle.lock(); owner != nullptr)
      {
        owner->reset();
      }
    });
  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorizationOptions(verifier);
  *handle = std::make_shared<mcp_http::StreamableHttpServer>(options);
  (*handle)->setRequestHandler(pingHandler());
  const std::weak_ptr<mcp_http::StreamableHttpServer> serverAlive = *handle;
  mcp_http::StreamableHttpServer &server = **handle;

  std::optional<mcp_http::ServerResponse> response;
  SECTION("handleRequest")
  {
    CHECK_NOTHROW(response = server.handleRequest(bearerPost("valid-token")));
  }
  SECTION("handleRequestDeferrable")
  {
    const auto request = std::make_shared<const mcp_http::ServerRequest>(bearerPost("valid-token"));
    CHECK_NOTHROW(response = server.handleRequestDeferrable(request, [](const mcp_http::HttpResponseContinuation & /*continuation*/) -> void {}));
  }

  CHECK(verifier->calls() == 1U);
  CHECK(serverAlive.expired());
  REQUIRE(response.has_value());
  CHECK(response->statusCode == 200);
}

TEST_CASE("http runtime: a handler that answers status 0 at once is answered 500", "[concurrency][gap]")
{
  mcp_http::HttpServerRuntime runtime(runtimeOptions());
  const auto verifier = std::make_shared<RecordingVerifier>();
  Reply reply;
  SECTION("a route handler on the runner's request form")
  {
    mcp_http::StreamableHttpServerOptions transportOptions;
    transportOptions.http.authorization = authorizationOptions(verifier);
    const auto server = std::make_shared<mcp_http::StreamableHttpServer>(transportOptions);
    server->addRoute(statusZeroRoute());
    cm_support::installRunnerForm(runtime, server);
    runtime.start();
    reply = getStatusZeroRoute(runtime.localPort());
    CHECK(verifier->calls() == 1U);
  }
  SECTION("a request handler")
  {
    runtime.setRequestHandler([](const mcp_http::ServerRequest & /*request*/) -> mcp_http::ServerResponse { return textResponse(0, "status zero"); });
    runtime.start();
    reply = post(runtime.localPort());
  }
  runtime.stop();

  REQUIRE(reply.answered);
  CHECK(reply.status == 500U);
}

TEST_CASE("http runtime: a route handler that answers status 0 on the pass after its deferred verification is answered 500 instead of being parked", "[concurrency][gap]")
{
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier);
  server->addRoute(statusZeroRoute());
  mcp_http::HttpServerOptions options = runtimeOptions();
  // A wait that keeps standing ends in the deadline's 503.
  options.deferredRequestTimeout = kStandingWaitDeadline;
  mcp_http::HttpServerRuntime runtime(options);
  cm_support::installRunnerForm(runtime, server);
  runtime.start();

  const Reply reply = getStatusZeroRoute(runtime.localPort());
  runtime.stop();

  REQUIRE(reply.answered);
  CHECK(reply.status == 500U);
  CHECK(verifier->calls() == 1U);
}

TEST_CASE("http runtime: a frame-holding handler whose continuation answers status 0 is answered 500 instead of being parked", "[concurrency][gap]")
{
  mcp_http::HttpServerOptions options = runtimeOptions();
  // A wait that keeps standing ends in the deadline's 503.
  options.deferredRequestTimeout = kStandingWaitDeadline;
  mcp_http::HttpServerRuntime runtime(options);
  runtime.setFrameHoldingDeferrableRequestHandler(
    [](const std::shared_ptr<const mcp_http::ServerRequest> & /*request*/, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      resume([]() -> mcp_http::ServerResponse { return textResponse(0, "status zero"); });
      return std::nullopt;
    });
  runtime.start();

  const Reply reply = post(runtime.localPort());
  runtime.stop();

  REQUIRE(reply.answered);
  CHECK(reply.status == 500U);
}

// --- stop() and the passes of a deferred request on their way --------------------------------------

namespace
{

/// Stamps of the moment stop() returned and of the moment the request handler was entered. Both
/// come from one counter, so they compare in the order the stamped moments happened.
class StopAndHandlerStamps
{
public:
  auto handlerEntered() -> void { handlerEntered_.store(next_.fetch_add(1U) + 1U); }

  auto stopReturned() -> void { stopReturned_.store(next_.fetch_add(1U) + 1U); }

  [[nodiscard]] auto handlerRan() const -> bool { return handlerEntered_.load() != 0U; }

  /// True when the handler was entered after stop() had returned.
  [[nodiscard]] auto handlerStartedAfterStop() const -> bool
  {
    const std::uint64_t entered = handlerEntered_.load();
    const std::uint64_t stopped = stopReturned_.load();
    return entered != 0U && stopped != 0U && entered > stopped;
  }

private:
  std::atomic<std::uint64_t> next_ {0U};
  std::atomic<std::uint64_t> handlerEntered_ {0U};
  std::atomic<std::uint64_t> stopReturned_ {0U};
};

/// Answers every request at once and stamps its entry.
auto stampedPingHandler(const std::shared_ptr<StopAndHandlerStamps> &stamps) -> mcp_http::StreamableRequestHandler
{
  return [stamps](const mcp::jsonrpc::RequestContext & /*context*/, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
  {
    stamps->handlerEntered();
    return pingResult(request);
  };
}

/// What the client of a one-request connection saw, and whether anything followed the first
/// response before the connection ended.
struct OnlyReply
{
  Reply reply;
  bool moreAfterAnswer = false;
};

auto postReadingToEnd(std::uint16_t port, std::string body, std::string bearerToken) -> OnlyReply
{
  OnlyReply seen;
  try
  {
    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(kClientTimeout);
    stream.connect({asio::ip::address_v4::loopback(), port});

    beast_http::request<beast_http::string_body> request {beast_http::verb::post, "/mcp", 11};
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::content_type, "application/json");
    request.set(beast_http::field::authorization, "Bearer " + bearerToken);
    request.body() = std::move(body);
    request.prepare_payload();
    beast_http::write(stream, request);

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> response;
    beast_http::read(stream, buffer, response);
    seen.reply.answered = true;
    seen.reply.status = response.result_int();
    seen.reply.body = response.body();
    seen.reply.challenge = std::string(response[beast_http::field::www_authenticate]);

    // The server closes the connection after its answer: anything before the end of the stream
    // is a second answer.
    beast_http::response<beast_http::string_body> second;
    beast::error_code ec;
    beast_http::read(stream, buffer, second, ec);
    seen.moreAfterAnswer = ec != beast_http::error::end_of_stream && ec != asio::error::connection_reset;
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - the connection ended without a response
  {
  }

  return seen;
}

auto postReadingToEndAsync(std::uint16_t port) -> std::future<OnlyReply>
{
  return std::async(std::launch::async, [port]() -> OnlyReply { return postReadingToEnd(port, pingBody(1), "token"); });
}

/// Calls stop() on another thread and stamps its return.
auto stopAsync(mcp_http::HttpServerRuntime &httpRuntime, const std::shared_ptr<StopAndHandlerStamps> &stamps) -> std::future<void>
{
  return std::async(std::launch::async,
                    [&httpRuntime, stamps]() -> void
                    {
                      httpRuntime.stop();
                      stamps->stopReturned();
                    });
}

/// Deferred-request deadline of a case that holds its request's second pass against stop() for
/// kStopRaceHold: it passes after that, well before the client gives up.
constexpr std::chrono::seconds kHeldPassDeadline {2};

}  // namespace

TEST_CASE("http runtime: stop() waits for a second pass already on its way, and the handler that pass starts gives the request's only answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier);
  const auto stamps = std::make_shared<StopAndHandlerStamps>();
  server->setRequestHandler(stampedPingHandler(stamps));
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  // The request's second pass is the first body on the hop and waits there until the case
  // releases it.
  const cm_support::HeldHopBodies hop({{1U, kWait}});
  hop.install(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(hop.awaitArrived(1U, kWait));
  std::future<void> stopped = stopAsync(httpRuntime, stamps);
  // stop()'s cancel finds the pass on its way: stop() waits for it.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  hop.release(1U);
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);

  REQUIRE(hop.awaitEnded(1U, kWait));
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  CHECK_FALSE(stamps->handlerStartedAfterStop());
  REQUIRE(stamps->handlerRan());
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(hasJsonRpcResult(received.reply));
}

TEST_CASE("http runtime: a verification that completes after stop() settled its request starts no handler, and the stop's 503 is the request's only answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<ParkingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = parkingServer(verifier);
  const auto stamps = std::make_shared<StopAndHandlerStamps>();
  server->setRequestHandler(stampedPingHandler(stamps));
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  // The stop's answer is the first body on the hop and waits there until the pass of the
  // verification completed after it is the second; that pass waits until stop() has returned.
  const cm_support::HeldHopBodies hop({{1U, kWait}, {2U, kStopRaceHold}});
  hop.install(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(verifier->awaitParked());
  // No pass is on its way: stop() settles the request, and its answer reaches the hop.
  std::future<void> stopped = stopAsync(httpRuntime, stamps);
  REQUIRE(hop.awaitArrived(1U, kWait));
  verifier->completeAll();
  REQUIRE(hop.awaitArrived(2U, kWait));
  hop.release(1U);
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  hop.release(2U);

  REQUIRE(hop.awaitEnded(2U, kWait));
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  CHECK_FALSE(stamps->handlerRan());
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 503U);
  CHECK(received.reply.body == "Server is shutting down.");
}

TEST_CASE("http runtime: stop() during a second pass that verifies again settles the request once that pass returned, and the repeated verification starts no handler",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<ParkingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = parkingServer(verifier, scopesWidenedAfterFirstCall());
  const auto stamps = std::make_shared<StopAndHandlerStamps>();
  server->setRequestHandler(stampedPingHandler(stamps));
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  // The second pass is the first body on the hop and waits there until the case releases it.
  // The stop's answer is the second and waits until the pass of the repeated verification is
  // the third; that pass waits until stop() has returned.
  const cm_support::HeldHopBodies hop({{1U, kWait}, {2U, kWait}, {3U, kStopRaceHold}});
  hop.install(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(verifier->awaitParked());
  verifier->completeAll();
  REQUIRE(hop.awaitArrived(1U, kWait));
  std::future<void> stopped = stopAsync(httpRuntime, stamps);
  // stop()'s cancel finds the second pass on its way: stop() waits for it.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  hop.release(1U);
  // The second pass no longer matches its verification and verifies again: the repeated
  // verification is parked, and the pass defers the request again. With no other pass on its
  // way, stop() settles the request then, and its answer reaches the hop.
  REQUIRE(verifier->awaitParked());
  REQUIRE(hop.awaitArrived(2U, kWait));
  verifier->completeAll();
  REQUIRE(hop.awaitArrived(3U, kWait));
  hop.release(2U);
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  hop.release(3U);

  REQUIRE(hop.awaitEnded(3U, kWait));
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  CHECK_FALSE(stamps->handlerRan());
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 503U);
  CHECK(received.reply.body == "Server is shutting down.");
}

TEST_CASE(
  "http runtime: a pass handed over during stop() without a hold starts no handler when the deadline lets stop() return before it runs, and the deadline's 503 is the "
  "request's only answer",
  "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier, scopesWidenedAfterFirstCall());
  const auto stamps = std::make_shared<StopAndHandlerStamps>();
  server->setRequestHandler(stampedPingHandler(stamps));
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  options.deferredRequestTimeout = kHeldPassDeadline;
  mcp_http::HttpServerRuntime httpRuntime(options);
  // The second pass is the first body on the hop and waits there until the case releases it.
  // The pass of its repeated verification is the second and waits until the case releases it,
  // longer than the case waits for stop() to return.
  const cm_support::HeldHopBodies hop({{1U, kWait}, {2U, kStopBound + kWait}});
  hop.install(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(hop.awaitArrived(1U, kWait));
  std::future<void> stopped = stopAsync(httpRuntime, stamps);
  // stop()'s cancel finds the second pass on its way, and stop() closes the handler scope and
  // waits for the hold that pass carries.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  hop.release(1U);
  // The second pass no longer matches its verification and verifies again at once: the pass of
  // the repeated verification is handed over while the second pass runs, and the closed scope
  // gives it no hold. The second pass then defers the request again.
  REQUIRE(hop.awaitArrived(2U, kWait));
  // The deadline answers the request and ends its wait while that pass is still held: stop()
  // returns before it runs.
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  hop.release(2U);

  REQUIRE(hop.awaitEnded(2U, kWait));
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  CHECK_FALSE(stamps->handlerStartedAfterStop());
  CHECK_FALSE(stamps->handlerRan());
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 503U);
  CHECK(received.reply.body == "Request processing timed out.");
  CHECK(verifier->calls() == 2U);
}

TEST_CASE("http runtime: a stop called from inside the handler of a deferred request's later pass returns, and the handler's answer is delivered", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  std::shared_ptr<mcp_http::StreamableHttpServer> server;
  std::size_t verifications = 0U;
  bool hopped = true;
  SECTION("the second pass")
  {
    server = deferringServer(verifier);
    verifications = 1U;
  }
  SECTION("the second pass, run inline on the connection's strand without a hop")
  {
    server = deferringServer(verifier);
    verifications = 1U;
    hopped = false;
  }
  SECTION("the pass after a repeated verification, handed over while the second pass is on its way")
  {
    server = deferringServer(verifier, scopesWidenedAfterFirstCall());
    verifications = 2U;
  }
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  auto stopReturned = std::make_shared<std::promise<void>>();
  std::future<void> stopReturnedSignal = stopReturned->get_future();
  server->setRequestHandler(
    [&httpRuntime, stopReturned](const mcp::jsonrpc::RequestContext & /*context*/, const mcp::jsonrpc::Request &request) -> mcp_http::StreamableRequestResult
    {
      httpRuntime.stop();
      stopReturned->set_value();
      return pingResult(request);
    });
  if (hopped)
  {
    cm_support::installRunnerForm(httpRuntime, server);
  }
  else
  {
    httpRuntime.setFrameHoldingDeferrableRequestHandler(
      [server](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
      { return server->handleRequestDeferrable(request, resume); });
  }
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  if (stopReturnedSignal.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("stop() called from inside the handler of a later pass did not return: it waits for its own request's hold");
  }

  CHECK_FALSE(httpRuntime.isRunning());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(hasJsonRpcResult(received.reply));
  CHECK(verifier->calls() == verifications);
}

// --- stop() and the handler a deferred request's later pass started ----------------------------

namespace
{

/// Calls stop() on another thread. The future tells whether @p answerGiven was set when stop()
/// returned.
auto stopAfterAnswerAsync(mcp_http::HttpServerRuntime &httpRuntime, const std::shared_ptr<std::atomic<bool>> &answerGiven) -> std::future<bool>
{
  return std::async(std::launch::async,
                    [&httpRuntime, answerGiven]() -> bool
                    {
                      httpRuntime.stop();
                      return answerGiven->load();
                    });
}

/// Fulfils its promise when it is destroyed: the continuation that owns it tells when it is gone,
/// whether it ran or not.
class DestructionSignal
{
public:
  explicit DestructionSignal(std::promise<void> gone)
    : gone_(std::move(gone))
  {
  }

  DestructionSignal(const DestructionSignal &) = delete;
  DestructionSignal(DestructionSignal &&) = delete;
  auto operator=(const DestructionSignal &) -> DestructionSignal & = delete;
  auto operator=(DestructionSignal &&) -> DestructionSignal & = delete;

  ~DestructionSignal() { gone_.set_value(); }

private:
  std::promise<void> gone_;
};

}  // namespace

TEST_CASE("http runtime: stop() waits for the deferred answer of a handler that a deferred request's later pass started and the client receives that answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto granting = std::make_shared<GrantingVerifier>();
  const auto parking = std::make_shared<ParkingVerifier>();
  std::shared_ptr<mcp_http::StreamableHttpServer> server;
  bool asyncVerifier = false;
  bool hopped = true;
  std::size_t verifications = 1U;
  SECTION("verified on the verification executor, the pass on the runner's hop")
  {
    server = deferringServer(granting);
  }
  SECTION("verified on the verification executor, the pass run inline on the connection's strand")
  {
    server = deferringServer(granting);
    hopped = false;
  }
  SECTION("verified by an asynchronous verifier, the pass on the runner's hop")
  {
    server = parkingServer(parking);
    asyncVerifier = true;
  }
  SECTION("verified by an asynchronous verifier, the pass run inline on the connection's strand")
  {
    server = parkingServer(parking);
    asyncVerifier = true;
    hopped = false;
  }
  SECTION("verified again on the verification executor, the passes on the runner's hop")
  {
    server = deferringServer(granting, scopesWidenedAfterFirstCall());
    verifications = 2U;
  }
  SECTION("verified again by an asynchronous verifier, the passes run inline on the connection's strand")
  {
    server = parkingServer(parking, scopesWidenedAfterFirstCall());
    asyncVerifier = true;
    hopped = false;
    verifications = 2U;
  }
  const HeldStreamableAnswers answers;
  server->setDeferrableRequestHandler(answers.handler());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  // Ends a request whose answer never comes well after the case gave it.
  options.deferredRequestTimeout = kStandingWaitDeadline;
  mcp_http::HttpServerRuntime httpRuntime(options);
  if (hopped)
  {
    cm_support::installRunnerForm(httpRuntime, server);
  }
  else
  {
    httpRuntime.setFrameHoldingDeferrableRequestHandler(
      [server](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
      { return server->handleRequestDeferrable(request, resume); });
  }
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  if (asyncVerifier)
  {
    for (std::size_t verification = 0U; verification < verifications; ++verification)
    {
      REQUIRE(parking->awaitParked());
      parking->completeAll();
    }
  }
  // The pass that runs with an accepted verification started the handler, which deferred the
  // request.
  REQUIRE(answers.awaitDeferred());
  const auto answerGiven = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, answerGiven);
  // stop() waits for the handler's answer instead of answering the request itself.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  // stop() is under way, and the client has had no answer from it.
  REQUIRE_FALSE(httpRuntime.isRunning());
  REQUIRE(reply.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
  answerGiven->store(true);
  answers.answerAll();
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  CHECK(stopped.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(hasJsonRpcResult(received.reply));
  if (!asyncVerifier)
  {
    CHECK(granting->calls() == verifications);
  }
}

TEST_CASE("http runtime: stop() that comes while the result of the pass whose handler deferred is on its way waits for that handler's answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier);
  const HeldStreamableAnswers answers;
  server->setDeferrableRequestHandler(answers.handler());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  options.deferredRequestTimeout = kStandingWaitDeadline;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const cm_support::LateFirstPassResult order(kWait);
  order.install(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  // The second pass ran the handler, which deferred the request again; the pass's result is
  // held on its way to the connection until the case lets it go on.
  REQUIRE(order.awaitFirstHeld());
  REQUIRE(answers.awaitDeferred());
  const auto answerGiven = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, answerGiven);
  // stop()'s cancel finds the pass on its way: stop() waits for it.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  // stop() is under way, and the client has had no answer from it.
  REQUIRE_FALSE(httpRuntime.isRunning());
  REQUIRE(reply.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
  order.release();
  // Once the pass's result arrived, stop() waits for the answer of the handler the pass started.
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  REQUIRE(reply.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
  answerGiven->store(true);
  answers.answerAll();
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  CHECK(stopped.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  // Nothing else ran on the hop while the pass's result was held.
  CHECK_FALSE(order.firstPostedLast());
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(hasJsonRpcResult(received.reply));
  CHECK(verifier->calls() == 1U);
}

TEST_CASE("http runtime: stop() waits for a handler that a deferred request's later pass started and that never answers until the deferred-request timeout ends the request",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const auto verifier = std::make_shared<GrantingVerifier>();
  const std::shared_ptr<mcp_http::StreamableHttpServer> server = deferringServer(verifier);
  const HeldStreamableAnswers answers;
  server->setDeferrableRequestHandler(answers.handler());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  options.deferredRequestTimeout = kHeldPassDeadline;
  mcp_http::HttpServerRuntime httpRuntime(options);
  cm_support::installRunnerForm(httpRuntime, server);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(answers.awaitDeferred());
  const auto stamps = std::make_shared<StopAndHandlerStamps>();
  std::future<void> stopped = stopAsync(httpRuntime, stamps);
  REQUIRE(stopped.wait_for(kStopRaceHold) == std::future_status::timeout);
  // The deadline answers the request and ends the wait stop() waits for.
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 503U);
  CHECK(received.reply.body == "Request processing timed out.");
}

// --- stop() and a frame-holding request whose first handler call still runs -------------------

namespace
{

/// The path of a witness request: a second server behind the runtime's request handler parks its
/// verification, so stop()'s cancel answers it 503 at once.
constexpr std::string_view kWitnessPath = "/witness";

/// A witness request sent once the connection under test was accepted. stop() hands its cancel to
/// the connections in the order they were accepted, so once the witness is answered "Server is
/// shutting down." the cancel of the connection under test is queued on that connection's strand
/// ahead of anything queued there later.
class StopWitness
{
public:
  [[nodiscard]] auto server() const -> std::shared_ptr<mcp_http::StreamableHttpServer> { return server_; }

  /// Sends the witness request and waits (at most kWait) until its verification is parked.
  [[nodiscard]] auto send(std::uint16_t port) -> bool
  {
    reply_ = postAsync(port, pingBody(2), std::string("token"), std::string(kWitnessPath));
    return verifier_->awaitParked();
  }

  /// Waits (at most kWait) until stop()'s cancel answered the witness request.
  [[nodiscard]] auto awaitCancelled() -> bool
  {
    if (reply_.wait_for(kWait) != std::future_status::ready)
    {
      return false;
    }
    const Reply reply = reply_.get();
    return reply.answered && reply.status == 503U && reply.body == "Server is shutting down.";
  }

private:
  static auto makeServer(const std::shared_ptr<ParkingVerifier> &verifier) -> std::shared_ptr<mcp_http::StreamableHttpServer>
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.endpoint.path = std::string(kWitnessPath);
    options.http.authorization = authorizationOptions(verifier);
    return std::make_shared<mcp_http::StreamableHttpServer>(options);
  }

  std::shared_ptr<ParkingVerifier> verifier_ = std::make_shared<ParkingVerifier>();
  std::shared_ptr<mcp_http::StreamableHttpServer> server_ = makeServer(verifier_);
  std::future<Reply> reply_;
};

/// Installs the runner's request form: requests to kWitnessPath go to @p witness, every other
/// request to @p handler, and the hop runs each continuation of a deferred request on the
/// runtime's handler executor.
auto installBesideWitness(mcp_http::HttpServerRuntime &httpRuntime, std::shared_ptr<mcp_http::StreamableHttpServer> witness, mcp_http::HttpDeferrableRequestHandler handler) -> void
{
  httpRuntime.setFrameHoldingDeferrableRequestHandler(
    [witness = std::move(witness), handler = std::move(handler)](const std::shared_ptr<const mcp_http::ServerRequest> &request,
                                                                 const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      if (request->path == kWitnessPath)
      {
        return witness->handleRequestDeferrable(request, resume);
      }
      return handler(request, resume);
    });
  httpRuntime.setGuardedSecondPassHop([](const std::function<void()> &body) -> void { body(); });
}

/// The handler call of the request under test: it waits until release() (at most kStopBound).
/// A deferring handler then returns without an answer and gives the answer through its resume:
/// before it returns with answerWhileRunning, else when the case calls answer().
class HeldHandlerCall
{
public:
  explicit HeldHandlerCall(bool answerWhileRunning)
    : state_(std::make_shared<State>(answerWhileRunning))
  {
  }

  /// A frame-holding handler that defers and answers 200 "the handler's answer".
  [[nodiscard]] auto deferringHandler() const -> mcp_http::HttpDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const std::shared_ptr<const mcp_http::ServerRequest> & /*request*/, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      state->hold();
      state->defer([resume]() -> void { resume([]() -> mcp_http::ServerResponse { return textResponse(200U, "the handler's answer"); }); });
      return std::nullopt;
    };
  }

  /// A StreamableHttpServer handler that defers and answers the request's ping result.
  [[nodiscard]] auto deferringStreamableHandler() const -> mcp_http::StreamableDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::jsonrpc::RequestContext & /*context*/,
                   const mcp::jsonrpc::Request &request,
                   mcp_http::StreamableRequestResume resume) -> std::optional<mcp_http::StreamableRequestResult>
    {
      state->hold();
      state->defer([request, resume = std::move(resume)]() -> void { resume(pingResult(request)); });
      return std::nullopt;
    };
  }

  /// A frame-holding handler that returns 200 "the handler's answer" once released.
  [[nodiscard]] auto answeringHandler() const -> mcp_http::HttpDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const std::shared_ptr<const mcp_http::ServerRequest> & /*request*/, const mcp_http::HttpResumeFunction & /*resume*/) -> std::optional<mcp_http::ServerResponse>
    {
      state->hold();
      return textResponse(200U, "the handler's answer");
    };
  }

  /// Waits (at most kWait) until the handler was entered.
  [[nodiscard]] auto awaitEntered() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kWait, [this]() -> bool { return state_->entered; });
  }

  auto release() const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

  /// Waits (at most kWait) until a deferring handler is about to return.
  [[nodiscard]] auto awaitDeferred() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kWait, [this]() -> bool { return state_->deferred; });
  }

  /// Gives the answer a deferring handler kept.
  auto answer() const -> void
  {
    std::function<void()> giveAnswer;
    {
      const std::scoped_lock lock(state_->mutex);
      giveAnswer.swap(state_->kept);
    }
    giveAnswer();
  }

private:
  struct State
  {
    explicit State(bool answerAtOnce)
      : answerWhileRunning(answerAtOnce)
    {
    }

    auto hold() -> void
    {
      std::unique_lock<std::mutex> lock(mutex);
      entered = true;
      changed.notify_all();
      static_cast<void>(changed.wait_for(lock, kStopBound, [this]() -> bool { return released; }));
    }

    auto defer(std::function<void()> giveAnswer) -> void
    {
      if (answerWhileRunning)
      {
        giveAnswer();
      }
      {
        const std::scoped_lock lock(mutex);
        if (!answerWhileRunning)
        {
          kept = std::move(giveAnswer);
        }
        deferred = true;
      }
      changed.notify_all();
    }

    bool answerWhileRunning = false;
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
    bool deferred = false;
    std::function<void()> kept;
  };

  std::shared_ptr<State> state_;
};

}  // namespace

TEST_CASE("http runtime: stop() that comes while the first handler call of a frame-holding request still runs waits for the answer that call defers and the client receives it",
          "[concurrency][gap]")
{
  bool streamable = false;
  bool answerWhileRunning = false;
  SECTION("a frame-holding handler that answers after its call returned") {}
  SECTION("a frame-holding handler that answers while its call still runs")
  {
    answerWhileRunning = true;
  }
  SECTION("a StreamableHttpServer handler that answers after its call returned")
  {
    streamable = true;
  }
  SECTION("a StreamableHttpServer handler that answers while its call still runs")
  {
    streamable = true;
    answerWhileRunning = true;
  }
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const HeldHandlerCall call(answerWhileRunning);
  StopWitness witness;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  // Ends a request whose answer never comes well after the case gave it.
  options.deferredRequestTimeout = kStandingWaitDeadline;
  mcp_http::HttpServerRuntime httpRuntime(options);
  if (streamable)
  {
    const auto server = std::make_shared<mcp_http::StreamableHttpServer>(mcp_http::StreamableHttpServerOptions {});
    server->setDeferrableRequestHandler(call.deferringStreamableHandler());
    installBesideWitness(
      httpRuntime,
      witness.server(),
      [server](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
      { return server->handleRequestDeferrable(request, resume); });
  }
  else
  {
    installBesideWitness(httpRuntime, witness.server(), call.deferringHandler());
  }
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(call.awaitEntered());
  REQUIRE(witness.send(httpRuntime.localPort()));
  const auto answerGiven = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, answerGiven);
  // stop()'s cancel reaches the request's connection before the handler call returns, and stop()
  // waits for that call.
  REQUIRE(witness.awaitCancelled());
  REQUIRE(stopped.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
  if (answerWhileRunning)
  {
    answerGiven->store(true);
    call.release();
  }
  else
  {
    call.release();
    REQUIRE(call.awaitDeferred());
    answerGiven->store(true);
    call.answer();
  }
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  CHECK(stopped.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  if (streamable)
  {
    CHECK(hasJsonRpcResult(received.reply));
  }
  else
  {
    CHECK(received.reply.body == "the handler's answer");
  }
}

namespace
{

/// How long a case gives a stop() that has to wait for another one to return too early.
constexpr std::chrono::milliseconds kEarlyReturnWindow {500};

}  // namespace

TEST_CASE("http runtime: a second stop() from another thread that comes while another stop() waits for a running handler returns only once that handler returned",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const HeldHandlerCall call(false);
  StopWitness witness;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  installBesideWitness(httpRuntime, witness.server(), call.answeringHandler());
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(call.awaitEntered());
  REQUIRE(witness.send(httpRuntime.localPort()));
  const auto handlerReleased = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> firstStopped = stopAfterAnswerAsync(httpRuntime, handlerReleased);
  // The first stop() is under way: it handed its cancel to the connections.
  REQUIRE(witness.awaitCancelled());
  REQUIRE_FALSE(httpRuntime.isRunning());
  std::future<bool> secondStopped = stopAfterAnswerAsync(httpRuntime, handlerReleased);
  // The second stop() finds the first one under way and waits until that one has ended the run.
  const bool secondReturnedWhileHeld = secondStopped.wait_for(kEarlyReturnWindow) == std::future_status::ready;
  handlerReleased->store(true);
  call.release();
  REQUIRE(firstStopped.wait_for(kStopBound) == std::future_status::ready);
  REQUIRE(secondStopped.wait_for(kStopBound) == std::future_status::ready);
  CHECK_FALSE(secondReturnedWhileHeld);
  CHECK(firstStopped.get());
  CHECK(secondStopped.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(received.reply.body == "the handler's answer");
}

TEST_CASE("http runtime: destroying the runtime on another thread while a stop() waits for a running handler returns only once that handler returned", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const HeldHandlerCall call(false);
  StopWitness witness;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  auto owned = std::make_unique<mcp_http::HttpServerRuntime>(options);
  installBesideWitness(*owned, witness.server(), call.answeringHandler());
  owned->start();
  const std::uint16_t port = owned->localPort();

  std::future<OnlyReply> reply = postReadingToEndAsync(port);
  REQUIRE(call.awaitEntered());
  REQUIRE(witness.send(port));
  const auto handlerReleased = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(*owned, handlerReleased);
  REQUIRE(witness.awaitCancelled());
  std::future<bool> destroyed = std::async(std::launch::async,
                                           [&owned, handlerReleased]() -> bool
                                           {
                                             owned.reset();
                                             return handlerReleased->load();
                                           });
  if (destroyed.wait_for(kEarlyReturnWindow) == std::future_status::ready)
  {
    // The stop() in progress still uses the runtime's state, which the destruction let go.
    cm_support::failAndAbandon("the runtime's destructor returned while another stop() of the runtime waited for a running handler");
  }
  handlerReleased->store(true);
  call.release();
  REQUIRE(stopped.wait_for(kStopBound) == std::future_status::ready);
  REQUIRE(destroyed.wait_for(kStopBound) == std::future_status::ready);
  CHECK(stopped.get());
  CHECK(destroyed.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK(received.reply.status == 200U);
  CHECK(received.reply.body == "the handler's answer");
}

TEST_CASE("http runtime: a handler's stop() made while another stop() waits for that handler returns at once, and the client gets the handler's answer", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  StopWitness witness;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const auto entered = std::make_shared<std::promise<void>>();
  std::future<void> enteredSignal = entered->get_future();
  std::promise<void> releaseHandler;
  const std::shared_future<void> handlerReleased = releaseHandler.get_future().share();
  const auto handlerStopReturned = std::make_shared<std::atomic<bool>>(false);
  mcp_http::HttpServerRuntime *const stoppedRuntime = &httpRuntime;
  installBesideWitness(httpRuntime,
                       witness.server(),
                       [entered, handlerReleased, handlerStopReturned, stoppedRuntime](const std::shared_ptr<const mcp_http::ServerRequest> & /*request*/,
                                                                                       const mcp_http::HttpResumeFunction & /*resume*/) -> std::optional<mcp_http::ServerResponse>
                       {
                         entered->set_value();
                         static_cast<void>(handlerReleased.wait_for(kStopBound));
                         stoppedRuntime->stop();
                         handlerStopReturned->store(true);
                         return textResponse(200U, "the handler's answer");
                       });
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(enteredSignal.wait_for(kWait) == std::future_status::ready);
  REQUIRE(witness.send(httpRuntime.localPort()));
  // The external stop() is the first; the handler's stop() comes while it waits for the handler.
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, handlerStopReturned);
  REQUIRE(witness.awaitCancelled());
  releaseHandler.set_value();
  if (stopped.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("an external stop() that a handler's stop() came during did not return");
  }
  CHECK(stopped.get());

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK(received.reply.status == 200U);
  CHECK(received.reply.body == "the handler's answer");
}

TEST_CASE("http runtime: a frame-holding handler that calls its resume twice has its first continuation delivered once and its second never run", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const KeptResumes kept;
  httpRuntime.setFrameHoldingDeferrableRequestHandler(kept.handler());
  // The first continuation is the first body on the hop and waits there until the case releases it.
  const cm_support::HeldHopBodies hop({{1U, kWait}});
  hop.installHop(httpRuntime);
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(kept.awaitOne());
  const mcp_http::HttpResumeFunction resume = kept.take();
  const auto firstRuns = std::make_shared<std::atomic<std::size_t>>(0U);
  resume(
    [firstRuns]() -> mcp_http::ServerResponse
    {
      firstRuns->fetch_add(1U);
      return textResponse(200U, "first");
    });
  // The request's wait stands, and its first continuation is on its way.
  REQUIRE(hop.awaitArrived(1U, kWait));

  const auto secondRan = std::make_shared<std::atomic<bool>>(false);
  std::promise<void> secondGone;
  std::future<void> secondDestroyed = secondGone.get_future();
  resume(
    [secondRan, signal = std::make_shared<DestructionSignal>(std::move(secondGone))]() -> mcp_http::ServerResponse
    {
      secondRan->store(true);
      return textResponse(200U, "second");
    });
  // The second call is dropped: its continuation is destroyed without reaching the hop.
  REQUIRE(secondDestroyed.wait_for(kWait) == std::future_status::ready);
  hop.release(1U);
  REQUIRE(hop.awaitEnded(1U, kWait));

  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  httpRuntime.stop();
  CHECK_FALSE(secondRan->load());
  CHECK(firstRuns->load() == 1U);
  REQUIRE(received.reply.answered);
  CHECK_FALSE(received.moreAfterAnswer);
  CHECK(received.reply.status == 200U);
  CHECK(received.reply.body == "first");
}

// --- start() during a stop, stop() on a dead runtime, a report on the only I/O thread ---------

namespace
{

/// Waits (at most kWait) until a stop() of @p httpRuntime is under way.
auto awaitStopUnderWay(const mcp_http::HttpServerRuntime &httpRuntime) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (httpRuntime.isRunning())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/// A POST to @p target whose connection stays open until the object is destroyed; it reads no
/// answer.
class OpenPost
{
public:
  OpenPost(std::uint16_t port, const std::string &target)
  {
    stream_.expires_after(kClientTimeout);
    stream_.connect({asio::ip::address_v4::loopback(), port});
    beast_http::request<beast_http::string_body> request {beast_http::verb::post, target, 11};
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::content_type, "application/json");
    request.body() = "{}";
    request.prepare_payload();
    beast_http::write(stream_, request);
  }

  ~OpenPost()
  {
    beast::error_code ignored;
    static_cast<void>(stream_.socket().close(ignored));
  }

  OpenPost(const OpenPost &) = delete;
  OpenPost(OpenPost &&) = delete;
  auto operator=(const OpenPost &) -> OpenPost & = delete;
  auto operator=(OpenPost &&) -> OpenPost & = delete;

private:
  asio::io_context ioContext_ {1};
  beast::tcp_stream stream_ {ioContext_};
};

}  // namespace

TEST_CASE("http runtime: start() from another thread while a stop() waits for a running handler returns once that stop has returned, and the runtime then serves",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const HeldHandlerCall call(false);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  httpRuntime.setFrameHoldingDeferrableRequestHandler(call.answeringHandler());
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(call.awaitEntered());
  const auto handlerReleased = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, handlerReleased);
  REQUIRE(awaitStopUnderWay(httpRuntime));
  std::future<bool> started = std::async(std::launch::async,
                                         [&httpRuntime, handlerReleased]() -> bool
                                         {
                                           httpRuntime.start();
                                           return handlerReleased->load();
                                         });
  const bool startReturnedWhileHeld = started.wait_for(kEarlyReturnWindow) == std::future_status::ready;
  handlerReleased->store(true);
  call.release();
  if (stopped.wait_for(kStopBound) != std::future_status::ready || started.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the stop() or the start() made while it was in progress did not return");
  }
  CHECK_FALSE(startReturnedWhileHeld);
  CHECK(stopped.get());
  CHECK(started.get());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK(reply.get().reply.body == "the handler's answer");

  // The new run serves.
  REQUIRE(httpRuntime.isRunning());
  const Reply again = post(httpRuntime.localPort());
  CHECK(again.answered);
  CHECK(again.body == "the handler's answer");
  httpRuntime.stop();
  CHECK_FALSE(httpRuntime.isRunning());
}

TEST_CASE("http runtime: start() from a handler while a stop() waits for that handler throws std::logic_error", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const auto entered = std::make_shared<std::promise<void>>();
  std::future<void> enteredSignal = entered->get_future();
  const auto foundStopUnderWay = std::make_shared<std::atomic<bool>>(false);
  const auto startRefused = std::make_shared<std::atomic<bool>>(false);
  mcp_http::HttpServerRuntime *const restarted = &httpRuntime;
  httpRuntime.setFrameHoldingDeferrableRequestHandler(
    [entered, foundStopUnderWay, startRefused, restarted](const std::shared_ptr<const mcp_http::ServerRequest> & /*request*/,
                                                          const mcp_http::HttpResumeFunction & /*resume*/) -> std::optional<mcp_http::ServerResponse>
    {
      entered->set_value();
      foundStopUnderWay->store(awaitStopUnderWay(*restarted));
      try
      {
        restarted->start();
      }
      catch (const std::logic_error &)
      {
        startRefused->store(true);
      }
      return textResponse(200U, "the handler's answer");
    });
  httpRuntime.start();

  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(enteredSignal.wait_for(kWait) == std::future_status::ready);
  const auto unused = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, unused);
  if (stopped.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the stop() did not return after the handler that called start() returned");
  }
  CHECK(foundStopUnderWay->load());
  CHECK(startRefused->load());
  CHECK_FALSE(httpRuntime.isRunning());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK(reply.get().reply.body == "the handler's answer");
}

TEST_CASE("http runtime: stop() and the destructor on a runtime that was shut down return, release the port and end the requests in flight", "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  auto owned = std::make_unique<mcp_http::HttpServerRuntime>(options);
  const KeptResumes kept;
  owned->setFrameHoldingDeferrableRequestHandler(kept.handler());
  owned->start();
  const std::uint16_t port = owned->localPort();

  bool viaDestructor = false;
  bool requestInFlight = false;
  bool shutDownDuringStop = false;
  SECTION("stop(), the runtime idle") {}
  SECTION("the destructor, the runtime idle")
  {
    viaDestructor = true;
  }
  SECTION("stop(), a deferred request in flight when the runtime was shut down")
  {
    requestInFlight = true;
  }
  SECTION("the destructor, a deferred request in flight when the runtime was shut down")
  {
    viaDestructor = true;
    requestInFlight = true;
  }
  SECTION("stop(), the runtime shut down while stop() waits for a deferred request in flight")
  {
    requestInFlight = true;
    shutDownDuringStop = true;
  }
  std::future<Reply> reply;
  if (requestInFlight)
  {
    reply = postAsync(port);
    REQUIRE(kept.awaitOne());
  }

  std::future<void> stopped;
  if (shutDownDuringStop)
  {
    stopped = std::async(std::launch::async, [&owned]() -> void { owned->stop(); });
    REQUIRE(awaitStopUnderWay(*owned));
    // stop() waits for the deferred request's answer.
    REQUIRE(stopped.wait_for(kEarlyReturnWindow) == std::future_status::timeout);
    runtime->shutdown();
  }
  else
  {
    runtime->shutdown();
    stopped = std::async(std::launch::async,
                         [&owned, viaDestructor]() -> void
                         {
                           if (viaDestructor)
                           {
                             owned.reset();
                           }
                           else
                           {
                             owned->stop();
                           }
                         });
  }
  if (stopped.wait_for(kWait) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the runtime's stop() or destructor on a shut-down runtime did not return");
  }
  CHECK_FALSE(connectionAccepted(port));
  if (owned != nullptr)
  {
    CHECK_FALSE(owned->isRunning());
  }
  if (requestInFlight)
  {
    // The connection of the request in flight ends without an answer: nothing answers it any more.
    REQUIRE(reply.wait_for(kWait) == std::future_status::ready);
    CHECK_FALSE(reply.get().answered);
  }
}

// The runtime reports a deferred request's timeout on the I/O thread of the request's
// connection, outside every handler frame. With a single I/O thread, the stop in progress needs
// that thread to deliver the answer it waits for, so the reporter's stop() must not wait for it.
TEST_CASE("http runtime: an error reporter on the runtime's only I/O thread that stops the runtime while another stop() waits for an answer returns, and the answer is delivered",
          "[concurrency][gap]")
{
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
  struct Reporter
  {
    std::atomic<mcp_http::HttpServerRuntime *> stopped {nullptr};
    std::atomic<bool> armed {true};
    std::atomic<bool> foundStopUnderWay {false};
    std::promise<void> entered;
    std::promise<void> returned;
  };
  const auto reporter = std::make_shared<Reporter>();
  std::future<void> reporterEntered = reporter->entered.get_future();
  std::future<void> reporterReturned = reporter->returned.get_future();
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  options.deferredRequestTimeout = std::chrono::milliseconds {1000};
  options.errorReporter = [reporter](const mcp::sdk::ErrorEvent &event) -> void
  {
    if (event.message().find("deferredRequestTimeout") == std::string_view::npos || !reporter->armed.exchange(false))
    {
      return;
    }
    reporter->foundStopUnderWay.store(awaitStopUnderWay(*reporter->stopped.load()));
    reporter->entered.set_value();
    reporter->stopped.load()->stop();
    reporter->returned.set_value();
  };
  mcp_http::HttpServerRuntime httpRuntime(options);
  reporter->stopped.store(&httpRuntime);
  // "/never" keeps its resume and is answered by its timeout; every other request is held and
  // answered through its resume when the case says so.
  const KeptResumes never;
  const HeldHandlerCall held(false);
  httpRuntime.setFrameHoldingDeferrableRequestHandler(
    [neverAnswered = never.handler(), heldAnswer = held.deferringHandler()](const std::shared_ptr<const mcp_http::ServerRequest> &request,
                                                                            const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      if (request->path == "/never")
      {
        return neverAnswered(request, resume);
      }
      return heldAnswer(request, resume);
    });
  httpRuntime.start();

  const OpenPost neverPost(httpRuntime.localPort(), "/never");
  REQUIRE(never.awaitOne());
  std::future<OnlyReply> reply = postReadingToEndAsync(httpRuntime.localPort());
  REQUIRE(held.awaitEntered());
  const auto answerGiven = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, answerGiven);
  const bool reported = reporterEntered.wait_for(kWait) == std::future_status::ready;
  held.release();
  const bool deferred = held.awaitDeferred();
  answerGiven->store(true);
  held.answer();
  if (stopped.wait_for(kStopBound) != std::future_status::ready || reporterReturned.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the external stop() and the stop() of the error reporter on the I/O thread did not both return");
  }
  REQUIRE(reported);
  REQUIRE(deferred);
  CHECK(reporter->foundStopUnderWay.load());
  CHECK(stopped.get());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const OnlyReply received = reply.get();
  REQUIRE(received.reply.answered);
  CHECK(received.reply.status == 200U);
  CHECK(received.reply.body == "the handler's answer");
}

// A thread of the application may release the last reference to a connection - here the body
// of a continuation that the hop kept - after every other owner of the runtime let go of it.
// The runtime then goes with that release, on that thread, and every Asio object of the
// connection has to be gone before it.
TEST_CASE("http runtime: a connection released last on a thread of the application, after every other owner of its runtime, releases the runtime after its own Asio objects",
          "[concurrency][gap]")
{
  std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  const std::weak_ptr<mcp::runtime::Runtime> runtimeAlive = runtime;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  options.deferredRequestTimeout = std::chrono::milliseconds {300};
  auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
  options.runtime.reset();
  const KeptResumes kept;
  httpRuntime->setDeferrableRequestHandler(kept.handler());
  // The hop keeps the body it is handed instead of running it; the body holds the connection.
  struct KeptBody
  {
    std::mutex mutex;
    std::condition_variable arrived;
    std::function<void()> body;
  };
  const auto keptBody = std::make_shared<KeptBody>();
  httpRuntime->setGuardedSecondPassHop(
    [keptBody](std::function<void()> body) -> void
    {
      {
        const std::scoped_lock lock(keptBody->mutex);
        keptBody->body = std::move(body);
      }
      keptBody->arrived.notify_all();
    });
  httpRuntime->start();

  std::future<Reply> reply = postAsync(httpRuntime->localPort());
  REQUIRE(kept.awaitOne());
  kept.take()([]() -> mcp_http::ServerResponse { return textResponse(200U, "never delivered"); });
  {
    std::unique_lock<std::mutex> lock(keptBody->mutex);
    REQUIRE(keptBody->arrived.wait_for(lock, kWait, [&keptBody]() -> bool { return static_cast<bool>(keptBody->body); }));
  }
  // The deadline answers the request; the connection then ends, held only by the kept body.
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK(reply.get().status == 503U);
  httpRuntime->stop();
  httpRuntime.reset();
  runtime.reset();
  REQUIRE_FALSE(runtimeAlive.expired());
  // The connection's cancelled operations finish on the runtime's threads shortly after stop()
  // has returned, and hold the runtime until then: wait until the kept body is its last owner.
  const auto settled = std::chrono::steady_clock::now() + kWait;
  while (runtimeAlive.use_count() > 1 && std::chrono::steady_clock::now() < settled)
  {
    std::this_thread::yield();
  }

  std::function<void()> lastReference;
  {
    const std::scoped_lock lock(keptBody->mutex);
    lastReference.swap(keptBody->body);
  }
  lastReference = nullptr;
  const auto gone = std::chrono::steady_clock::now() + kWait;
  while (!runtimeAlive.expired() && std::chrono::steady_clock::now() < gone)
  {
    std::this_thread::yield();
  }
  CHECK(runtimeAlive.expired());
}

// --- a runtime shut down under a stop, the release of its connections, restarts ---------------

namespace
{

/// Waits (at most kWait) until @p runtime is shut down.
auto awaitShutDown(const mcp::runtime::Runtime &runtime) -> bool
{
  const auto deadline = std::chrono::steady_clock::now() + kWait;
  while (!runtime.isShutdown())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/// A task on the I/O executor of a runtime with one I/O thread that keeps that thread until
/// release() (at most kStopBound): what is queued on the thread meanwhile runs afterwards, in
/// its order.
class IoThreadBlock
{
public:
  explicit IoThreadBlock(const std::shared_ptr<mcp::runtime::Runtime> &runtime)
  {
    asio::post(runtime->ioExecutor(),
               [state = state_]() -> void
               {
                 std::unique_lock<std::mutex> lock(state->mutex);
                 state->entered = true;
                 state->changed.notify_all();
                 static_cast<void>(state->changed.wait_for(lock, kStopBound, [&state]() -> bool { return state->released; }));
               });
  }

  ~IoThreadBlock() { release(); }

  IoThreadBlock(const IoThreadBlock &) = delete;
  IoThreadBlock(IoThreadBlock &&) = delete;
  auto operator=(const IoThreadBlock &) -> IoThreadBlock & = delete;
  auto operator=(IoThreadBlock &&) -> IoThreadBlock & = delete;

  /// Waits (at most kWait) until the I/O thread runs the task.
  [[nodiscard]] auto awaitEntered() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, kWait, [this]() -> bool { return state_->entered; });
  }

  auto release() const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// A connection to @p port on @p context.
auto connectTo(asio::io_context &context, std::uint16_t port) -> std::unique_ptr<beast::tcp_stream>
{
  auto connection = std::make_unique<beast::tcp_stream>(context);
  connection->expires_after(kClientTimeout);
  connection->connect({asio::ip::address_v4::loopback(), port});
  return connection;
}

auto writePost(beast::tcp_stream &connection, const std::string &target) -> void
{
  beast_http::request<beast_http::string_body> request {beast_http::verb::post, target, 11};
  request.set(beast_http::field::host, "127.0.0.1");
  request.set(beast_http::field::content_type, "application/json");
  request.body() = "{}";
  request.prepare_payload();
  beast_http::write(connection, request);
}

/// The answer @p connection receives, or nothing when it ends without one.
auto readReply(beast::tcp_stream &connection) -> Reply
{
  Reply reply;
  beast::flat_buffer buffer;
  beast_http::response<beast_http::string_body> response;
  beast::error_code error;
  connection.expires_after(kClientTimeout);
  beast_http::read(connection, buffer, response, error);
  if (!error)
  {
    reply.answered = true;
    reply.status = response.result_int();
    reply.body = response.body();
  }
  return reply;
}

constexpr std::string_view kWitnessTarget = "/witness";

/// Answers a request for kWitnessTarget at once with 200 "witness", counts every other one in
/// @p handled and answers it with 200 "served".
auto countingHandler(const std::shared_ptr<std::atomic<std::size_t>> &handled) -> mcp_http::HttpRequestHandler
{
  return [handled](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    if (request.path == kWitnessTarget)
    {
      return textResponse(200U, "witness");
    }
    handled->fetch_add(1U);
    return textResponse(200U, "served");
  };
}

}  // namespace

// Work unrelated to the server on a handler thread of its runtime - neither a handler of the
// server nor an I/O thread - may stop or start the server while another stop() is under way,
// and then waits for that stop(). Once the runtime is shut down, that stop() waits until the
// runtime's threads are joined, this one among them, so the call on it must not wait for it.
TEST_CASE(
  "http runtime: a stop() or start() that unrelated work on a handler thread of the runtime makes while another stop() waits returns once the runtime is shut down, "
  "and the other stop() and the shutdown return",
  "[concurrency][gap]")
{
  bool viaStart = false;
  SECTION("stop()") {}
  SECTION("start(), which throws std::runtime_error")
  {
    viaStart = true;
  }
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.handlerThreads = 4;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
  const HeldHandlerCall call(false);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  httpRuntime.setFrameHoldingDeferrableRequestHandler(call.answeringHandler());
  httpRuntime.start();
  const std::uint16_t port = httpRuntime.localPort();

  std::future<OnlyReply> reply = postReadingToEndAsync(port);
  REQUIRE(call.awaitEntered());
  // The stop() that ends the run waits for the running handler.
  const auto unused = std::make_shared<std::atomic<bool>>(false);
  std::future<bool> stopped = stopAfterAnswerAsync(httpRuntime, unused);
  REQUIRE(awaitStopUnderWay(httpRuntime));

  enum class Outcome : std::uint8_t
  {
    kReturned,
    kRuntimeError,
    kOtherError,
  };
  struct Unrelated
  {
    std::promise<void> entered;
    std::promise<Outcome> outcome;
  };
  const auto unrelated = std::make_shared<Unrelated>();
  std::future<void> unrelatedEntered = unrelated->entered.get_future();
  std::future<Outcome> unrelatedOutcome = unrelated->outcome.get_future();
  mcp_http::HttpServerRuntime *const target = &httpRuntime;
  asio::post(runtime->handlerExecutor(),
             [target, unrelated, viaStart]() -> void
             {
               unrelated->entered.set_value();
               Outcome outcome = Outcome::kReturned;
               try
               {
                 if (viaStart)
                 {
                   target->start();
                 }
                 else
                 {
                   target->stop();
                 }
               }
               catch (const std::runtime_error &)
               {
                 outcome = Outcome::kRuntimeError;
               }
               catch (...)
               {
                 outcome = Outcome::kOtherError;
               }
               unrelated->outcome.set_value(outcome);
             });
  REQUIRE(unrelatedEntered.wait_for(kWait) == std::future_status::ready);
  // The call waits for the stop() under way, which waits for the handler.
  const bool returnedWhileHeld = unrelatedOutcome.wait_for(kEarlyReturnWindow) == std::future_status::ready;
  // The application shuts the runtime down; the shutdown joins the runtime's threads, the one
  // of the unrelated work among them.
  std::future<void> shutDown = std::async(std::launch::async, [runtime]() -> void { runtime->shutdown(); });
  REQUIRE(awaitShutDown(*runtime));
  call.release();
  if (stopped.wait_for(kStopBound) != std::future_status::ready || shutDown.wait_for(kStopBound) != std::future_status::ready
      || unrelatedOutcome.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the stop(), the shutdown and the call of the unrelated work on the runtime's thread did not all return");
  }
  CHECK_FALSE(returnedWhileHeld);
  CHECK(unrelatedOutcome.get() == (viaStart ? Outcome::kRuntimeError : Outcome::kReturned));
  CHECK_FALSE(httpRuntime.isRunning());
  CHECK_FALSE(connectionAccepted(port));
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK_FALSE(reply.get().reply.answered);
}

// After the shutdown of the runtime has begun, one of its threads may still be on its way to a
// frame-holding deferral's continuation: here the hop holds it. stop() returns only once the
// shutdown has joined that thread, so the continuation, application code, does not run after
// stop() returned.
TEST_CASE("http runtime: stop() on a runtime whose shutdown joins a thread on its way to a frame-holding deferral's continuation returns only after that continuation ran",
          "[concurrency][gap]")
{
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const KeptResumes kept;
  httpRuntime.setFrameHoldingDeferrableRequestHandler(kept.handler());
  const cm_support::HeldHopBodies hop({{1U, kStopBound}});
  hop.installHop(httpRuntime);
  httpRuntime.start();

  std::future<Reply> reply = postAsync(httpRuntime.localPort());
  REQUIRE(kept.awaitOne());
  const auto stopReturned = std::make_shared<std::atomic<bool>>(false);
  const auto ran = std::make_shared<std::atomic<bool>>(false);
  const auto ranAfterStopReturned = std::make_shared<std::atomic<bool>>(false);
  kept.take()(
    [stopReturned, ran, ranAfterStopReturned]() -> mcp_http::ServerResponse
    {
      ranAfterStopReturned->store(stopReturned->load());
      ran->store(true);
      return textResponse(200U, "the continuation's answer");
    });
  REQUIRE(hop.awaitArrived(1U, kWait));

  std::future<void> shutDown = std::async(std::launch::async, [runtime]() -> void { runtime->shutdown(); });
  REQUIRE(awaitShutDown(*runtime));
  std::future<void> stopped = std::async(std::launch::async,
                                         [&httpRuntime, stopReturned]() -> void
                                         {
                                           httpRuntime.stop();
                                           stopReturned->store(true);
                                         });
  const bool stopReturnedWhileHeld = stopped.wait_for(kEarlyReturnWindow) == std::future_status::ready;
  hop.release(1U);
  if (stopped.wait_for(kStopBound) != std::future_status::ready || shutDown.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the stop() or the shutdown did not return after the continuation was let go");
  }
  CHECK_FALSE(stopReturnedWhileHeld);
  CHECK(ran->load());
  CHECK_FALSE(ranAfterStopReturned->load());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK_FALSE(reply.get().answered);
}

// A connection of a runtime that is shut down stays parked in the runtime's context, which
// nothing runs any more. Once the server is stopped and every handle released, the runtime goes,
// and with its context the connection, and every descriptor they held is closed. A deferred
// request resumed after the shutdown, with a continuation that holds the runtime, leaves
// nothing queued in that context.
TEST_CASE("http runtime: a runtime shut down while a connection is open goes, with its descriptors, once the server is stopped and every handle is released", "[concurrency][gap]")
{
  const std::optional<std::vector<int>> descriptorsBefore = cm_support::processOpenDescriptors();
  if (!descriptorsBefore.has_value())
  {
    SKIP("the open descriptors of the process are not listed on this platform");
  }
  bool deferredRequest = false;
  bool resumedAfterShutdown = false;
  SECTION("an idle connection") {}
  SECTION("a connection whose request a frame-holding handler deferred")
  {
    deferredRequest = true;
  }
  SECTION("a connection whose deferred request is resumed after the shutdown with a continuation that holds the runtime")
  {
    deferredRequest = true;
    resumedAfterShutdown = true;
  }
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  {
    std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create();
    runtimeAlive = runtime;
    mcp_http::HttpServerOptions options = runtimeOptions();
    options.runtime = runtime;
    auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
    options.runtime.reset();
    const KeptResumes kept;
    httpRuntime->setFrameHoldingDeferrableRequestHandler(
      [deferring = kept.handler()](const std::shared_ptr<const mcp_http::ServerRequest> &request,
                                   const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
      {
        if (request->path == kWitnessTarget)
        {
          return textResponse(200U, "witness");
        }
        return deferring(request, resume);
      });
    httpRuntime->start();
    const std::uint16_t port = httpRuntime->localPort();

    asio::io_context clientContext {1};
    const std::unique_ptr<beast::tcp_stream> connection = connectTo(clientContext, port);
    if (deferredRequest)
    {
      writePost(*connection, "/mcp");
      REQUIRE(kept.awaitOne());
    }
    else
    {
      // The server accepts its connections in order: once a later one is answered, this one is
      // accepted.
      REQUIRE(post(port, "{}", std::nullopt, std::string(kWitnessTarget)).answered);
    }
    runtime->shutdown();
    if (resumedAfterShutdown)
    {
      kept.take()([runtime]() -> mcp_http::ServerResponse { return textResponse(200U, "after the shutdown"); });
    }
    httpRuntime->stop();
    httpRuntime.reset();
    runtime.reset();
  }
  CHECK(runtimeAlive.expired());
  CHECK(cm_support::descriptorsOpenedSince(*descriptorsBefore).empty());
}

// With one I/O thread kept busy, the reactor run between two tasks on it accepts a connection
// for the run, and the accept's completion is queued behind the second task (a reactor that
// performs an operation in the run that reads its event, as kqueue does). The run is stopped and
// the server started again before that completion runs: it belongs to the earlier run, so it
// neither serves the connection in the new run nor arms another accept there.
TEST_CASE("http runtime: a connection accepted for a run whose accept completes after a restart is dropped, and the new run serves", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("the order this case builds needs a readiness reactor; a completion port delivers the accept before the second task");
#endif
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const auto handled = std::make_shared<std::atomic<std::size_t>>(0U);
  httpRuntime.setRequestHandler(countingHandler(handled));
  httpRuntime.start();

  asio::io_context clientContext {1};
  std::unique_ptr<beast::tcp_stream> connection;
  {
    const IoThreadBlock first(runtime);
    REQUIRE(first.awaitEntered());
    connection = connectTo(clientContext, httpRuntime.localPort());
    writePost(*connection, "/mcp");
    const IoThreadBlock second(runtime);
    first.release();
    REQUIRE(second.awaitEntered());
    httpRuntime.stop();
    httpRuntime.start();
  }
  const Reply earlier = readReply(*connection);
  CHECK_FALSE(earlier.answered);
  CHECK(handled->load() == 0U);

  const Reply again = post(httpRuntime.localPort());
  CHECK(again.answered);
  CHECK(again.body == "served");
  CHECK(handled->load() == 1U);
  httpRuntime.stop();
}

// With one I/O thread kept busy, the reactor run between two tasks on it finds the request of a
// connection the first run accepted, and what reads it is queued behind the second task. The
// run is stopped and the server started again before that runs: the request belongs to the
// earlier run, whose handlers stopped with it, so it runs no handler in the new run and is
// answered that the server is shutting down.
TEST_CASE("http runtime: a request that a connection of an earlier run delivers after a restart runs no handler and is answered 503", "[concurrency][gap]")
{
#if defined(_WIN32)
  SKIP("the order this case builds needs a readiness reactor; a completion port delivers the request before the second task");
#endif
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  mcp_http::HttpServerRuntime httpRuntime(options);
  const auto handled = std::make_shared<std::atomic<std::size_t>>(0U);
  httpRuntime.setRequestHandler(countingHandler(handled));
  httpRuntime.start();
  const std::uint16_t port = httpRuntime.localPort();

  asio::io_context clientContext {1};
  const std::unique_ptr<beast::tcp_stream> connection = connectTo(clientContext, port);
  // The server accepts its connections in order: once a later one is answered, this one is
  // accepted and waits for its request.
  REQUIRE(post(port, "{}", std::nullopt, std::string(kWitnessTarget)).answered);
  {
    const IoThreadBlock first(runtime);
    REQUIRE(first.awaitEntered());
    writePost(*connection, "/mcp");
    const IoThreadBlock second(runtime);
    first.release();
    REQUIRE(second.awaitEntered());
    httpRuntime.stop();
    httpRuntime.start();
  }
  const Reply earlier = readReply(*connection);
  CHECK(handled->load() == 0U);
  REQUIRE(earlier.answered);
  CHECK(earlier.status == 503U);

  const Reply again = post(httpRuntime.localPort());
  CHECK(again.answered);
  CHECK(again.body == "served");
  CHECK(handled->load() == 1U);
  httpRuntime.stop();
}

// --- work of a connection that a shut-down runtime runs no more ------------------------------

// A continuation handed to a deferred request just before its runtime shuts down is queued for
// the strand of the request's connection, behind work that holds the runtime's only I/O thread,
// and the shutdown comes before that strand runs. Nothing runs that strand any more. The
// continuation holds the runtime, as the runner's continuation holds its servers and with them
// their runtime: the shutdown lets go of it, so the runtime goes once every handle is released.
TEST_CASE("http runtime: a continuation queued for a connection when its runtime shuts down does not keep the runtime once every handle is released", "[concurrency][gap]")
{
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  {
    mcp::runtime::RuntimeOptions runtimeConfig;
    runtimeConfig.ioThreads = 1;
    std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
    runtimeAlive = runtime;
    mcp_http::HttpServerOptions options = runtimeOptions();
    options.runtime = runtime;
    auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
    options.runtime.reset();
    const KeptResumes kept;
    httpRuntime->setDeferrableRequestHandler(kept.handler());
    httpRuntime->start();

    std::future<Reply> reply = postAsync(httpRuntime->localPort());
    REQUIRE(kept.awaitOne());
    std::future<void> shutDown;
    {
      const IoThreadBlock block(runtime);
      REQUIRE(block.awaitEntered());
      kept.take()([runtime]() -> mcp_http::ServerResponse { return textResponse(200U, "never delivered"); });
      shutDown = std::async(std::launch::async, [runtime]() -> void { runtime->shutdown(); });
      REQUIRE(awaitShutDown(*runtime));
    }
    REQUIRE(shutDown.wait_for(kStopBound) == std::future_status::ready);
    shutDown = {};
    httpRuntime->stop();
    httpRuntime.reset();
    runtime.reset();
    REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
    CHECK_FALSE(reply.get().answered);
  }
  // The runtime's threads are joined; whatever still holds it goes with the last handle.
  const auto gone = std::chrono::steady_clock::now() + kWait;
  while (!runtimeAlive.expired() && std::chrono::steady_clock::now() < gone)
  {
    std::this_thread::yield();
  }
  CHECK(runtimeAlive.expired());
}

namespace
{

/// Holds the last reference to an HttpServerRuntime and records the thread that destroys it, right
/// before the server goes.
class LastServerReference
{
public:
  LastServerReference(std::shared_ptr<mcp_http::HttpServerRuntime> server, std::shared_ptr<std::atomic<std::thread::id>> destroyedOn)
    : server_(std::move(server))
    , destroyedOn_(std::move(destroyedOn))
  {
  }

  ~LastServerReference()
  {
    destroyedOn_->store(std::this_thread::get_id());
    server_.reset();
  }

  LastServerReference(const LastServerReference &) = delete;
  LastServerReference(LastServerReference &&) = delete;
  auto operator=(const LastServerReference &) -> LastServerReference & = delete;
  auto operator=(LastServerReference &&) -> LastServerReference & = delete;

private:
  std::shared_ptr<mcp_http::HttpServerRuntime> server_;
  std::shared_ptr<std::atomic<std::thread::id>> destroyedOn_;
};

}  // namespace

// The shutdown of a runtime with threads, called on a thread of the application, destroys there
// the work still queued for a connection's strand. Here that work holds the last reference to the
// HttpServerRuntime, whose first stop() waits on another thread for the answer of a frame-holding
// deferral: the server's destructor stops it inside the shutdown, while that first stop(), once it
// finds the runtime shut down, waits for the shutdown. The destructor's stop() does not wait for
// the first one: the shutdown and the first stop() return, and the request ends without an answer.
TEST_CASE("http runtime: a server destroyed inside its runtime's shutdown while its first stop() waits on another thread returns, and so do the shutdown and that stop()",
          "[concurrency][gap]")
{
  mcp::runtime::RuntimeOptions runtimeConfig;
  runtimeConfig.ioThreads = 1;
  const std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::create(runtimeConfig);
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  auto httpRuntime = std::make_shared<mcp_http::HttpServerRuntime>(options);
  options.runtime.reset();
  const KeptResumes kept;
  httpRuntime->setFrameHoldingDeferrableRequestHandler(kept.handler());
  httpRuntime->start();
  std::future<Reply> reply = postAsync(httpRuntime->localPort());
  REQUIRE(kept.awaitOne());

  mcp_http::HttpServerRuntime *const server = httpRuntime.get();
  const auto destroyedOn = std::make_shared<std::atomic<std::thread::id>>();
  auto lastReference = std::make_shared<LastServerReference>(std::move(httpRuntime), destroyedOn);
  const IoThreadBlock block(runtime);
  REQUIRE(block.awaitEntered());
  // Queued for the connection's strand behind the block: the continuation holds the server.
  kept.take()([lastReference = std::move(lastReference)]() -> mcp_http::ServerResponse { return textResponse(200U, "never delivered"); });

  // The first stop(): it waits for the answer the frame-holding deferral promised.
  std::future<void> stopped = std::async(std::launch::async, [server]() -> void { server->stop(); });
  const auto stopBegun = std::chrono::steady_clock::now() + kWait;
  while (server->isRunning() && std::chrono::steady_clock::now() < stopBegun)
  {
    std::this_thread::yield();
  }
  REQUIRE_FALSE(server->isRunning());

  // The thread stays alive until the case ends: a thread that destroyed the server carries its id
  // only if it is that thread (see cm_support::ParkedThread).
  const cm_support::ParkedThread shutdown([runtime]() -> void { runtime->shutdown(); });
  // The I/O thread goes on once the server's destruction began: the runtime's context is stopped
  // by then, so the strand never runs the continuation, and the shutdown joins the thread.
  const auto destroyedBound = std::chrono::steady_clock::now() + kWait;
  while (destroyedOn->load() == std::thread::id {} && std::chrono::steady_clock::now() < destroyedBound)
  {
    std::this_thread::yield();
  }
  block.release();
  if (!shutdown.returnedWithin(kStopBound) || stopped.wait_for(kStopBound) != std::future_status::ready)
  {
    cm_support::failAndAbandon("the shutdown, or the first stop(), did not return");
  }

  CHECK(destroyedOn->load() == shutdown.id());
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  CHECK_FALSE(reply.get().answered);
}

namespace
{

/// An application's io_context and the one thread that runs it, the executors of an adopted
/// runtime: stopped and joined when destroyed, and the context with them. Declare it before what
/// uses its executors.
class ApplicationContext
{
public:
  ApplicationContext()
    : thread_(
        [this]() -> void
        {
          static_cast<void>(context_.run());
          runReturned_.set_value();
        })
  {
  }

  ~ApplicationContext()
  {
    work_.reset();
    context_.stop();
    thread_.join();
  }

  ApplicationContext(const ApplicationContext &) = delete;
  ApplicationContext(ApplicationContext &&) = delete;
  auto operator=(const ApplicationContext &) -> ApplicationContext & = delete;
  auto operator=(ApplicationContext &&) -> ApplicationContext & = delete;

  [[nodiscard]] auto executor() -> asio::any_io_executor { return context_.get_executor(); }

  /// Stops the context as the application does: its thread leaves run() once the handler it runs
  /// returns, and what is queued after the stop stays queued. What was queued before it may still
  /// run first: a completion port (Windows) delivers the stop behind the packets queued before it.
  auto stop() -> void { context_.stop(); }

  /// Waits (at most kWait) until the thread left run().
  [[nodiscard]] auto awaitRunReturned() const -> bool { return runReturnedSeen_.wait_for(kWait) == std::future_status::ready; }

  /// Waits (at most kWait) until the thread ran what is queued on the context, also what the
  /// handler it runs now queues before it returns: a task posted from a task queued now is queued
  /// behind all of that.
  [[nodiscard]] auto awaitQueuedWorkRan() -> bool
  {
    const auto ran = std::make_shared<std::promise<void>>();
    std::future<void> ranSeen = ran->get_future();
    asio::io_context &context = context_;
    asio::post(context, [&context, ran]() -> void { asio::post(context, [ran]() -> void { ran->set_value(); }); });
    return ranSeen.wait_for(kWait) == std::future_status::ready;
  }

private:
  asio::io_context context_ {1};
  asio::executor_work_guard<asio::io_context::executor_type> work_ {context_.get_executor()};
  std::promise<void> runReturned_;
  std::shared_future<void> runReturnedSeen_ {runReturned_.get_future().share()};
  std::thread thread_;
};

/// What a client of postBounded() saw.
struct BoundedReply
{
  bool answered = false;
  std::string body;
  /// The server ended the connection: before an answer, or after it while the client read on.
  bool closedByServer = false;
  /// The client's own limit ended the exchange.
  bool timedOut = false;
};

/// What a client of postBounded() does once it has the answer.
enum class AfterAnswer : std::uint8_t
{
  kDone,
  /// Reads on until the server ends the connection.
  kReadUntilClosed,
};

/// A POST on a thread of its own whose exchange ends at the latest after @p limit, so a
/// connection the server never ends does not hang the case.
auto postBounded(std::uint16_t port, std::chrono::seconds limit, AfterAnswer afterAnswer) -> std::future<BoundedReply>
{
  return std::async(std::launch::async,
                    [port, limit, afterAnswer]() -> BoundedReply
                    {
                      BoundedReply reply;
                      asio::io_context ioContext {1};
                      beast::tcp_stream stream {ioContext};
                      beast::flat_buffer buffer;
                      beast_http::request<beast_http::string_body> request {beast_http::verb::post, "/mcp", 11};
                      request.set(beast_http::field::host, "127.0.0.1");
                      request.set(beast_http::field::content_type, "application/json");
                      request.body() = "{}";
                      request.prepare_payload();
                      beast_http::response<beast_http::string_body> response;
                      std::array<char, 64> rest {};
                      const auto ended = [&reply](const beast::error_code &error) -> void
                      {
                        reply.timedOut = error == beast::error::timeout;
                        reply.closedByServer = !reply.timedOut;
                      };
                      std::function<void(beast::error_code, std::size_t)> readOn;
                      readOn = [&stream, &rest, &readOn, &ended](beast::error_code error, std::size_t) -> void
                      {
                        if (error)
                        {
                          ended(error);
                          return;
                        }
                        stream.async_read_some(asio::buffer(rest), readOn);
                      };
                      const auto onRead = [&](beast::error_code error, std::size_t) -> void
                      {
                        if (error)
                        {
                          ended(error);
                          return;
                        }
                        reply.answered = true;
                        reply.body = response.body();
                        if (afterAnswer == AfterAnswer::kReadUntilClosed)
                        {
                          stream.async_read_some(asio::buffer(rest), readOn);
                        }
                      };
                      const auto onWritten = [&](beast::error_code error, std::size_t) -> void
                      {
                        if (error)
                        {
                          ended(error);
                          return;
                        }
                        beast_http::async_read(stream, buffer, response, onRead);
                      };
                      stream.expires_after(limit);
                      stream.async_connect(asio::ip::tcp::endpoint {asio::ip::address_v4::loopback(), port},
                                           [&](beast::error_code error) -> void
                                           {
                                             if (error)
                                             {
                                               ended(error);
                                               return;
                                             }
                                             beast_http::async_write(stream, request, onWritten);
                                           });
                      static_cast<void>(ioContext.run());
                      return reply;
                    });
}

/// A step that waits until the case lets it go on: entered() is set when it waits, released()
/// is what it waits for.
struct HeldStep
{
  std::promise<void> entered;
  std::future<void> enteredSeen {entered.get_future()};
  std::promise<void> release;
  std::shared_future<void> released {release.get_future().share()};
  std::promise<void> returned;
  std::future<void> returnedSeen {returned.get_future()};
};

}  // namespace

// On a runtime that is shut down nothing runs a connection's strand any more, except a thread
// that was running it already: a thread of the application for an adopted runtime, whose
// shutdown joins no thread, or another thread of the runtime when the stop() runs on one of the
// runtime's own threads, where the shutdown joins none. The stop() leaves the connection to that
// thread instead of shutting it down under the handler it runs: here a deferred request's
// continuation, run on the connection's strand (no hop is installed), which answers the request
// after the stop() returned. The connection goes with its context at the latest: the
// application's io_context, or the context of the runtime with threads, which goes with the
// runtime object.
TEST_CASE("http runtime: stop() on a shut-down runtime leaves a connection whose strand another thread still runs to that thread, and the request gets its answer",
          "[concurrency][gap]")
{
  bool adopted = false;
  SECTION("an adopted runtime, the strand on the application's thread")
  {
    adopted = true;
  }
  SECTION("a runtime with threads, the stop() on another of its threads") {}

  std::optional<ApplicationContext> application;
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  if (adopted)
  {
    application.emplace();
    runtime = mcp::runtime::Runtime::adopt(application->executor(), application->executor(), application->executor());
  }
  else
  {
    runtime = mcp::runtime::Runtime::create();
  }
  const std::weak_ptr<mcp::runtime::Runtime> runtimeAlive = runtime;
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
  options.runtime.reset();
  const KeptResumes kept;
  httpRuntime->setDeferrableRequestHandler(kept.handler());
  httpRuntime->start();

  std::future<BoundedReply> reply = postBounded(httpRuntime->localPort(), kClientTimeout, AfterAnswer::kReadUntilClosed);
  REQUIRE(kept.awaitOne());
  // The runtime with threads: work on one of its handler threads stops the server once told.
  const auto stopper = std::make_shared<HeldStep>();
  mcp_http::HttpServerRuntime *const target = httpRuntime.get();
  if (!adopted)
  {
    asio::post(runtime->handlerExecutor(),
               [stopper, target]() -> void
               {
                 stopper->entered.set_value();
                 static_cast<void>(stopper->released.wait_for(kStopBound));
                 target->stop();
                 stopper->returned.set_value();
               });
    REQUIRE(stopper->enteredSeen.wait_for(kWait) == std::future_status::ready);
  }
  const auto continuation = std::make_shared<HeldStep>();
  kept.take()(
    [continuation]() -> mcp_http::ServerResponse
    {
      continuation->entered.set_value();
      static_cast<void>(continuation->released.wait_for(kStopBound));
      return textResponse(200U, "the continuation's answer");
    });
  REQUIRE(continuation->enteredSeen.wait_for(kWait) == std::future_status::ready);

  std::future<void> shutDown;
  std::future<void> stopped;
  bool stopReturned = false;
  if (adopted)
  {
    runtime->shutdown();
    stopped = std::async(std::launch::async, [target]() -> void { target->stop(); });
    stopReturned = stopped.wait_for(kStopBound) == std::future_status::ready;
  }
  else
  {
    // The shutdown joins the runtime's threads: the one in the continuation and the stopper's.
    shutDown = std::async(std::launch::async, [runtime]() -> void { runtime->shutdown(); });
    REQUIRE(awaitShutDown(*runtime));
    stopper->release.set_value();
    stopReturned = stopper->returnedSeen.wait_for(kStopBound) == std::future_status::ready;
  }
  continuation->release.set_value();
  if (!stopReturned || (shutDown.valid() && shutDown.wait_for(kStopBound) != std::future_status::ready))
  {
    cm_support::failAndAbandon("the stop() or the shutdown did not return");
  }

  // Every handle goes, then the context: the connection goes with it at the latest.
  stopped = {};
  shutDown = {};
  httpRuntime.reset();
  runtime.reset();
  application.reset();
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const BoundedReply received = reply.get();
  CHECK(received.answered);
  CHECK(received.body == "the continuation's answer");
  CHECK(received.closedByServer);
  CHECK_FALSE(received.timedOut);
  const auto gone = std::chrono::steady_clock::now() + kWait;
  while (!runtimeAlive.expired() && std::chrono::steady_clock::now() < gone)
  {
    std::this_thread::yield();
  }
  CHECK(runtimeAlive.expired());
}

// --- work handed to a connection's strand that an adopted runtime's context never runs ---------

namespace
{

/// The work an application's thread hands to a connection's strand right after the application
/// stopped its io_context, so that the strand never runs it.
enum class StrandWork : std::uint8_t
{
  /// A deferred request's continuation, resumed on the application's thread.
  kResumedContinuation,
  /// A request handler's answer.
  kHandlerAnswer,
  /// The result of a deferred request's second pass, run on the runner's hop.
  kSecondPassResult,
};

/// What the application does once its io_context's thread left run().
enum class ContextTeardown : std::uint8_t
{
  /// Lets go of every handle and destroys the context; never shuts the runtime down.
  kDestroyContext,
  /// Destroys the context, then shuts the runtime down.
  kDestroyContextThenShutDown,
};

/// Counts its destruction in a counter it shares.
class DestructionWitness
{
public:
  explicit DestructionWitness(std::shared_ptr<std::atomic<int>> destroyed)
    : destroyed_(std::move(destroyed))
  {
  }

  ~DestructionWitness() { destroyed_->fetch_add(1); }

  DestructionWitness(const DestructionWitness &) = delete;
  DestructionWitness(DestructionWitness &&) = delete;
  auto operator=(const DestructionWitness &) -> DestructionWitness & = delete;
  auto operator=(DestructionWitness &&) -> DestructionWitness & = delete;

private:
  std::shared_ptr<std::atomic<int>> destroyed_;
};

/// An adopted runtime over an application's io_context with one thread: that thread stops the
/// context and then hands @p work to the strand of a connection, so the strand never runs it. The
/// application stops the server, lets go of it and destroys the context, then (@p teardown)
/// shuts the runtime down. Whatever the strand's queue kept goes with the context: the runtime
/// is freed, the work destroyed and the connection closed, and nothing touches the context once
/// it is gone (AddressSanitizer).
auto runStrandWorkOfDestroyedContext(StrandWork work, ContextTeardown teardown) -> void
{
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  const auto destroyed = std::make_shared<std::atomic<int>>(0);
  std::future<BoundedReply> reply;
  {
    std::optional<ApplicationContext> application;
    application.emplace();
    ApplicationContext *const context = &*application;
    std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(application->executor(), application->executor(), application->executor());
    runtimeAlive = runtime;
    mcp_http::HttpServerOptions options = runtimeOptions();
    options.runtime = runtime;
    auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
    options.runtime.reset();
    const KeptResumes kept;
    // Held by the work: destroyed with it.
    const auto witness = std::make_shared<DestructionWitness>(destroyed);
    if (work == StrandWork::kHandlerAnswer)
    {
      httpRuntime->setRequestHandler(
        [context](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
        {
          context->stop();
          return textResponse(200U, "never delivered");
        });
    }
    else
    {
      httpRuntime->setDeferrableRequestHandler(kept.handler());
    }
    if (work == StrandWork::kSecondPassResult)
    {
      httpRuntime->setGuardedSecondPassHop([](const std::function<void()> &body) -> void { body(); });
    }
    httpRuntime->start();
    reply = postBounded(httpRuntime->localPort(), kClientTimeout, AfterAnswer::kDone);

    if (work == StrandWork::kResumedContinuation)
    {
      REQUIRE(kept.awaitOne());
      // Stopped before the hand-over: a completion port (Windows) runs what was queued before the
      // stop, a readiness reactor leaves it queued.
      asio::post(application->executor(),
                 [resume = kept.take(), witness, context]() -> void
                 {
                   context->stop();
                   resume([witness]() -> mcp_http::ServerResponse { return textResponse(200U, "never delivered"); });
                 });
    }
    else if (work == StrandWork::kSecondPassResult)
    {
      REQUIRE(kept.awaitOne());
      kept.take()(
        [witness, context]() -> mcp_http::ServerResponse
        {
          context->stop();
          return textResponse(200U, "never delivered");
        });
    }
    REQUIRE(application->awaitRunReturned());

    httpRuntime->stop();
    httpRuntime.reset();
    if (teardown == ContextTeardown::kDestroyContext)
    {
      runtime.reset();
      application.reset();
    }
    else
    {
      application.reset();
      runtime->shutdown();
      runtime.reset();
    }
  }
  const auto gone = std::chrono::steady_clock::now() + kWait;
  while (!runtimeAlive.expired() && std::chrono::steady_clock::now() < gone)
  {
    std::this_thread::yield();
  }
  CHECK(runtimeAlive.expired());
  CHECK(destroyed->load() == 1);
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const BoundedReply received = reply.get();
  CHECK_FALSE(received.answered);
  CHECK(received.closedByServer);
  CHECK_FALSE(received.timedOut);
}

}  // namespace

// The strand's queue holds the work handed to it only weakly (the run's registry owns it until
// it runs, and the shutdown of a runtime with contexts of its own destroys what is left there).
// An application that never shuts its adopted runtime down destroys its io_context instead: the
// work the strand did not run goes with the context, and with it the connection and the runtime
// it held.
TEST_CASE("http runtime: work queued for a connection's strand on an adopted runtime goes with the application's io_context, which frees the runtime and closes the connection",
          "[concurrency][gap]")
{
  StrandWork work = StrandWork::kResumedContinuation;
  SECTION("a resumed continuation") {}
  SECTION("a request handler's answer")
  {
    work = StrandWork::kHandlerAnswer;
  }
  SECTION("the result of a second pass")
  {
    work = StrandWork::kSecondPassResult;
  }
  runStrandWorkOfDestroyedContext(work, ContextTeardown::kDestroyContext);
}

// As above, and the application shuts the runtime down after its io_context is gone: the work is
// gone already, so the shutdown destroys nothing that lived on that context.
TEST_CASE("http runtime: a runtime shut down after the application destroyed its io_context with work queued for a connection's strand touches nothing of that context",
          "[concurrency][gap]")
{
  StrandWork work = StrandWork::kResumedContinuation;
  SECTION("a resumed continuation") {}
  SECTION("a request handler's answer")
  {
    work = StrandWork::kHandlerAnswer;
  }
  SECTION("the result of a second pass")
  {
    work = StrandWork::kSecondPassResult;
  }
  runStrandWorkOfDestroyedContext(work, ContextTeardown::kDestroyContextThenShutDown);
}

// The application shuts its adopted runtime down while its stopped io_context still holds a
// continuation queued for a connection's strand: the shutdown leaves it to the context, as the
// context holds it, and destroys none of it - nothing that lives on that context is destroyed on
// the thread that shuts the runtime down, which may run while another thread destroys the context.
// The continuation goes with the context, and with it the connection and the runtime it held.
TEST_CASE("http runtime: the shutdown of an adopted runtime leaves a continuation queued for a connection's strand to the application's io_context, which destroys it",
          "[concurrency][gap]")
{
  std::weak_ptr<mcp::runtime::Runtime> runtimeAlive;
  const auto destroyed = std::make_shared<std::atomic<int>>(0);
  int destroyedByShutdown = -1;
  std::future<BoundedReply> reply;
  {
    std::optional<ApplicationContext> application;
    application.emplace();
    ApplicationContext *const context = &*application;
    std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(application->executor(), application->executor(), application->executor());
    runtimeAlive = runtime;
    mcp_http::HttpServerOptions options = runtimeOptions();
    options.runtime = runtime;
    auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
    options.runtime.reset();
    const KeptResumes kept;
    httpRuntime->setDeferrableRequestHandler(kept.handler());
    httpRuntime->start();
    reply = postBounded(httpRuntime->localPort(), kClientTimeout, AfterAnswer::kDone);
    REQUIRE(kept.awaitOne());
    // The application's thread stops the context and then resumes the request, so the strand never
    // runs the continuation, which alone holds the witness. The stop comes first: a completion port
    // (Windows) runs what was queued before the stop, a readiness reactor leaves it queued.
    asio::post(application->executor(),
               [resume = kept.take(), destroyed, context]() -> void
               {
                 context->stop();
                 resume([witness = std::make_shared<DestructionWitness>(destroyed)]() -> mcp_http::ServerResponse { return textResponse(200U, "never delivered"); });
               });
    REQUIRE(application->awaitRunReturned());

    httpRuntime->stop();
    httpRuntime.reset();
    runtime->shutdown();
    destroyedByShutdown = destroyed->load();
    runtime.reset();
    application.reset();
  }
  CHECK(destroyedByShutdown == 0);
  const auto gone = std::chrono::steady_clock::now() + kWait;
  while (!runtimeAlive.expired() && std::chrono::steady_clock::now() < gone)
  {
    std::this_thread::yield();
  }
  CHECK(runtimeAlive.expired());
  CHECK(destroyed->load() == 1);
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const BoundedReply received = reply.get();
  CHECK_FALSE(received.answered);
  CHECK(received.closedByServer);
  CHECK_FALSE(received.timedOut);
}

// The shutdown of an adopted runtime stops none of the application's threads: the application's
// io_context still runs what it holds, also the work handed to a connection's strand before the
// shutdown, and the request gets that answer. Here the application's only thread is busy while the
// work is handed over and the runtime is shut down, and runs the work afterwards. The work is the
// only one the connection's strand holds then: a strand that holds more runs the first, and the
// rest go with the context, because the strand goes on through the runtime's executor, which runs
// nothing once the runtime is shut down.
TEST_CASE("http runtime: work handed to a connection's strand before an adopted runtime's shutdown runs on the application's io_context, and the request gets its answer",
          "[concurrency][gap]")
{
  bool handlerAnswer = false;
  SECTION("a continuation resumed before the shutdown") {}
  SECTION("a request handler's answer")
  {
    handlerAnswer = true;
  }

  ApplicationContext application;
  ApplicationContext *const context = &application;
  std::shared_ptr<mcp::runtime::Runtime> runtime = mcp::runtime::Runtime::adopt(application.executor(), application.executor(), application.executor());
  mcp_http::HttpServerOptions options = runtimeOptions();
  options.runtime = runtime;
  auto httpRuntime = std::make_unique<mcp_http::HttpServerRuntime>(options);
  options.runtime.reset();
  // Keeps the application's only thread from when it runs it until released: what is posted to
  // the context meanwhile waits behind it.
  const auto busy = std::make_shared<HeldStep>();
  const auto keepBusy = [context, busy]() -> void
  {
    asio::post(context->executor(),
               [busy]() -> void
               {
                 busy->entered.set_value();
                 static_cast<void>(busy->released.wait_for(kStopBound));
               });
  };
  const KeptResumes kept;
  if (handlerAnswer)
  {
    httpRuntime->setRequestHandler(
      [keepBusy](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        // Queued before the answer, which the server hands to the strand once this call returned.
        keepBusy();
        return textResponse(200U, "the handler's answer");
      });
  }
  else
  {
    httpRuntime->setDeferrableRequestHandler(kept.handler());
  }
  httpRuntime->start();
  std::future<BoundedReply> reply = postBounded(httpRuntime->localPort(), kClientTimeout, AfterAnswer::kDone);
  if (!handlerAnswer)
  {
    REQUIRE(kept.awaitOne());
    // The handler's deferral reaches the strand first.
    REQUIRE(application.awaitQueuedWorkRan());
    keepBusy();
  }
  REQUIRE(busy->enteredSeen.wait_for(kWait) == std::future_status::ready);
  if (!handlerAnswer)
  {
    // Handed to the strand while the application's thread is busy: queued behind it.
    kept.take()([]() -> mcp_http::ServerResponse { return textResponse(200U, "the continuation's answer"); });
  }

  runtime->shutdown();
  busy->release.set_value();
  REQUIRE(reply.wait_for(kClientTimeout + kWait) == std::future_status::ready);
  const BoundedReply received = reply.get();
  CHECK(received.answered);
  CHECK(received.body == (handlerAnswer ? "the handler's answer" : "the continuation's answer"));
  CHECK_FALSE(received.timedOut);

  httpRuntime->stop();
  httpRuntime.reset();
  runtime.reset();
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

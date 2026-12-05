// HttpServerRuntime::setDeferrableRequestHandler: a handler may return no
// response and hand it in later through the resume function, without a
// thread of the runtime waiting in between.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = boost::beast::http;
namespace mcp_http = mcp::transport::http;
using tcp = asio::ip::tcp;

constexpr std::chrono::seconds kClientTimeout {20};
constexpr std::chrono::seconds kWait {10};

auto serverOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options;
  options.endpoint.path = "/mcp";
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.bindLocalhostOnly = true;
  options.endpoint.port = 0;
  return options;
}

auto textResponse(std::uint16_t status, std::string body) -> mcp_http::ServerResponse
{
  mcp_http::ServerResponse response;
  response.statusCode = status;
  response.body = std::move(body);
  return response;
}

/// What one client saw: the status and body, or nothing when the connection
/// ended without a response.
struct Reply
{
  bool answered = false;
  unsigned status = 0;
  std::string body;
};

auto post(std::uint16_t port, const std::string &target) -> Reply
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
    request.body() = "{}";
    request.prepare_payload();
    beast_http::write(stream, request);

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> response;
    beast_http::read(stream, buffer, response);
    reply.answered = true;
    reply.status = response.result_int();
    reply.body = response.body();
  }
  catch (const std::exception &)
  {
    // Connection closed without a response.
  }

  return reply;
}

auto postAsync(std::uint16_t port, std::string target) -> std::future<Reply>
{
  return std::async(std::launch::async, [port, target = std::move(target)]() -> Reply { return post(port, target); });
}

auto ready(std::future<Reply> &reply, std::chrono::milliseconds within) -> bool
{
  return reply.wait_for(within) == std::future_status::ready;
}

/// The resume functions of the requests a handler deferred. Shared with the
/// handler, which the runtime calls on its own threads.
class Deferred
{
public:
  /// Defers every request to "/deferred" and answers every other one at once.
  [[nodiscard]] auto handler() const -> mcp_http::HttpDeferrableRequestHandler
  {
    const std::shared_ptr<State> state = state_;
    return [state](const std::shared_ptr<const mcp_http::ServerRequest> &request, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      if (request->path != "/deferred")
      {
        return textResponse(200, "now");
      }

      {
        const std::scoped_lock lock(state->mutex);
        state->resumes.push_back(resume);
      }
      state->arrived.notify_all();
      return std::nullopt;
    };
  }

  /// Waits until `count` requests are deferred.
  [[nodiscard]] auto await(std::size_t count) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->arrived.wait_for(lock, kWait, [this, count]() -> bool { return state_->resumes.size() >= count; });
  }

  [[nodiscard]] auto resume(std::size_t index) const -> mcp_http::HttpResumeFunction
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->resumes.at(index);
  }

private:
  struct State
  {
    std::mutex mutex;
    std::condition_variable arrived;
    std::vector<mcp_http::HttpResumeFunction> resumes;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace

TEST_CASE("HttpServerRuntime sends a deferred response once another thread resumes the request", "[transport][http][runtime][deferred]")
{
  const Deferred deferred;
  mcp_http::HttpServerRuntime server(serverOptions());
  server.setDeferrableRequestHandler(deferred.handler());
  server.start();

  std::future<Reply> reply = postAsync(server.localPort(), "/deferred");
  REQUIRE(deferred.await(1U));
  REQUIRE_FALSE(ready(reply, std::chrono::milliseconds(200)));

  auto continuationThread = std::make_shared<std::promise<std::thread::id>>();
  std::future<std::thread::id> ranOn = continuationThread->get_future();
  deferred.resume(0U)(
    [continuationThread]() -> mcp_http::ServerResponse
    {
      continuationThread->set_value(std::this_thread::get_id());
      return textResponse(200, "later");
    });

  REQUIRE(ready(reply, kWait));
  const Reply received = reply.get();
  REQUIRE(received.answered);
  REQUIRE(received.status == 200U);
  REQUIRE(received.body == "later");
  // The continuation runs on the runtime's threads, not on the thread that resumed.
  REQUIRE(ranOn.get() != std::this_thread::get_id());
  server.stop();
}

TEST_CASE("HttpServerRuntime keeps serving while more requests are deferred than it has threads", "[transport][http][runtime][deferred]")
{
  constexpr std::size_t kDeferredRequests = 8U;
  const Deferred deferred;
  mcp_http::HttpServerOptions options = serverOptions();
  options.workerThreadCount = 1U;
  mcp_http::HttpServerRuntime server(options);
  server.setDeferrableRequestHandler(deferred.handler());
  server.start();

  std::vector<std::future<Reply>> waiting;
  for (std::size_t index = 0; index < kDeferredRequests; ++index)
  {
    waiting.push_back(postAsync(server.localPort(), "/deferred"));
  }
  REQUIRE(deferred.await(kDeferredRequests));

  // A thread per waiting request would have none left for this one.
  std::future<Reply> immediate = postAsync(server.localPort(), "/now");
  REQUIRE(ready(immediate, kWait));
  REQUIRE(immediate.get().body == "now");

  for (std::future<Reply> &request : waiting)
  {
    REQUIRE_FALSE(ready(request, std::chrono::milliseconds(0)));
  }

  // Requests are deferred in the order they arrive, which is not the order they were sent in.
  std::vector<std::string> expected;
  for (std::size_t index = 0; index < kDeferredRequests; ++index)
  {
    expected.push_back("later-" + std::to_string(index));
    deferred.resume(index)([index]() -> mcp_http::ServerResponse { return textResponse(200, "later-" + std::to_string(index)); });
  }

  std::vector<std::string> bodies;
  for (std::future<Reply> &request : waiting)
  {
    REQUIRE(ready(request, kWait));
    const Reply received = request.get();
    REQUIRE(received.status == 200U);
    bodies.push_back(received.body);
  }
  std::sort(bodies.begin(), bodies.end());
  REQUIRE(bodies == expected);
  server.stop();
}

TEST_CASE("HttpServerRuntime answers 503 when a deferred request is not resumed in time", "[transport][http][runtime][deferred]")
{
  const Deferred deferred;
  mcp_http::HttpServerOptions options = serverOptions();
  options.deferredRequestTimeout = std::chrono::milliseconds(150);
  mcp_http::HttpServerRuntime server(options);
  server.setDeferrableRequestHandler(deferred.handler());
  server.start();

  std::future<Reply> reply = postAsync(server.localPort(), "/deferred");
  REQUIRE(deferred.await(1U));
  REQUIRE(ready(reply, kWait));
  const Reply received = reply.get();
  REQUIRE(received.answered);
  REQUIRE(received.status == 503U);

  // Too late: the continuation is dropped unrun.
  auto ran = std::make_shared<std::atomic<bool>>(false);
  deferred.resume(0U)(
    [ran]() -> mcp_http::ServerResponse
    {
      ran->store(true);
      return textResponse(200, "late");
    });
  server.stop();
  REQUIRE_FALSE(ran->load());
}

TEST_CASE("HttpServerRuntime uses the first resume and turns a throwing continuation into a 500", "[transport][http][runtime][deferred]")
{
  const Deferred deferred;
  mcp_http::HttpServerRuntime server(serverOptions());
  server.setDeferrableRequestHandler(deferred.handler());
  server.start();

  std::future<Reply> first = postAsync(server.localPort(), "/deferred");
  REQUIRE(deferred.await(1U));
  auto secondRan = std::make_shared<std::atomic<bool>>(false);
  deferred.resume(0U)([]() -> mcp_http::ServerResponse { return textResponse(200, "first"); });
  deferred.resume(0U)(
    [secondRan]() -> mcp_http::ServerResponse
    {
      secondRan->store(true);
      return textResponse(200, "second");
    });
  REQUIRE(ready(first, kWait));
  REQUIRE(first.get().body == "first");

  std::future<Reply> failing = postAsync(server.localPort(), "/deferred");
  REQUIRE(deferred.await(2U));
  deferred.resume(1U)([]() -> mcp_http::ServerResponse { throw std::runtime_error("continuation failed"); });
  REQUIRE(ready(failing, kWait));
  REQUIRE(failing.get().status == 500U);

  server.stop();
  REQUIRE_FALSE(secondRan->load());
}

TEST_CASE("HttpServerRuntime ignores a resume for a request its handler answered at once", "[transport][http][runtime][deferred]")
{
  auto ran = std::make_shared<std::atomic<bool>>(false);
  mcp_http::HttpServerRuntime server(serverOptions());
  server.setDeferrableRequestHandler(
    [ran](const std::shared_ptr<const mcp_http::ServerRequest> &, const mcp_http::HttpResumeFunction &resume) -> std::optional<mcp_http::ServerResponse>
    {
      resume(
        [ran]() -> mcp_http::ServerResponse
        {
          ran->store(true);
          return textResponse(200, "resumed");
        });
      return textResponse(200, "returned");
    });
  server.start();

  const Reply received = post(server.localPort(), "/mcp");
  REQUIRE(received.status == 200U);
  REQUIRE(received.body == "returned");
  server.stop();
  REQUIRE_FALSE(ran->load());
}

TEST_CASE("HttpServerRuntime stops with a deferred request pending and ignores resumes after it is gone", "[transport][http][runtime][deferred]")
{
  const Deferred deferred;
  auto ran = std::make_shared<std::atomic<bool>>(false);
  std::future<Reply> reply;
  {
    mcp_http::HttpServerOptions options = serverOptions();
    options.deferredRequestTimeout = std::chrono::milliseconds(0);  // no deadline: only stop() ends the wait
    mcp_http::HttpServerRuntime server(options);
    server.setDeferrableRequestHandler(deferred.handler());
    server.start();

    reply = postAsync(server.localPort(), "/deferred");
    REQUIRE(deferred.await(1U));

    // A hang is the failure mode, so stop() runs where the test can time it.
    std::future<void> stopped = std::async(std::launch::async, [&server]() -> void { server.stop(); });
    REQUIRE(stopped.wait_for(kWait) == std::future_status::ready);
    stopped.get();
    REQUIRE_FALSE(server.isRunning());

    REQUIRE(ready(reply, kWait));
    REQUIRE_FALSE(reply.get().answered);

    deferred.resume(0U)(
      [ran]() -> mcp_http::ServerResponse
      {
        ran->store(true);
        return textResponse(200, "after stop");
      });
  }

  // The runtime is destroyed; the resume function is still safe to call.
  deferred.resume(0U)(
    [ran]() -> mcp_http::ServerResponse
    {
      ran->store(true);
      return textResponse(200, "after destruction");
    });
  REQUIRE_FALSE(ran->load());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// readability-function-cognitive-complexity)

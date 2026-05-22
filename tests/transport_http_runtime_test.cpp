#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = boost::beast::http;
namespace mcp_transport = mcp::transport;
namespace mcp_http = mcp::transport::http;
using tcp = asio::ip::tcp;

constexpr std::chrono::milliseconds kShortIoTimeout {1000};
constexpr std::chrono::milliseconds kIdleAcceptWait {100};
constexpr std::chrono::milliseconds kStopWaitStep {10};
constexpr std::chrono::milliseconds kStopWaitTimeout {1000};

auto makeClientOptions(std::string endpointUrl) -> mcp_transport::http::HttpClientOptions
{
  mcp_transport::http::HttpClientOptions options;
  options.endpointUrl = std::move(endpointUrl);
  return options;
}

auto makeServerOptions() -> mcp_transport::http::HttpServerOptions
{
  mcp_transport::http::HttpServerOptions options;
  options.endpoint.path = "/mcp";
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.bindLocalhostOnly = true;
  options.endpoint.port = 0;
  options.connectionIoTimeout = kShortIoTimeout;
  return options;
}

auto makeOkResponseHandler() -> mcp_http::HttpRequestHandler
{
  return [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    response.body = "ok";
    return response;
  };
}

auto sendRawPost(std::uint16_t port, std::chrono::milliseconds timeout) -> beast_http::response<beast_http::string_body>
{
  asio::io_context ioContext {1};
  beast::tcp_stream stream {ioContext};
  stream.expires_after(timeout);
  stream.connect({asio::ip::address_v4::loopback(), port});

  beast_http::request<beast_http::string_body> request {beast_http::verb::post, "/mcp", 11};
  request.set(beast_http::field::host, "127.0.0.1");
  request.set(beast_http::field::content_type, "application/json");
  request.body() = "{}";
  request.prepare_payload();

  beast_http::write(stream, request);

  beast::flat_buffer buffer;
  beast_http::response<beast_http::string_body> response;
  beast_http::read(stream, buffer, response);

  beast::error_code error;
  stream.socket().shutdown(tcp::socket::shutdown_both, error);
  return response;
}

auto openIdleConnection(std::uint16_t port, asio::io_context &ioContext) -> tcp::socket
{
  tcp::socket socket {ioContext};
  socket.connect({asio::ip::address_v4::loopback(), port});

  const std::string partialRequest = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n";
  asio::write(socket, asio::buffer(partialRequest));
  std::this_thread::sleep_for(kIdleAcceptWait);
  return socket;
}

}  // namespace

TEST_CASE("HTTP server runtime basic operations", "[transport][http][runtime]")
{
  // Placeholder test - will be expanded in future tasks
  REQUIRE(true);
}

TEST_CASE("HttpServerRuntime idle accepted connection does not starve later clients", "[transport][http][runtime][threading]")
{
  mcp_transport::http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  asio::io_context idleIoContext {1};
  tcp::socket idleSocket = openIdleConnection(server.localPort(), idleIoContext);

  bool requestSucceeded = false;
  std::string failure;
  try
  {
    const beast_http::response<beast_http::string_body> response = sendRawPost(server.localPort(), kShortIoTimeout);
    requestSucceeded = response.result() == beast_http::status::ok && response.body() == "ok";
  }
  catch (const std::exception &error)
  {
    failure = error.what();
  }

  beast::error_code closeError;
  idleSocket.close(closeError);
  server.stop();

  INFO(failure);
  REQUIRE(requestSucceeded);
}

TEST_CASE("HttpServerRuntime stop closes idle active connections", "[transport][http][runtime][threading]")
{
  mcp_transport::http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  asio::io_context idleIoContext {1};
  tcp::socket idleSocket = openIdleConnection(server.localPort(), idleIoContext);

  std::atomic<bool> stopReturned {false};
  std::thread stopThread(
    [&server, &stopReturned]() -> void
    {
      server.stop();
      stopReturned.store(true);
    });

  const auto deadline = std::chrono::steady_clock::now() + kStopWaitTimeout;
  while (!stopReturned.load() && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(kStopWaitStep);
  }

  if (!stopReturned.load())
  {
    beast::error_code closeError;
    idleSocket.close(closeError);
  }

  if (stopThread.joinable())
  {
    stopThread.join();
  }

  beast::error_code closeError;
  idleSocket.close(closeError);
  REQUIRE(stopReturned.load());
}

TEST_CASE("HttpClientRuntime rejects invalid endpoint URLs", "[transport][http][runtime][url]")
{
  SECTION("empty URL throws std::invalid_argument")
  {
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("")), std::invalid_argument);
  }

  SECTION("missing scheme throws std::invalid_argument")
  {
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("localhost:8080/mcp")), std::invalid_argument);
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("//localhost:8080/mcp")), std::invalid_argument);
  }

  SECTION("unsupported scheme throws std::invalid_argument")
  {
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("ftp://localhost:8080/mcp")), std::invalid_argument);
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("ws://localhost:8080/mcp")), std::invalid_argument);
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("file:///tmp/mcp")), std::invalid_argument);
  }

  SECTION("empty host throws std::invalid_argument")
  {
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://:8080/mcp")), std::invalid_argument);
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http:///mcp")), std::invalid_argument);
  }

  SECTION("userinfo in authority throws std::invalid_argument")
  {
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://user@localhost/mcp")), std::invalid_argument);
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("https://user:pass@localhost/mcp")), std::invalid_argument);
  }

  SECTION("invalid IPv6 authority throws std::invalid_argument")
  {
    // Missing closing bracket
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://[::1:8080/mcp")), std::invalid_argument);

    // Missing colon before port after IPv6 address (e.g., "[::1]8080" instead of "[::1]:8080")
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://[::1]8080/mcp")), std::invalid_argument);

    // Invalid character after IPv6 address (anything other than ':' or '/')
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://[::1]-8080/mcp")), std::invalid_argument);

    // Only opening bracket without content
    REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(makeClientOptions("http://[")), std::invalid_argument);  // NOLINT(bugprone-throw-keyword-missing)
  }
}

TEST_CASE("HttpClientRuntime normalizes endpoint request target and strips fragments", "[transport][http][runtime][url]")
{
  mcp_transport::http::HttpServerRuntime server(makeServerOptions());

  std::mutex observedMutex;
  std::optional<std::string> observedPath;
  server.setRequestHandler(
    [&observedMutex, &observedPath](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      {
        const std::scoped_lock lock(observedMutex);
        observedPath = request.path;
      }

      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = "ok";
      return response;
    });
  server.start();

  const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.localPort()) + "?mode=test#fragment";
  const mcp_transport::http::HttpClientRuntime client(makeClientOptions(endpoint));

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path.clear();
  request.body = "{}";

  const mcp_http::ServerResponse response = client.execute(request);
  REQUIRE(response.statusCode == 200);

  {
    const std::scoped_lock lock(observedMutex);
    REQUIRE(observedPath.has_value());
    REQUIRE(*observedPath == "/?mode=test");
  }

  server.stop();
}

#if !MCP_SDK_ENABLE_TLS
TEST_CASE("HttpClientRuntime rejects HTTPS endpoint when TLS is disabled", "[transport][http][runtime][tls]")
{
  const auto options = makeClientOptions("https://localhost:8443/mcp");
  REQUIRE_THROWS_AS(mcp_transport::http::HttpClientRuntime(options), std::invalid_argument);
}

TEST_CASE("HttpServerRuntime rejects TLS configuration when TLS is disabled", "[transport][http][runtime][tls]")
{
  mcp_transport::http::HttpServerOptions options = makeServerOptions();
  mcp_http::ServerTlsConfiguration tls;
  tls.certificateChainFile = "/path/to/cert.pem";
  tls.privateKeyFile = "/path/to/key.pem";
  options.tls = std::move(tls);

  mcp_transport::http::HttpServerRuntime server(std::move(options));
  // The TLS validation happens at start() time, not construction
  REQUIRE_THROWS_AS(server.start(), std::invalid_argument);
}
#endif

TEST_CASE("HttpServerRuntime rejects incomplete TLS configuration", "[transport][http][runtime][tls]")
{
#if MCP_SDK_ENABLE_TLS
  SECTION("missing certificate file throws std::invalid_argument")
  {
    mcp_transport::http::HttpServerOptions options = makeServerOptions();
    mcp_http::ServerTlsConfiguration tls;
    tls.certificateChainFile = "";
    tls.privateKeyFile = "/path/to/key.pem";
    options.tls = std::move(tls);

    mcp_transport::http::HttpServerRuntime server(std::move(options));
    REQUIRE_THROWS_AS(server.start(), std::invalid_argument);
  }

  SECTION("missing private key file throws std::invalid_argument")
  {
    mcp_transport::http::HttpServerOptions options = makeServerOptions();
    mcp_http::ServerTlsConfiguration tls;
    tls.certificateChainFile = "/path/to/cert.pem";
    tls.privateKeyFile = "";
    options.tls = std::move(tls);

    mcp_transport::http::HttpServerRuntime server(std::move(options));
    REQUIRE_THROWS_AS(server.start(), std::invalid_argument);
  }

  SECTION("both missing throws std::invalid_argument")
  {
    mcp_transport::http::HttpServerOptions options = makeServerOptions();
    mcp_http::ServerTlsConfiguration tls;
    tls.certificateChainFile = "";
    tls.privateKeyFile = "";
    options.tls = std::move(tls);

    mcp_transport::http::HttpServerRuntime server(std::move(options));
    REQUIRE_THROWS_AS(server.start(), std::invalid_argument);
  }
#endif
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)

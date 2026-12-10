#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/blocked_address.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/http_client_address_blocked_error.hpp>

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

// ---------------------------------------------------------------------------
// Async thread pool and connection admission tests
// ---------------------------------------------------------------------------

// workerThreadCount is runner-only since the runtime migration: a standalone runtime
// takes its I/O thread count from the runtime it is given (RuntimeOptions of an injected
// runtime), or from the process-shared runtime when none is. The runner-side sizing is
// witnessed by the runner tests (server_streamable_http_runner_test, gap_http_runner_test)
// and the injected-runtime sizing by the re-pointed GAP-P-316/317.
TEST_CASE("HttpServerRuntime runs on the process runtime by default and on the runtime it is given", "[transport][http][runtime][async]")
{
  SECTION("default options serve on the process runtime")
  {
    mcp_http::HttpServerOptions options = makeServerOptions();
    mcp_transport::http::HttpServerRuntime server(options);
    server.setRequestHandler(makeOkResponseHandler());
    REQUIRE_NOTHROW(server.start());
    // Server must accept requests
    const auto response = sendRawPost(server.localPort(), kShortIoTimeout);
    REQUIRE(response.result() == beast_http::status::ok);
    server.stop();
  }

  SECTION("an injected runtime with one I/O thread serves")
  {
    mcp::runtime::RuntimeOptions runtimeConfig;
    runtimeConfig.ioThreads = 1;
    const std::shared_ptr<mcp::runtime::Runtime> ioRuntime = mcp::runtime::Runtime::create(runtimeConfig);

    mcp_http::HttpServerOptions options = makeServerOptions();
    options.runtime = ioRuntime;
    mcp_transport::http::HttpServerRuntime server(options);
    server.setRequestHandler(makeOkResponseHandler());
    REQUIRE_NOTHROW(server.start());
    const auto response = sendRawPost(server.localPort(), kShortIoTimeout);
    REQUIRE(response.result() == beast_http::status::ok);
    server.stop();
  }
}

TEST_CASE("HttpServerRuntime max connections is enforced", "[transport][http][runtime][async]")
{
  constexpr std::size_t kMaxConns = 4;
  mcp_http::HttpServerOptions options = makeServerOptions();
  options.limits.maxConnections = kMaxConns;
  options.connectionIoTimeout = std::chrono::seconds(5);

  mcp_transport::http::HttpServerRuntime server(options);
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  // Open maxConnections + 1 connections without sleeps between them.
  // The OS accept backlog absorbs the burst; the async accept chain
  // processes them sequentially. Connection #(maxConnections+1) is
  // rejected by the admission check.
  // The io_context must be declared before the sockets: at scope exit the
  // sockets' destructors run first, and a socket must never outlive its
  // io_context (its destructor touches the context's service).
  asio::io_context ioContext {1};
  std::vector<tcp::socket> sockets;
  sockets.reserve(kMaxConns + 1);

  for (std::size_t i = 0; i < kMaxConns + 1; ++i)
  {
    tcp::socket socket {ioContext};
    socket.connect({asio::ip::address_v4::loopback(), server.localPort()});
    sockets.push_back(std::move(socket));
  }

  // All kMaxConns admission slots are now held by the sessions serving the
  // first connections (their reads are pending — nothing has been sent yet),
  // so the extra connection must be rejected by the admission check. Wait
  // until the server has processed it (the client observes EOF or a reset
  // on the rejected socket) before sending anything: otherwise a slow accept
  // chain could let the requests race the admission decision and free a slot
  // early, which would make the success count below timing-dependent.
  {
    char probe = 0;
    beast::error_code probeEc;
    const std::size_t probeBytes = sockets.back().receive(asio::buffer(&probe, 1), 0, probeEc);
    const bool rejectedProbe = probeBytes == 0 || static_cast<bool>(probeEc);
    REQUIRE(rejectedProbe);
  }

  // Now send complete requests on all sockets: the first kMaxConns
  // connections get a 200; the rejected one observes the reset/closed
  // connection and is not counted.
  std::size_t successCount = 0;
  for (auto &socket : sockets)
  {
    beast::tcp_stream stream {std::move(socket)};
    stream.expires_after(std::chrono::seconds(2));

    beast_http::request<beast_http::string_body> request {beast_http::verb::post, "/mcp", 11};
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::content_type, "application/json");
    request.body() = "{}";
    request.prepare_payload();

    beast::error_code writeEc;
    beast_http::write(stream, request, writeEc);
    if (!writeEc)
    {
      beast::flat_buffer buffer;
      beast_http::response<beast_http::string_body> response;
      beast::error_code readEc;
      beast_http::read(stream, buffer, response, readEc);
      if (!readEc && response.result() == beast_http::status::ok)
      {
        ++successCount;
      }
    }

    beast::error_code closeEc;
    stream.socket().shutdown(tcp::socket::shutdown_both, closeEc);
  }

  REQUIRE(successCount == kMaxConns);
  server.stop();
}

TEST_CASE("HttpServerRuntime connection error does not stop the server", "[transport][http][runtime][async]")
{
  mcp_transport::http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  // Open a connection, send partial data, then close abruptly
  {
    asio::io_context ioContext {1};
    tcp::socket socket {ioContext};
    socket.connect({asio::ip::address_v4::loopback(), server.localPort()});
    const std::string partialRequest = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    asio::write(socket, asio::buffer(partialRequest));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Close without completing the request
    beast::error_code closeEc;
    socket.shutdown(tcp::socket::shutdown_both, closeEc);
    socket.close(closeEc);
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Server should still accept new requests
  const auto response = sendRawPost(server.localPort(), kShortIoTimeout);
  REQUIRE(response.result() == beast_http::status::ok);
  REQUIRE(response.body() == "ok");

  server.stop();
  REQUIRE_FALSE(server.isRunning());
}

TEST_CASE("HttpServerRuntime stop returns with an idle connection and no deadlines", "[transport][http][runtime][async]")
{
  // connectionIoTimeout <= 0 disables the stream deadline entirely: an idle
  // session's async_read would stay pending forever without cancellation.
  // stop() must still terminate the session and return promptly.
  mcp_http::HttpServerOptions options = makeServerOptions();
  options.connectionIoTimeout = std::chrono::milliseconds(0);
  options.limits.maxConnections = 1;
  mcp_transport::http::HttpServerRuntime server(options);
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  // A bare connect() only completes the TCP handshake — it does not prove
  // the server admitted the connection. Use the single admission slot as a
  // barrier: the second connection can only be rejected once the first
  // connection's session is registered and holding the slot (its read is
  // pending), which is the state stop() must cancel.
  {
    asio::io_context ioContext {1};
    tcp::socket idleSocket {ioContext};
    idleSocket.connect({asio::ip::address_v4::loopback(), server.localPort()});

    tcp::socket probeSocket {ioContext};
    probeSocket.connect({asio::ip::address_v4::loopback(), server.localPort()});
    char probeByte = 0;
    beast::error_code probeEc;
    const std::size_t probeBytes = probeSocket.receive(asio::buffer(&probeByte, 1), 0, probeEc);
    const bool rejectedProbe = probeBytes == 0 || static_cast<bool>(probeEc);
    REQUIRE(rejectedProbe);
    REQUIRE(server.isRunning());

    // stop() must complete well short of the old 30s default deadline —
    // and here there is no deadline at all, so a hang is the only failure
    // mode for a regression (an uncancelled idle session holds the loop
    // forever). Run stop() on a helper thread so the test itself fails
    // visibly instead of wedging ctest outright.
    std::atomic<bool> stopReturned {false};
    std::thread stopThread(
      [&server, &stopReturned]() -> void
      {
        server.stop();
        stopReturned.store(true);
      });

    bool returned = false;
    for (std::size_t i = 0; i < 100 && !stopReturned.load(); ++i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    returned = stopReturned.load();

    REQUIRE(returned);
    if (stopThread.joinable())
    {
      stopThread.join();
    }

    REQUIRE_FALSE(server.isRunning());
  }
}

TEST_CASE("HttpServerRuntime concurrent request handling", "[transport][http][runtime][async]")
{
  constexpr std::size_t kConcurrentRequests = 16;
  mcp_http::HttpServerOptions options = makeServerOptions();
  mcp_transport::http::HttpServerRuntime server(options);

  std::atomic<std::size_t> requestCount {0};
  server.setRequestHandler(
    [&requestCount](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      requestCount.fetch_add(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = "ok";
      return response;
    });
  server.start();

  std::vector<std::thread> clients;
  std::atomic<std::size_t> successCount {0};

  for (std::size_t i = 0; i < kConcurrentRequests; ++i)
  {
    clients.emplace_back(
      [port = server.localPort(), &successCount]() -> void
      {
        try
        {
          const auto response = sendRawPost(port, std::chrono::seconds(5));
          if (response.result() == beast_http::status::ok)
          {
            successCount.fetch_add(1);
          }
        }
        catch (...)
        {
          // Best-effort
        }
      });
  }

  for (auto &t : clients)
  {
    if (t.joinable())
    {
      t.join();
    }
  }

  REQUIRE(successCount.load() == kConcurrentRequests);
  REQUIRE(requestCount.load() == kConcurrentRequests);
  server.stop();
}

TEST_CASE("HttpServerRuntime graceful shutdown under concurrent load", "[transport][http][runtime][async]")
{
  constexpr std::size_t kConnectionCount = 20;
  mcp_http::HttpServerOptions options = makeServerOptions();
  mcp_transport::http::HttpServerRuntime server(options);

  server.setRequestHandler(
    [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = "ok";
      return response;
    });
  server.start();

  // Launch concurrent connections on separate threads
  std::atomic<std::size_t> completedCount {0};
  std::vector<std::thread> clients;
  clients.reserve(kConnectionCount);

  for (std::size_t i = 0; i < kConnectionCount; ++i)
  {
    clients.emplace_back(
      [port = server.localPort(), &completedCount]() -> void
      {
        try
        {
          const auto response = sendRawPost(port, std::chrono::seconds(3));
          if (response.result() == beast_http::status::ok)
          {
            completedCount.fetch_add(1);
          }
        }
        catch (...)
        {
          // Best-effort
        }
      });
  }

  // Stop while connections are in-flight
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  REQUIRE_NOTHROW(server.stop());

  // Join client threads with a deadline.
  // After server.stop(), all pending connections are closed, so client
  // reads unblock within the sendRawPost timeout (3s).
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (auto &t : clients)
  {
    if (t.joinable())
    {
      const auto remaining = deadline - std::chrono::steady_clock::now();
      if (remaining > std::chrono::milliseconds(50))
      {
        t.join();
      }
      else
      {
        // Deadline exceeded — accept the join with the remaining threads
        t.join();
      }
    }
  }

  // At least some requests should have completed
  REQUIRE(completedCount.load() > 0);
  REQUIRE_FALSE(server.isRunning());
}

#if MCP_SDK_ENABLE_TLS
TEST_CASE("HttpServerRuntime TLS request handling", "[transport][http][runtime][async][tls]")
{
  constexpr const char *kTlsDir = MCP_TEST_TLS_FIXTURE_DIR;

  mcp_http::HttpServerOptions serverOptions = makeServerOptions();
  mcp_http::ServerTlsConfiguration tlsConfig;
  tlsConfig.certificateChainFile = std::string(kTlsDir) + "/tls-localhost-cert.pem";
  tlsConfig.privateKeyFile = std::string(kTlsDir) + "/tls-localhost-key.pem";
  serverOptions.tls = std::move(tlsConfig);

  mcp_transport::http::HttpServerRuntime server(serverOptions);
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "https://localhost:" + std::to_string(server.localPort()) + "/mcp";
  clientOptions.tls.caCertificateFile = std::string(kTlsDir) + "/tls-ca-cert.pem";
  const mcp_transport::http::HttpClientRuntime client(clientOptions);

  const mcp_http::ServerResponse response = client.execute(
    [&]() -> mcp_http::ServerRequest
    {
      mcp_http::ServerRequest req;
      req.method = mcp_http::ServerRequestMethod::kPost;
      req.path = "/mcp";
      req.body = "{}";
      return req;
    }());

  REQUIRE(response.statusCode == 200);
  REQUIRE(response.body == "ok");
  server.stop();
}
#endif

TEST_CASE("CRD-07: HttpClientRuntime refuses connection before opening socket when addressFilter rejects all resolved addresses", "[transport][http][runtime][CRD-N-312]")
{
  asio::io_context listenerIo;
  tcp::acceptor acceptor(listenerIo, tcp::endpoint(asio::ip::address_v4::loopback(), 0));
  const std::uint16_t port = acceptor.local_endpoint().port();
  const auto acceptedConnections = std::make_shared<std::atomic<int>>(0);
  auto socket = std::make_shared<tcp::socket>(listenerIo);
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
  std::thread acceptThread([&listenerIo]() -> void { listenerIo.run(); });

  const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "http://rebind.example:" + std::to_string(port) + "/mcp";
  clientOptions.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
  {
    resolverCalls->fetch_add(1);
    return {"127.0.0.1"};
  };
  clientOptions.addressFilter = [](std::string_view address) -> bool { return mcp::detail::isAllowedOutboundAddressText(address, "rebind.example", false, false); };
  const mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kGet;
  request.path = "/mcp";

  bool blockedThrown = false;
  try
  {
    static_cast<void>(client.execute(request));
  }
  catch (const mcp_http::HttpClientAddressBlockedError &error)
  {
    blockedThrown = (error.blockedAddress() == "127.0.0.1");
  }

  boost::system::error_code ignored;
  acceptor.close(ignored);
  listenerIo.stop();
  acceptThread.join();

  REQUIRE(blockedThrown);
  REQUIRE(resolverCalls->load() == 1);
  REQUIRE(acceptedConnections->load() == 0);
}

#if MCP_SDK_ENABLE_TLS
TEST_CASE("CRD-07: HttpClientRuntime connects via dnsResolver filtered by addressFilter preserving Host and TLS SNI", "[transport][http][runtime][tls][CRD-P-311]")
{
  constexpr const char *kTlsDir = MCP_TEST_TLS_FIXTURE_DIR;

  mcp_http::HttpServerOptions serverOptions = makeServerOptions();
  mcp_http::ServerTlsConfiguration tlsConfig;
  tlsConfig.certificateChainFile = std::string(kTlsDir) + "/tls-localhost-cert.pem";
  tlsConfig.privateKeyFile = std::string(kTlsDir) + "/tls-localhost-key.pem";
  serverOptions.tls = std::move(tlsConfig);

  const auto observedHost = std::make_shared<std::string>();
  const auto hostMutex = std::make_shared<std::mutex>();
  mcp_transport::http::HttpServerRuntime server(serverOptions);
  server.setRequestHandler(
    [observedHost, hostMutex](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      {
        const std::scoped_lock lock(*hostMutex);
        if (const auto host = mcp_http::getHeader(request.headers, "Host"); host.has_value())
        {
          *observedHost = *host;
        }
      }
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = "filtered-ok";
      return response;
    });
  server.start();

  const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
  const auto filterSeen = std::make_shared<std::vector<std::string>>();
  mcp_transport::http::HttpClientOptions clientOptions;
  clientOptions.endpointUrl = "https://localhost:" + std::to_string(server.localPort()) + "/mcp";
  clientOptions.tls.caCertificateFile = std::string(kTlsDir) + "/tls-ca-cert.pem";
  clientOptions.tls.verifyPeer = true;
  clientOptions.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
  {
    resolverCalls->fetch_add(1);
    return {"10.0.0.1", "127.0.0.1"};
  };
  clientOptions.addressFilter = [filterSeen](std::string_view address) -> bool
  {
    filterSeen->emplace_back(address);
    return address == "127.0.0.1";
  };
  const mcp_transport::http::HttpClientRuntime client(std::move(clientOptions));

  mcp_http::ServerRequest req;
  req.method = mcp_http::ServerRequestMethod::kPost;
  req.path = "/mcp";
  req.body = "{}";
  const mcp_http::ServerResponse response = client.execute(req);

  server.stop();

  REQUIRE(response.statusCode == 200);
  REQUIRE(response.body == "filtered-ok");
  REQUIRE(resolverCalls->load() == 1);
  REQUIRE(*filterSeen == std::vector<std::string> {"10.0.0.1", "127.0.0.1"});
  const std::scoped_lock lock(*hostMutex);
  REQUIRE(*observedHost == "localhost:" + std::to_string(server.localPort()));
}
#endif

TEST_CASE("HttpServerRuntime accepts request bodies above 1 MiB when limits.maxMessageSizeBytes permits them", "[transport][http][runtime][F1-P-430]")
{
  constexpr std::size_t kConfiguredLimit = 2U * 1024U * 1024U;
  constexpr std::size_t kBodySize = 1536U * 1024U;
  std::string largeBody(kBodySize, 'A');
  largeBody.front() = '{';
  largeBody.back() = '}';

  SECTION("plain HTTP")
  {
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.limits.maxMessageSizeBytes = kConfiguredLimit;
    options.connectionIoTimeout = std::chrono::seconds {10};
    mcp_transport::http::HttpServerRuntime server(options);

    const auto receivedSize = std::make_shared<std::atomic<std::size_t>>(0U);
    const auto edgesMatched = std::make_shared<std::atomic<bool>>(false);
    server.setRequestHandler(
      [receivedSize, edgesMatched](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        receivedSize->store(request.body.size());
        edgesMatched->store(!request.body.empty() && request.body.front() == '{' && request.body.back() == '}');
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
    clientOptions.requestTimeout = std::chrono::seconds {10};
    const mcp_http::HttpClientRuntime client(clientOptions);

    mcp_http::ServerRequest req;
    req.method = mcp_http::ServerRequestMethod::kPost;
    req.path = "/mcp";
    req.body = largeBody;
    const mcp_http::ServerResponse response = client.execute(req);
    server.stop();

    REQUIRE(response.statusCode == 200);
    REQUIRE(receivedSize->load() == kBodySize);
    REQUIRE(edgesMatched->load());
  }

#if MCP_SDK_ENABLE_TLS
  SECTION("TLS")
  {
    constexpr const char *kTlsDir = MCP_TEST_TLS_FIXTURE_DIR;
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.limits.maxMessageSizeBytes = kConfiguredLimit;
    options.connectionIoTimeout = std::chrono::seconds {10};
    mcp_http::ServerTlsConfiguration tlsConfig;
    tlsConfig.certificateChainFile = std::string(kTlsDir) + "/tls-localhost-cert.pem";
    tlsConfig.privateKeyFile = std::string(kTlsDir) + "/tls-localhost-key.pem";
    options.tls = std::move(tlsConfig);

    mcp_transport::http::HttpServerRuntime server(options);
    const auto receivedSize = std::make_shared<std::atomic<std::size_t>>(0U);
    server.setRequestHandler(
      [receivedSize](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        receivedSize->store(request.body.size());
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    mcp_http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "https://localhost:" + std::to_string(server.localPort()) + "/mcp";
    clientOptions.tls.caCertificateFile = std::string(kTlsDir) + "/tls-ca-cert.pem";
    clientOptions.requestTimeout = std::chrono::seconds {10};
    const mcp_http::HttpClientRuntime client(clientOptions);

    mcp_http::ServerRequest req;
    req.method = mcp_http::ServerRequestMethod::kPost;
    req.path = "/mcp";
    req.body = largeBody;
    const mcp_http::ServerResponse response = client.execute(req);
    server.stop();

    REQUIRE(response.statusCode == 200);
    REQUIRE(receivedSize->load() == kBodySize);
  }
#endif
}

TEST_CASE("HttpServerRuntime refuses request bodies exceeding limits.maxMessageSizeBytes with 413 without invoking handler", "[transport][http][runtime][F1-N-431]")
{
  constexpr std::size_t kSmallLimit = 1024U;
  constexpr std::size_t kOversizedBody = 2048U;

  SECTION("Content-Length body above configured limit and below 1 MiB")
  {
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.limits.maxMessageSizeBytes = kSmallLimit;
    options.connectionIoTimeout = std::chrono::seconds {5};
    mcp_transport::http::HttpServerRuntime server(options);

    const auto handlerCalls = std::make_shared<std::atomic<std::size_t>>(0U);
    server.setRequestHandler(
      [handlerCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        handlerCalls->fetch_add(1U);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(std::chrono::seconds {5});
    stream.connect({asio::ip::address_v4::loopback(), server.localPort()});

    beast_http::request<beast_http::string_body> req {beast_http::verb::post, "/mcp", 11};
    req.set(beast_http::field::host, "127.0.0.1");
    req.set(beast_http::field::content_type, "application/json");
    req.body() = std::string(kOversizedBody, 'x');
    req.prepare_payload();
    beast_http::write(stream, req);

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> resp;
    beast_http::read(stream, buffer, resp);
    beast::error_code closeEc;
    stream.socket().shutdown(tcp::socket::shutdown_both, closeEc);

    REQUIRE(resp.result() == beast_http::status::payload_too_large);
    REQUIRE_FALSE(resp.keep_alive());
    REQUIRE(handlerCalls->load() == 0U);

    // Subsequent valid request on a fresh connection still succeeds.
    const beast_http::response<beast_http::string_body> okResp = sendRawPost(server.localPort(), std::chrono::seconds {5});
    server.stop();
    REQUIRE(okResp.result() == beast_http::status::ok);
    REQUIRE(handlerCalls->load() == 1U);
  }

  SECTION("chunked body above configured limit")
  {
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.limits.maxMessageSizeBytes = kSmallLimit;
    options.connectionIoTimeout = std::chrono::seconds {5};
    mcp_transport::http::HttpServerRuntime server(options);

    const auto handlerCalls = std::make_shared<std::atomic<std::size_t>>(0U);
    server.setRequestHandler(
      [handlerCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        handlerCalls->fetch_add(1U);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    asio::io_context ioContext {1};
    beast::tcp_stream stream {ioContext};
    stream.expires_after(std::chrono::seconds {5});
    stream.connect({asio::ip::address_v4::loopback(), server.localPort()});

    const std::string chunk(600U, 'c');
    const std::string rawChunked = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "258\r\n" + chunk + "\r\n"
      "258\r\n" + chunk + "\r\n"
      "0\r\n\r\n";
    asio::write(stream, asio::buffer(rawChunked));

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> resp;
    beast_http::read(stream, buffer, resp);
    beast::error_code closeEc;
    stream.socket().shutdown(tcp::socket::shutdown_both, closeEc);
    server.stop();

    REQUIRE(resp.result() == beast_http::status::payload_too_large);
    REQUIRE_FALSE(resp.keep_alive());
    REQUIRE(handlerCalls->load() == 0U);
  }

#if MCP_SDK_ENABLE_TLS
  SECTION("TLS body above configured limit")
  {
    constexpr const char *kTlsDir = MCP_TEST_TLS_FIXTURE_DIR;
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.limits.maxMessageSizeBytes = kSmallLimit;
    options.connectionIoTimeout = std::chrono::seconds {5};
    mcp_http::ServerTlsConfiguration tlsConfig;
    tlsConfig.certificateChainFile = std::string(kTlsDir) + "/tls-localhost-cert.pem";
    tlsConfig.privateKeyFile = std::string(kTlsDir) + "/tls-localhost-key.pem";
    options.tls = std::move(tlsConfig);

    mcp_transport::http::HttpServerRuntime server(options);
    const auto handlerCalls = std::make_shared<std::atomic<std::size_t>>(0U);
    server.setRequestHandler(
      [handlerCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        handlerCalls->fetch_add(1U);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    mcp_http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "https://localhost:" + std::to_string(server.localPort()) + "/mcp";
    clientOptions.tls.caCertificateFile = std::string(kTlsDir) + "/tls-ca-cert.pem";
    clientOptions.requestTimeout = std::chrono::seconds {5};
    const mcp_http::HttpClientRuntime client(clientOptions);

    mcp_http::ServerRequest req;
    req.method = mcp_http::ServerRequestMethod::kPost;
    req.path = "/mcp";
    req.body = std::string(kOversizedBody, 'x');
    const mcp_http::ServerResponse response = client.execute(req);
    server.stop();

    REQUIRE(response.statusCode == 413);
    REQUIRE(handlerCalls->load() == 0U);
  }
#endif

  SECTION("body above default 1 MiB limit returns 413 cleanly")
  {
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.connectionIoTimeout = std::chrono::seconds {5};
    mcp_transport::http::HttpServerRuntime server(options);

    const auto handlerCalls = std::make_shared<std::atomic<std::size_t>>(0U);
    server.setRequestHandler(
      [handlerCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        handlerCalls->fetch_add(1U);
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
    clientOptions.requestTimeout = std::chrono::seconds {5};
    const mcp_http::HttpClientRuntime client(clientOptions);

    mcp_http::ServerRequest req;
    req.method = mcp_http::ServerRequestMethod::kPost;
    req.path = "/mcp";
    req.body = std::string(mcp::security::kDefaultMaxMessageSizeBytes + 4096U, 'z');
    const mcp_http::ServerResponse response = client.execute(req);
    server.stop();

    REQUIRE(response.statusCode == 413);
    REQUIRE(handlerCalls->load() == 0U);
  }
}

TEST_CASE("HttpServerRuntime refuses oversized request headers with 431 without invoking handler", "[transport][http][runtime][F1-N-432]")
{
  mcp_http::HttpServerOptions options = makeServerOptions();
  // Raising the body limit must not uncap header parsing.
  options.limits.maxMessageSizeBytes = 2U * 1024U * 1024U;
  options.connectionIoTimeout = std::chrono::seconds {5};
  mcp_transport::http::HttpServerRuntime server(options);

  const auto handlerCalls = std::make_shared<std::atomic<std::size_t>>(0U);
  server.setRequestHandler(
    [handlerCalls](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      handlerCalls->fetch_add(1U);
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = "ok";
      return response;
    });
  server.start();

  asio::io_context ioContext {1};
  beast::tcp_stream stream {ioContext};
  stream.expires_after(std::chrono::seconds {5});
  stream.connect({asio::ip::address_v4::loopback(), server.localPort()});

  const std::string rawOversizedHeaders = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Padding: " + std::string(70U * 1024U, 'h') + "\r\nContent-Length: 2\r\n\r\n{}";
  beast::error_code writeEc;
  asio::write(stream, asio::buffer(rawOversizedHeaders), writeEc);

  beast::flat_buffer buffer;
  beast_http::response<beast_http::string_body> resp;
  beast_http::read(stream, buffer, resp);
  beast::error_code closeEc;
  stream.socket().shutdown(tcp::socket::shutdown_both, closeEc);
  server.stop();

  REQUIRE(resp.result() == beast_http::status::request_header_fields_too_large);
  REQUIRE_FALSE(resp.keep_alive());
  REQUIRE(handlerCalls->load() == 0U);
}
namespace
{

/// Raw TCP server that accepts loopback connections, records receipt of bytes
/// (or immediate TCP accept for TLS handshake stall), and never responds.
class R2SilentServer
{
public:
  explicit R2SilentServer(bool signalOnAccept)
    : signalOnAccept_(signalOnAccept)
    , acceptor_(io_, tcp::endpoint(asio::ip::address_v4::loopback(), 0))
    , port_(acceptor_.local_endpoint().port())
  {
    work_.emplace(io_.get_executor());
    startAccept();
    worker_ = std::thread([this]() -> void { io_.run(); });
  }

  ~R2SilentServer() { stop(); }

  R2SilentServer(const R2SilentServer &) = delete;
  R2SilentServer(R2SilentServer &&) = delete;
  auto operator=(const R2SilentServer &) -> R2SilentServer & = delete;
  auto operator=(R2SilentServer &&) -> R2SilentServer & = delete;

  [[nodiscard]] auto httpEndpointUrl() const -> std::string { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }
  [[nodiscard]] auto httpsEndpointUrl() const -> std::string { return "https://127.0.0.1:" + std::to_string(port_) + "/mcp"; }

  [[nodiscard]] auto waitReady(std::chrono::milliseconds limit = std::chrono::seconds {5}) -> bool
  {
    const std::optional<std::string> token = readyChannel_.read(limit);
    return token.has_value() && !token->empty();
  }

  auto closeAccepted() -> void
  {
    asio::post(io_,
               [this]() -> void
               {
                 for (const std::shared_ptr<tcp::socket> &sock : sockets_)
                 {
                   boost::system::error_code ignored;
                   sock->close(ignored);
                 }
                 sockets_.clear();
               });
  }

  auto stop() -> void
  {
    if (stopped_.exchange(true))
    {
      return;
    }
    readyChannel_.close();
    asio::post(io_,
               [this]() -> void
               {
                 boost::system::error_code ignored;
                 acceptor_.close(ignored);
                 for (const std::shared_ptr<tcp::socket> &sock : sockets_)
                 {
                   sock->close(ignored);
                 }
                 sockets_.clear();
                 work_.reset();
               });
    if (worker_.joinable())
    {
      worker_.join();
    }
  }

private:
  auto startAccept() -> void
  {
    auto sock = std::make_shared<tcp::socket>(io_);
    acceptor_.async_accept(*sock,
                           [this, sock](const boost::system::error_code &error) -> void
                           {
                             if (error)
                             {
                               return;
                             }
                             sockets_.push_back(sock);
                             if (signalOnAccept_)
                             {
                               static_cast<void>(readyChannel_.write("1"));
                             }
                             else
                             {
                               auto buf = std::make_shared<std::string>(1024U, '\0');
                               sock->async_read_some(asio::buffer(buf->data(), buf->size()),
                                                     [this, sock, buf](const boost::system::error_code &readError, std::size_t bytes) -> void
                                                     {
                                                       if (!readError && bytes > 0U)
                                                       {
                                                         static_cast<void>(readyChannel_.write("1"));
                                                       }
                                                     });
                             }
                             startAccept();
                           });
  }

  bool signalOnAccept_ = false;
  asio::io_context io_ {1};
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work_;
  tcp::acceptor acceptor_;
  std::uint16_t port_ = 0;
  std::vector<std::shared_ptr<tcp::socket>> sockets_;
  mcp_http::SseStreamChannel readyChannel_;
  std::atomic<bool> stopped_ {false};
  std::thread worker_;
};

class R2ThreadGuard
{
public:
  R2ThreadGuard(std::thread &thread, std::function<void()> abortAction)
    : thread_(thread)
    , abortAction_(std::move(abortAction))
  {
  }

  ~R2ThreadGuard()
  {
    if (abortAction_)
    {
      try
      {
        abortAction_();
      }
      catch (...)
      {
      }
    }
    if (thread_.joinable())
    {
      thread_.join();
    }
  }

  R2ThreadGuard(const R2ThreadGuard &) = delete;
  R2ThreadGuard(R2ThreadGuard &&) = delete;
  auto operator=(const R2ThreadGuard &) -> R2ThreadGuard & = delete;
  auto operator=(R2ThreadGuard &&) -> R2ThreadGuard & = delete;

private:
  std::thread &thread_;
  std::function<void()> abortAction_;
};

}  // namespace

TEST_CASE("HttpClientRuntime aborts in-flight exchanges before response headers arrive", "[transport][http][runtime][F1-P-640]")
{
  constexpr std::chrono::seconds kWaitBound {5};

  SECTION("cancelInFlight aborts a plain HTTP exchange stalled waiting for headers")
  {
    R2SilentServer silent(/*signalOnAccept=*/false);
    mcp_http::HttpClientOptions options = makeClientOptions(silent.httpEndpointUrl());
    options.requestTimeout = std::chrono::seconds {30};
    const mcp_http::HttpClientRuntime runtime(std::move(options));

    const auto doneChannel = std::make_shared<mcp_http::SseStreamChannel>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread caller(
      [&runtime, doneChannel, capturedError]() -> void
      {
        mcp_http::ServerRequest request;
        request.method = mcp_http::ServerRequestMethod::kPost;
        request.path = "/mcp";
        request.body = "{}";
        request.streamResponse = true;
        try
        {
          static_cast<void>(runtime.execute(request));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        static_cast<void>(doneChannel->write("1"));
      });
    const R2ThreadGuard guard(caller,
                              [&runtime, &silent]() -> void
                              {
                                runtime.cancelInFlight();
                                silent.closeAccepted();
                              });

    REQUIRE(silent.waitReady(kWaitBound));
    runtime.cancelInFlight();
    const std::optional<std::string> doneToken = doneChannel->read(kWaitBound);
    REQUIRE(doneToken.has_value());
    REQUIRE_FALSE(doneToken->empty());
    caller.join();
    REQUIRE(*capturedError != nullptr);
  }

  SECTION("RequestCancellation aborts only the cancelled exchange while another on the same runtime completes")
  {
    mcp_http::HttpServerRuntime server(makeServerOptions());
    const auto firstEntered = std::make_shared<mcp_http::SseStreamChannel>();
    const auto releaseFirst = std::make_shared<mcp_http::SseStreamChannel>();
    server.setRequestHandler(
      [firstEntered, releaseFirst](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        if (request.path == "/stall")
        {
          static_cast<void>(firstEntered->write("1"));
          static_cast<void>(releaseFirst->read(std::chrono::seconds {5}));
        }
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        response.body = "ok";
        return response;
      });
    server.start();

    mcp_http::HttpClientOptions options = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
    options.requestTimeout = std::chrono::seconds {30};
    const mcp_http::HttpClientRuntime runtime(std::move(options));

    const auto cancelFirst = std::make_shared<mcp_http::RequestCancellation>();
    const auto doneFirst = std::make_shared<mcp_http::SseStreamChannel>();
    const auto errFirst = std::make_shared<std::exception_ptr>();
    std::thread firstThread(
      [&runtime, cancelFirst, doneFirst, errFirst]() -> void
      {
        mcp_http::ServerRequest request;
        request.method = mcp_http::ServerRequestMethod::kPost;
        request.path = "/stall";
        request.body = "{}";
        request.streamResponse = true;
        request.cancellation = cancelFirst;
        try
        {
          static_cast<void>(runtime.execute(request));
        }
        catch (...)
        {
          *errFirst = std::current_exception();
        }
        static_cast<void>(doneFirst->write("1"));
      });
    const R2ThreadGuard guard(firstThread,
                              [cancelFirst, releaseFirst, &server]() -> void
                              {
                                cancelFirst->cancel();
                                static_cast<void>(releaseFirst->write("1"));
                                server.stop();
                              });

    const std::optional<std::string> entered = firstEntered->read(kWaitBound);
    REQUIRE(entered.has_value());
    REQUIRE_FALSE(entered->empty());

    cancelFirst->cancel();
    const std::optional<std::string> firstDone = doneFirst->read(kWaitBound);
    REQUIRE(firstDone.has_value());
    REQUIRE_FALSE(firstDone->empty());
    firstThread.join();
    REQUIRE(*errFirst != nullptr);

    // A subsequent exchange on the same runtime still succeeds.
    mcp_http::ServerRequest okRequest;
    okRequest.method = mcp_http::ServerRequestMethod::kPost;
    okRequest.path = "/mcp";
    okRequest.body = "{}";
    const mcp_http::ServerResponse okResponse = runtime.execute(okRequest);
    REQUIRE(okResponse.statusCode == 200);
    REQUIRE(okResponse.body == "ok");

    static_cast<void>(releaseFirst->write("1"));
    server.stop();
  }

#if MCP_SDK_ENABLE_TLS
  SECTION("RequestCancellation aborts a stalled TLS handshake before ServerHello")
  {
    R2SilentServer silentTls(/*signalOnAccept=*/true);
    mcp_http::HttpClientOptions options = makeClientOptions(silentTls.httpsEndpointUrl());
    options.tls.verifyPeer = false;
    options.connectTimeout = std::chrono::seconds {30};
    options.requestTimeout = std::chrono::seconds {30};
    const mcp_http::HttpClientRuntime runtime(std::move(options));

    const auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
    const auto doneChannel = std::make_shared<mcp_http::SseStreamChannel>();
    const auto capturedError = std::make_shared<std::exception_ptr>();
    std::thread caller(
      [&runtime, cancellation, doneChannel, capturedError]() -> void
      {
        mcp_http::ServerRequest request;
        request.method = mcp_http::ServerRequestMethod::kPost;
        request.path = "/mcp";
        request.body = "{}";
        request.streamResponse = true;
        request.cancellation = cancellation;
        try
        {
          static_cast<void>(runtime.execute(request));
        }
        catch (...)
        {
          *capturedError = std::current_exception();
        }
        static_cast<void>(doneChannel->write("1"));
      });
    const R2ThreadGuard guard(caller,
                              [cancellation, &silentTls]() -> void
                              {
                                cancellation->cancel();
                                silentTls.closeAccepted();
                              });

    REQUIRE(silentTls.waitReady(kWaitBound));
    cancellation->cancel();
    const std::optional<std::string> doneToken = doneChannel->read(kWaitBound);
    REQUIRE(doneToken.has_value());
    REQUIRE_FALSE(doneToken->empty());
    caller.join();
    REQUIRE(*capturedError != nullptr);
  }
#endif
}
TEST_CASE("HttpClientRuntime completes non-streaming and non-SSE exchanges safely under concurrent cancellation", "[transport][http][runtime][F1-P-870]")
{
  mcp_http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(
    [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
      response.body = "{}";
      return response;
    });
  server.start();

  mcp_http::HttpClientOptions options = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
  options.requestTimeout = std::chrono::seconds {10};
  const mcp_http::HttpClientRuntime runtime(std::move(options));

  struct CancelDriverState
  {
    std::mutex mutex;
    std::shared_ptr<mcp_http::RequestCancellation> current;
    std::atomic<bool> stop {false};
    std::atomic<std::size_t> cancelCalls {0};
  };

  const auto driverState = std::make_shared<CancelDriverState>();
  std::thread canceller(
    [&runtime, driverState]() -> void
    {
      while (!driverState->stop.load(std::memory_order_acquire))
      {
        std::shared_ptr<mcp_http::RequestCancellation> target;
        {
          const std::scoped_lock lock(driverState->mutex);
          target = driverState->current;
        }
        if (target)
        {
          target->cancel();
        }
        runtime.cancelInFlight();
        driverState->cancelCalls.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
      }
    });
  const R2ThreadGuard guard(canceller,
                            [driverState, &server]() -> void
                            {
                              driverState->stop.store(true, std::memory_order_release);
                              server.stop();
                            });

  constexpr std::size_t kIterations = 40U;
  std::size_t completed = 0U;
  std::size_t aborted = 0U;
  for (std::size_t i = 0U; i < kIterations; ++i)
  {
    auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
    {
      const std::scoped_lock lock(driverState->mutex);
      driverState->current = cancellation;
    }

    mcp_http::ServerRequest request;
    request.method = mcp_http::ServerRequestMethod::kPost;
    request.path = "/mcp";
    request.body = "{}";
    // Alternate non-streaming (!streamResponse) and streaming non-SSE (application/json).
    request.streamResponse = (i % 2U) == 1U;
    request.cancellation = cancellation;

    try
    {
      const mcp_http::ServerResponse response = runtime.execute(request);
      REQUIRE(response.statusCode == 200);
      REQUIRE(response.body == "{}");
      ++completed;
    }
    catch (const std::exception &)
    {
      ++aborted;
    }

    {
      const std::scoped_lock lock(driverState->mutex);
      driverState->current.reset();
    }
  }

  driverState->stop.store(true, std::memory_order_release);
  canceller.join();

  REQUIRE(completed + aborted == kIterations);
  REQUIRE(driverState->cancelCalls.load(std::memory_order_relaxed) > 0U);

  // Subsequent uncancelled exchanges on both paths succeed cleanly.
  for (const bool streamMode : {false, true})
  {
    mcp_http::ServerRequest okRequest;
    okRequest.method = mcp_http::ServerRequestMethod::kPost;
    okRequest.path = "/mcp";
    okRequest.body = "{}";
    okRequest.streamResponse = streamMode;
    const mcp_http::ServerResponse okResponse = runtime.execute(okRequest);
    REQUIRE(okResponse.statusCode == 200);
    REQUIRE(okResponse.body == "{}");
  }

  server.stop();
}

TEST_CASE("RequestCancellation handles reentrant clearHook, destroys hook before releasing clearHook, and runs hook once", "[transport][http][runtime][F1-P-871]")
{
  constexpr std::chrono::seconds kWaitBound {5};

  SECTION("reentrant clearHook from inside cancel hook does not deadlock")
  {
    auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
    mcp_http::RequestCancellation *const rawCancellation = cancellation.get();
    std::atomic<std::size_t> calls {0};
    cancellation->setHook(
      [rawCancellation, &calls]() -> void
      {
        calls.fetch_add(1, std::memory_order_relaxed);
        rawCancellation->clearHook();
      });

    cancellation->cancel();
    REQUIRE(calls.load(std::memory_order_relaxed) == 1U);
    REQUIRE(cancellation->isCancelled());
  }

  SECTION("cancel consumes stored hook so a second cancel does not re-run it and releases captures immediately")
  {
    auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
    auto token = std::make_shared<int>(42);
    const std::weak_ptr<int> weakToken = token;
    std::atomic<std::size_t> calls {0};

    cancellation->setHook(
      [token = std::move(token), &calls]() -> void
      {
        static_cast<void>(token);
        calls.fetch_add(1, std::memory_order_relaxed);
      });
    REQUIRE_FALSE(weakToken.expired());

    cancellation->cancel();
    REQUIRE(calls.load(std::memory_order_relaxed) == 1U);
    REQUIRE(weakToken.expired());

    cancellation->cancel();
    REQUIRE(calls.load(std::memory_order_relaxed) == 1U);
  }

  SECTION("clearHook on another thread does not return until cancel hook and its captures are destroyed")
  {
    struct TrackedCopy
    {
      std::shared_ptr<std::atomic<std::size_t>> liveCopies;
      explicit TrackedCopy(std::shared_ptr<std::atomic<std::size_t>> counter)
        : liveCopies(std::move(counter))
      {
        liveCopies->fetch_add(1, std::memory_order_acq_rel);
      }
      TrackedCopy(const TrackedCopy &other)
        : liveCopies(other.liveCopies)
      {
        liveCopies->fetch_add(1, std::memory_order_acq_rel);
      }
      TrackedCopy(TrackedCopy &&other) noexcept
        : liveCopies(std::move(other.liveCopies))
      {
      }
      auto operator=(const TrackedCopy &) -> TrackedCopy & = delete;
      auto operator=(TrackedCopy &&) -> TrackedCopy & = delete;
      ~TrackedCopy()
      {
        if (liveCopies)
        {
          for (int spin = 0; spin < 256; ++spin)
          {
            std::this_thread::yield();
          }
          liveCopies->fetch_sub(1, std::memory_order_acq_rel);
        }
      }
    };

    for (int iteration = 0; iteration < 30; ++iteration)
    {
      auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
      const auto entered = std::make_shared<mcp_http::SseStreamChannel>();
      const auto proceed = std::make_shared<mcp_http::SseStreamChannel>();
      const auto liveCopies = std::make_shared<std::atomic<std::size_t>>(0);

      {
        TrackedCopy capture(liveCopies);
        cancellation->setHook(
          [entered, proceed, capture = std::move(capture)]() -> void
          {
            static_cast<void>(capture);
            static_cast<void>(entered->write("1"));
            static_cast<void>(proceed->read(std::chrono::seconds {5}));
          });
      }

      std::thread cancellingThread([cancellation]() -> void { cancellation->cancel(); });
      const R2ThreadGuard cancelGuard(cancellingThread, [proceed]() -> void { static_cast<void>(proceed->write("1")); });

      const std::optional<std::string> enteredToken = entered->read(kWaitBound);
      REQUIRE(enteredToken.has_value());
      REQUIRE_FALSE(enteredToken->empty());

      std::thread releaser(
        [proceed]() -> void
        {
          std::this_thread::yield();
          static_cast<void>(proceed->write("1"));
        });
      const R2ThreadGuard releaseGuard(releaser, []() -> void {});

      cancellation->clearHook();
      REQUIRE(liveCopies->load(std::memory_order_acquire) == 0U);

      releaser.join();
      cancellingThread.join();
    }
  }

  SECTION("waitFor wakes immediately when cancel is called from another thread")
  {
    auto cancellation = std::make_shared<mcp_http::RequestCancellation>();
    const auto started = std::make_shared<mcp_http::SseStreamChannel>();
    const auto done = std::make_shared<mcp_http::SseStreamChannel>();
    const auto waitResult = std::make_shared<std::atomic<bool>>(false);

    std::thread waiter(
      [cancellation, started, done, waitResult]() -> void
      {
        static_cast<void>(started->write("1"));
        waitResult->store(cancellation->waitFor(std::chrono::seconds {30}), std::memory_order_release);
        static_cast<void>(done->write("1"));
      });
    const R2ThreadGuard waitGuard(waiter, [cancellation]() -> void { cancellation->cancel(); });

    const std::optional<std::string> startedToken = started->read(kWaitBound);
    REQUIRE(startedToken.has_value());
    cancellation->cancel();

    const std::optional<std::string> doneToken = done->read(kWaitBound);
    REQUIRE(doneToken.has_value());
    waiter.join();
    REQUIRE(waitResult->load(std::memory_order_acquire));
    REQUIRE(cancellation->waitFor(std::chrono::milliseconds {0}));
  }
}

namespace
{

using ExchangeCompletion = mcp::detail::Completion<mcp_http::ServerResponse>;

/// The outcome of one asyncExecute() and the thread that delivered it.
struct AsyncOutcome
{
  std::promise<void> done;
  std::optional<mcp_http::ServerResponse> response;
  std::exception_ptr failure;
  std::thread::id deliveredOn;
};

auto recordInto(const std::shared_ptr<AsyncOutcome> &outcome) -> ExchangeCompletion
{
  return ExchangeCompletion(asio::any_io_executor {},
                            [outcome](ExchangeCompletion::Result result) -> void
                            {
                              outcome->deliveredOn = std::this_thread::get_id();
                              if (auto *response = std::get_if<mcp_http::ServerResponse>(&result); response != nullptr)
                              {
                                outcome->response = std::move(*response);
                              }
                              else
                              {
                                outcome->failure = std::get<ExchangeCompletion::Error>(result).exception;
                              }
                              outcome->done.set_value();
                            });
}

/// A runtime with one thread per executor, and the ids of its I/O and blocking threads.
struct OneThreadRuntime
{
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  std::thread::id ioThread;
  std::thread::id blockingThread;

  OneThreadRuntime()
  {
    mcp::runtime::RuntimeOptions options;
    options.ioThreads = 1;
    options.handlerThreads = 1;
    options.blockingThreads = 1;
    runtime = mcp::runtime::Runtime::create(options);

    std::promise<std::thread::id> io;
    std::promise<std::thread::id> blocking;
    asio::post(runtime->ioExecutor(), [&io]() -> void { io.set_value(std::this_thread::get_id()); });
    asio::post(runtime->blockingExecutor(), [&blocking]() -> void { blocking.set_value(std::this_thread::get_id()); });
    ioThread = io.get_future().get();
    blockingThread = blocking.get_future().get();
  }
};

auto makePost(std::string body) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kPost;
  request.path = "/mcp";
  request.body = std::move(body);
  return request;
}

constexpr std::chrono::seconds kAsyncBound {10};

}  // namespace

TEST_CASE("HttpClientRuntime::asyncExecute runs exchanges side by side on one I/O thread", "[transport][http][runtime][async]")
{
  // The server keeps the first request until the test has seen the answer to the second.
  const auto releaseSlow = std::make_shared<std::promise<void>>();
  const std::shared_future<void> slowReleased = releaseSlow->get_future().share();

  mcp_http::HttpServerOptions serverOptions = makeServerOptions();
  serverOptions.connectionIoTimeout = std::chrono::milliseconds {0};
  mcp_transport::http::HttpServerRuntime server(serverOptions);
  server.setRequestHandler(
    [slowReleased](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
    {
      if (request.body == "slow")
      {
        slowReleased.wait();
      }
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      response.body = request.body;
      return response;
    });
  server.start();

  const OneThreadRuntime threads;
  mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
  clientOptions.runtime = threads.runtime;
  const mcp_http::HttpClientRuntime client(std::move(clientOptions));

  const auto slow = std::make_shared<AsyncOutcome>();
  const auto fast = std::make_shared<AsyncOutcome>();
  std::future<void> slowDone = slow->done.get_future();
  std::future<void> fastDone = fast->done.get_future();

  client.asyncExecute(makePost("slow"), recordInto(slow));
  client.asyncExecute(makePost("fast"), recordInto(fast));

  // The second exchange ends while the first one is still open: the first holds no thread.
  const bool fastFirst = fastDone.wait_for(kAsyncBound) == std::future_status::ready;
  const bool slowStillOpen = slowDone.wait_for(std::chrono::milliseconds {50}) == std::future_status::timeout;
  releaseSlow->set_value();
  const bool slowEnded = slowDone.wait_for(kAsyncBound) == std::future_status::ready;
  server.stop();

  REQUIRE(fastFirst);
  REQUIRE(slowEnded);
  CHECK(slowStillOpen);
  REQUIRE(fast->response.has_value());
  REQUIRE(slow->response.has_value());
  CHECK(fast->response->body == "fast");
  CHECK(slow->response->body == "slow");
  CHECK(fast->deliveredOn == threads.ioThread);
  CHECK(slow->deliveredOn == threads.ioThread);
}

TEST_CASE("HttpClientRuntime runs the address policy on the blocking executor, and on the caller's thread for execute()", "[transport][http][runtime][async]")
{
  mcp_transport::http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(makeOkResponseHandler());
  server.start();

  const OneThreadRuntime threads;
  const auto filterThreads = std::make_shared<std::vector<std::thread::id>>();
  const auto filterMutex = std::make_shared<std::mutex>();
  mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
  clientOptions.runtime = threads.runtime;
  clientOptions.addressFilter = [filterThreads, filterMutex](std::string_view) -> bool
  {
    const std::scoped_lock lock(*filterMutex);
    filterThreads->push_back(std::this_thread::get_id());
    return true;
  };
  const mcp_http::HttpClientRuntime client(std::move(clientOptions));

  const auto outcome = std::make_shared<AsyncOutcome>();
  std::future<void> done = outcome->done.get_future();
  client.asyncExecute(makePost("one"), recordInto(outcome));
  const bool asyncEnded = done.wait_for(kAsyncBound) == std::future_status::ready;

  const mcp_http::ServerResponse blockingResponse = client.execute(makePost("two"));
  server.stop();

  REQUIRE(asyncEnded);
  REQUIRE(outcome->response.has_value());
  CHECK(outcome->response->statusCode == 200);
  CHECK(blockingResponse.statusCode == 200);
  const std::scoped_lock lock(*filterMutex);
  REQUIRE(filterThreads->size() == 2);
  CHECK(filterThreads->at(0) == threads.blockingThread);
  CHECK(filterThreads->at(1) == std::this_thread::get_id());
}

TEST_CASE("HttpClientRuntime::asyncExecute ends a cancelled exchange as aborted", "[transport][http][runtime][async]")
{
  const auto entered = std::make_shared<std::promise<void>>();
  const auto release = std::make_shared<std::promise<void>>();
  const std::shared_future<void> released = release->get_future().share();

  mcp_http::HttpServerOptions serverOptions = makeServerOptions();
  serverOptions.connectionIoTimeout = std::chrono::milliseconds {0};
  mcp_transport::http::HttpServerRuntime server(serverOptions);
  server.setRequestHandler(
    [entered, released](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
    {
      entered->set_value();
      released.wait();
      mcp_http::ServerResponse response;
      response.statusCode = 200;
      return response;
    });
  server.start();

  const OneThreadRuntime threads;
  mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server.localPort()) + "/mcp");
  clientOptions.runtime = threads.runtime;
  const mcp_http::HttpClientRuntime client(std::move(clientOptions));

  mcp_http::ServerRequest request = makePost("held");
  request.cancellation = std::make_shared<mcp_http::RequestCancellation>();
  const std::shared_ptr<mcp_http::RequestCancellation> cancellation = request.cancellation;

  const auto outcome = std::make_shared<AsyncOutcome>();
  std::future<void> done = outcome->done.get_future();
  client.asyncExecute(std::move(request), recordInto(outcome));

  const bool serverGotIt = entered->get_future().wait_for(kAsyncBound) == std::future_status::ready;
  cancellation->cancel();
  const bool ended = done.wait_for(kAsyncBound) == std::future_status::ready;
  release->set_value();
  server.stop();

  REQUIRE(serverGotIt);
  REQUIRE(ended);
  CHECK_FALSE(outcome->response.has_value());
  REQUIRE(outcome->failure != nullptr);
  try
  {
    std::rethrow_exception(outcome->failure);
  }
  catch (const beast::system_error &error)
  {
    CHECK(error.code() == asio::error::operation_aborted);
  }
}

TEST_CASE("HttpClientRuntime::execute of a response read whole takes no thread of a runtime", "[transport][http][runtime][async]")
{
  SECTION("it returns on a manual runtime that nobody polls")
  {
    const auto server = std::make_shared<mcp_transport::http::HttpServerRuntime>(makeServerOptions());
    server->setRequestHandler(makeOkResponseHandler());
    server->start();

    const std::shared_ptr<mcp::runtime::Runtime> manual = mcp::runtime::Runtime::manual();
    mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server->localPort()) + "/mcp");
    clientOptions.runtime = manual;
    const auto client = std::make_shared<mcp_http::HttpClientRuntime>(std::move(clientOptions));

    // On its own thread, which owns what it uses: a call that never returns does not hold the case.
    const auto status = std::make_shared<std::promise<std::uint16_t>>();
    std::future<std::uint16_t> answered = status->get_future();
    std::thread caller(
      [client, server, status]() -> void
      {
        try
        {
          status->set_value(client->execute(makePost("one")).statusCode);
        }
        catch (...)
        {
          status->set_exception(std::current_exception());
        }
      });

    const bool returned = answered.wait_for(kAsyncBound) == std::future_status::ready;
    if (returned)
    {
      caller.join();
    }
    else
    {
      caller.detach();
    }
    server->stop();

    REQUIRE(returned);
    CHECK(answered.get() == 200);
    // The runtime had nothing to run for it.
    CHECK(manual->poll() == 0U);
  }

  SECTION("it ends on a thread of a runtime that is being shut down")
  {
    const auto entered = std::make_shared<std::promise<void>>();
    const auto release = std::make_shared<std::promise<void>>();
    const std::shared_future<void> released = release->get_future().share();

    mcp_http::HttpServerOptions serverOptions = makeServerOptions();
    serverOptions.connectionIoTimeout = std::chrono::milliseconds {0};
    const auto server = std::make_shared<mcp_transport::http::HttpServerRuntime>(serverOptions);
    server->setRequestHandler(
      [entered, released](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        entered->set_value();
        released.wait();
        mcp_http::ServerResponse response;
        response.statusCode = 200;
        return response;
      });
    server->start();

    const OneThreadRuntime threads;
    const std::shared_ptr<mcp::runtime::Runtime> runtime = threads.runtime;
    mcp_http::HttpClientOptions clientOptions = makeClientOptions("http://127.0.0.1:" + std::to_string(server->localPort()) + "/mcp");
    clientOptions.runtime = runtime;
    const auto client = std::make_shared<mcp_http::HttpClientRuntime>(std::move(clientOptions));

    // The exchange of a hook of the application, such as a token request: on the blocking executor.
    const auto status = std::make_shared<std::promise<std::uint16_t>>();
    std::future<std::uint16_t> answered = status->get_future();
    asio::post(runtime->blockingExecutor(),
               [client, server, status]() -> void
               {
                 try
                 {
                   status->set_value(client->execute(makePost("held")).statusCode);
                 }
                 catch (...)
                 {
                   status->set_exception(std::current_exception());
                 }
               });
    const bool serverGotIt = entered->get_future().wait_for(kAsyncBound) == std::future_status::ready;

    // shutdown() waits for the thread the exchange is on. The server answers only once the
    // runtime runs nothing any more, so only that thread itself can take the answer.
    const auto shutDown = std::make_shared<std::promise<void>>();
    std::future<void> shutDownDone = shutDown->get_future();
    std::thread stopper(
      [runtime, shutDown]() -> void
      {
        runtime->shutdown();
        shutDown->set_value();
      });
    const auto shutdownBegan = std::chrono::steady_clock::now() + kAsyncBound;
    while (!runtime->isShutdown() && std::chrono::steady_clock::now() < shutdownBegan)
    {
      std::this_thread::yield();
    }
    const bool stillOpen = answered.wait_for(std::chrono::milliseconds {50}) == std::future_status::timeout;
    release->set_value();

    const bool exchangeEnded = answered.wait_for(kAsyncBound) == std::future_status::ready;
    const bool shutdownReturned = shutDownDone.wait_for(kAsyncBound) == std::future_status::ready;
    if (shutdownReturned)
    {
      stopper.join();
    }
    else
    {
      stopper.detach();
    }
    server->stop();

    REQUIRE(serverGotIt);
    CHECK(stillOpen);
    REQUIRE(exchangeEnded);
    CHECK(answered.get() == 200);
    REQUIRE(shutdownReturned);
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)

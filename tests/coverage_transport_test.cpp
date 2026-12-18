// Coverage-targeted suite: transport error/edge paths.
// (a) stdio framing: invalid UTF-8 validator internals, write-failure branches, dispatch diagnostics, subprocess lifecycle.
// (b) HTTP server runtime dispatchRequest error paths driven over loopback with raw beast sockets.
// (c) StreamableHttpServer routing/handler-exception/session-state/bearer-parse error branches.
// (d) Legacy HTTP+SSE client fallback parse branches via an injected request executor.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, misc-const-correctness,
// bugprone-throw-keyword-missing)

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace mcp_json = mcp::jsonrpc;
namespace mcp_http = mcp::transport::http;
namespace mcp_stdio = mcp::transport;
using tcp = asio::ip::tcp;

constexpr std::chrono::milliseconds kSocketTimeout {2000};

// Set by the SECTION driving the runtime's catch(...) dispatch branch so the
// capture-less request-handler lambda can pick its failure flavor.
bool g_throwNonStdException = false;

// ---------------------------------------------------------------------------
// (a) stdio helpers
// ---------------------------------------------------------------------------

/// Stream buffer whose every write fails (overflow reports EOF).
class FailingStreamBuffer final : public std::streambuf
{
protected:
  auto overflow(int_type character) -> int_type override
  {
    static_cast<void>(character);
    return traits_type::eof();
  }

  auto sync() -> int override { return -1; }
};

/// Output stream that throws std::ios_base::failure on the first write,
/// driving the "failed writing ... parse error" catch branches in routeLine.
class FailingOutputStream final : public std::ostream
{
public:
  FailingOutputStream()
    : std::ostream(&buffer_)
  {
    exceptions(std::ios_base::badbit);
  }

private:
  FailingStreamBuffer buffer_;
};

/// Redirects std::cin/cout/cerr at the given streams for the lifetime of the
/// guard (StdioTransport::run writes diagnostics to std::cerr unconditionally).
class StandardStreamRedirect
{
public:
  StandardStreamRedirect(std::istream &input, std::ostream &output, std::ostream &error)
    : oldInBuffer_(std::cin.rdbuf(input.rdbuf()))
    , oldOutBuffer_(std::cout.rdbuf(output.rdbuf()))
    , oldErrBuffer_(std::cerr.rdbuf(error.rdbuf()))
  {
  }

  ~StandardStreamRedirect()
  {
    std::cin.rdbuf(oldInBuffer_);
    std::cout.rdbuf(oldOutBuffer_);
    std::cerr.rdbuf(oldErrBuffer_);
  }

  StandardStreamRedirect(const StandardStreamRedirect &) = delete;
  auto operator=(const StandardStreamRedirect &) -> StandardStreamRedirect & = delete;

private:
  std::streambuf *oldInBuffer_;
  std::streambuf *oldOutBuffer_;
  std::streambuf *oldErrBuffer_;
};

auto makeStdioRouter() -> std::shared_ptr<mcp_json::Router>
{
  auto router = std::make_shared<mcp_json::Router>();
  router->registerRequestHandler("ping",
                                 [](const mcp_json::RequestContext &, const mcp_json::Request &request) -> std::future<mcp_json::Response>
                                 {
                                   mcp_json::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = mcp_json::JsonValue::object();
                                   response.result["pong"] = true;
                                   std::promise<mcp_json::Response> promise;
                                   promise.set_value(mcp_json::Response {response});
                                   return promise.get_future();
                                 });
  router->registerRequestHandler("boom",
                                 [](const mcp_json::RequestContext &, const mcp_json::Request &) -> std::future<mcp_json::Response>
                                 {
                                   std::promise<mcp_json::Response> promise;
                                   promise.set_exception(std::make_exception_ptr(std::runtime_error("handler exploded")));
                                   return promise.get_future();
                                 });
  router->registerNotificationHandler("notify.ok", [](const mcp_json::RequestContext &, const mcp_json::Notification &) -> void {});
  return router;
}

auto splitFrames(const std::string &outbound) -> std::vector<std::string>
{
  std::istringstream stream(outbound);
  std::vector<std::string> frames;
  std::string line;
  while (std::getline(stream, line))
  {
    if (!line.empty())
    {
      frames.push_back(line);
    }
  }

  return frames;
}

// ---------------------------------------------------------------------------
// (b) loopback raw-socket client helpers
// ---------------------------------------------------------------------------

auto makeServerOptions() -> mcp_http::HttpServerOptions
{
  mcp_http::HttpServerOptions options;
  options.endpoint.path = "/mcp";
  options.endpoint.bindAddress = "127.0.0.1";
  options.endpoint.bindLocalhostOnly = true;
  options.endpoint.port = 0;
  options.connectionIoTimeout = std::chrono::milliseconds {2000};
  return options;
}

/// Sends raw bytes over a loopback socket and collects whatever comes back
/// until the peer closes the stream or the deadline expires.
auto sendRawAndReadRaw(std::uint16_t port, const std::string &rawRequest, std::chrono::milliseconds deadline) -> std::string
{
  asio::io_context ioContext {1};
  beast::tcp_stream stream {ioContext};
  stream.expires_after(deadline);
  beast::error_code connectError;
  stream.connect({asio::ip::address_v4::loopback(), port}, connectError);
  if (connectError)
  {
    return {};
  }

  beast::error_code writeError;
  asio::write(stream, asio::buffer(rawRequest), writeError);
  // A write error here usually means the server dropped the connection while
  // we were still talking; the response collection below decides the verdict.

  std::string raw;
  char buffer[4096];
  const auto stop = std::chrono::steady_clock::now() + deadline;
  while (true)
  {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(stop - std::chrono::steady_clock::now());
    if (remaining <= std::chrono::milliseconds::zero())
    {
      break;
    }

    stream.expires_after(std::max(remaining, std::chrono::milliseconds {10}));
    beast::error_code readError;
    const std::size_t read = stream.read_some(asio::buffer(buffer), readError);
    raw.append(buffer, read);
    if (readError)
    {
      break;
    }
  }

  beast::error_code ignored;
  stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
  return raw;
}

struct RawResponse
{
  int statusCode = 0;
  std::string body;
};

auto parseRawResponse(const std::string &raw) -> RawResponse
{
  RawResponse parsed;
  const std::size_t headerEnd = raw.find("\r\n\r\n");
  if (headerEnd == std::string::npos)
  {
    return parsed;
  }

  const std::string headers = raw.substr(0, headerEnd);
  parsed.body = raw.substr(headerEnd + 4);
  const std::size_t firstLineEnd = headers.find("\r\n");
  const std::string statusLine = headers.substr(0, firstLineEnd == std::string::npos ? headers.size() : firstLineEnd);
  const std::size_t codeStart = statusLine.find(' ');
  if (codeStart != std::string::npos)
  {
    parsed.statusCode = std::atoi(statusLine.c_str() + codeStart + 1);
  }

  return parsed;
}

auto okHandler() -> mcp_http::HttpRequestHandler
{
  return [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    response.body = "ok";
    return response;
  };
}

// ---------------------------------------------------------------------------
// (c) StreamableHttpServer helpers
// ---------------------------------------------------------------------------

auto headeredRequest(mcp_http::ServerRequestMethod method,
                     std::string path,
                     std::optional<std::string_view> body = std::nullopt,
                     std::optional<std::string_view> sessionId = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request;
  request.method = method;
  request.path = std::move(path);
  if (body.has_value())
  {
    request.body = std::string(*body);
    mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
  }

  if (sessionId.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, std::string(*sessionId));
  }

  return request;
}

auto echoHandler() -> mcp_http::StreamableRequestHandler
{
  return [](const mcp_json::RequestContext &, const mcp_json::Request &request) -> mcp_http::StreamableRequestResult
  {
    mcp_http::StreamableRequestResult result;
    mcp_json::SuccessResponse response;
    response.id = request.id;
    response.result = mcp_json::JsonValue::object();
    response.result["echo"] = request.method;
    result.response = response;
    return result;
  };
}

auto requestBody(std::int64_t id, std::string method) -> std::string
{
  mcp_json::Request request;
  request.id = id;
  request.method = std::move(method);
  return mcp_json::serializeMessage(mcp_json::Message {request});
}

auto notificationBody(std::string method) -> std::string
{
  mcp_json::Notification notification;
  notification.method = std::move(method);
  return mcp_json::serializeMessage(mcp_json::Message {notification});
}

auto clientResponseMessage(std::int64_t id) -> std::string
{
  mcp_json::SuccessResponse response;
  response.id = id;
  response.result = mcp_json::JsonValue::object();
  response.result["ok"] = true;
  return mcp_json::serializeMessage(mcp_json::Message {response});
}

auto successResponseBody(std::int64_t id) -> std::string
{
  return clientResponseMessage(id);
}

/// Schema-shaped legacy initialize request body.
auto initializeBody(std::int64_t id) -> std::string
{
  mcp_json::Request request;
  request.id = id;
  request.method = "initialize";
  mcp_json::JsonValue params = mcp_json::JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = mcp_json::JsonValue::object();
  mcp_json::JsonValue clientInfo = mcp_json::JsonValue::object();
  clientInfo["name"] = "coverage-client";
  clientInfo["version"] = "1.0.0";
  params["clientInfo"] = std::move(clientInfo);
  request.params = std::move(params);
  return mcp_json::serializeMessage(mcp_json::Message {request});
}

/// Modern (2026-07-28) request body carrying the reserved _meta fields.
auto modernBody(std::int64_t id, std::string method = "tools/list", std::string_view protocolVersion = mcp::sdk::kProtocolVersion20260728) -> std::string
{
  mcp_json::Request request;
  request.id = id;
  request.method = std::move(method);
  mcp_json::JsonValue params = mcp_json::JsonValue::object();
  if (request.method == "initialize")
  {
    // initialize keeps its legacy schema params alongside the modern _meta.
    params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
    params["capabilities"] = mcp_json::JsonValue::object();
    mcp_json::JsonValue clientInfo = mcp_json::JsonValue::object();
    clientInfo["name"] = "coverage-client";
    clientInfo["version"] = "1.0.0";
    params["clientInfo"] = std::move(clientInfo);
  }

  mcp_json::JsonValue meta = mcp_json::JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(protocolVersion);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = mcp_json::JsonValue::object();
  params["_meta"] = std::move(meta);
  request.params = std::move(params);
  return mcp_json::serializeMessage(mcp_json::Message {request});
}

auto modernRequest(std::string body,
                   std::optional<std::string_view> protocolVersion = std::string_view(mcp::sdk::kProtocolVersion20260728),
                   std::optional<std::string_view> mcpMethod = std::nullopt) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body);
  if (protocolVersion.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(*protocolVersion));
  }

  if (mcpMethod.has_value())
  {
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(*mcpMethod));
  }

  return request;
}

auto makeBigNotification(std::size_t payloadBytes) -> mcp_json::Message
{
  mcp_json::Notification notification;
  notification.method = "notifications/progress";
  notification.params = mcp_json::JsonValue::object();
  (*notification.params)["taskId"] = std::string(payloadBytes, 'x');
  return mcp_json::Message {notification};
}

/// Minimal OAuth verifier fake mirroring TestTokenVerifier in
/// tests/transport_http_server_test.cpp.
class CoverageTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  enum class Behaviour
  {
    kReturnInvalid,
    kThrow,
  };

  explicit CoverageTokenVerifier(Behaviour behaviour = Behaviour::kReturnInvalid)
    : behaviour_(behaviour)
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    if (behaviour_ == Behaviour::kThrow)
    {
      throw std::runtime_error("verifier unavailable");
    }

    // Default result: invalid token, unbound audience, no scopes.
    return {};
  }

private:
  Behaviour behaviour_;
};

auto makeAuthorizationServer(std::shared_ptr<CoverageTokenVerifier> verifier) -> std::unique_ptr<mcp_http::StreamableHttpServer>
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::move(verifier);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read", "mcp:write"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorization;
  return std::make_unique<mcp_http::StreamableHttpServer>(std::move(options));
}

auto postWithAuthorization(std::string_view body, std::string_view authorizationValue) -> mcp_http::ServerRequest
{
  mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", body);
  mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, std::string(authorizationValue));
  return request;
}

// ---------------------------------------------------------------------------
// (d) legacy client fixtures
// ---------------------------------------------------------------------------

auto legacySseEvent(std::string_view eventName, std::string_view data) -> std::string
{
  std::string encoded;
  if (!eventName.empty())
  {
    encoded += "event: ";
    encoded += eventName;
    encoded += '\n';
  }

  encoded += "data: ";
  encoded += data;
  encoded += "\n\n";
  return encoded;
}

auto legacyInitialize(std::int64_t id) -> mcp_json::Message
{
  mcp_json::Request request;
  request.id = id;
  request.method = "initialize";
  mcp_json::JsonValue params = mcp_json::JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = mcp_json::JsonValue::object();
  mcp_json::JsonValue clientInfo = mcp_json::JsonValue::object();
  clientInfo["name"] = "coverage-client";
  clientInfo["version"] = "1.0.0";
  params["clientInfo"] = std::move(clientInfo);
  request.params = std::move(params);
  return mcp_json::Message {request};
}

auto fastLegacyClientOptions(std::uint32_t maxRetryAttempts = 64U) -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://localhost:1/mcp";
  options.enableLegacyHttpSseFallback = true;
  options.defaultRetryMilliseconds = 1;
  options.limits.maxRetryAttempts = maxRetryAttempts;
  options.waitBeforeReconnect = [](std::uint32_t) -> void {};
  return options;
}

}  // namespace

// ---------------------------------------------------------------------------
// (a) stdio framing
// ---------------------------------------------------------------------------

TEST_CASE("coverage stdio: isValidUtf8 rejection matrix", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  std::ostringstream stdoutCapture;
  std::ostringstream stderrCapture;
  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = true;
  options.emitParseErrors = false;

  const std::string jsonPrefix = R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"t":")";
  const std::string jsonSuffix = R"("}})";

  struct Case
  {
    std::string_view name;
    std::string payload;
  };

  const std::vector<Case> cases = {
    {"broken-cont-2", jsonPrefix + std::string("\xC3\x28") + jsonSuffix},  // C3 lead with ASCII '(': continuation tag mismatch
    {"broken-cont-3", jsonPrefix + std::string("\xE2\x28\xA1") + jsonSuffix},  // E2 lead, middle byte not a continuation
    {"broken-cont-4", jsonPrefix + std::string("\xF0\x28\x8C\xBC") + jsonSuffix},  // F0 lead, second byte not a continuation
    {"overlong-2", jsonPrefix + std::string("\xC0\xAF") + jsonSuffix},  // C0 lead: payload bits < 0x80
    {"overlong-3", jsonPrefix + std::string("\xE0\x80\xAF") + jsonSuffix},  // E0 80: codepoint below 0x800
    {"overlong-4", jsonPrefix + std::string("\xF0\x80\x80\xAF") + jsonSuffix},  // F0 80: codepoint below 0x10000
    {"high-bit-lead", jsonPrefix + std::string("\x80\x7F") + jsonSuffix},  // bare continuation byte as lead
    {"too-high-lead", jsonPrefix + std::string("\xF8\x80\x80\x80") + jsonSuffix},  // F8 lead: no valid form
    {"surrogate", jsonPrefix + std::string("\xED\xA0\x80") + jsonSuffix},  // U+D800 surrogate half
    {"above-unicode-max", jsonPrefix + std::string("\xF4\x90\x80\x80") + jsonSuffix},  // U+110000
    {"eof-2", jsonPrefix + std::string("\xC3")},  // continuation missing at end of line
    {"eof-3", jsonPrefix + std::string("\xE2\x82")},  // 3-byte sequence truncated
    {"eof-4", jsonPrefix + std::string("\xF0\x9F\x98")},  // 4-byte sequence truncated
  };

  for (const Case &testCase : cases)
  {
    stdoutCapture.str("");
    stderrCapture.str("");
    const bool accepted = mcp_stdio::StdioTransport::routeIncomingLine(*router, testCase.payload, stdoutCapture, &stderrCapture, options);
    INFO(testCase.name);
    REQUIRE_FALSE(accepted);
    REQUIRE(stdoutCapture.str().empty());
    REQUIRE(stderrCapture.str().find("non UTF-8") != std::string::npos);
  }

  // NUL bytes are legal UTF-8 (U+0000): rejection must come from the JSON
  // layer, never from the validator.
  stdoutCapture.str("");
  stderrCapture.str("");
  const std::string withNul = std::string("{\"a\":") + std::string("\x00") + "1}";
  REQUIRE_FALSE(mcp_stdio::StdioTransport::routeIncomingLine(*router, withNul, stdoutCapture, &stderrCapture, options));
  REQUIRE(stderrCapture.str().find("non UTF-8") == std::string::npos);
  REQUIRE(stderrCapture.str().find("parse failed") != std::string::npos);

  // Valid 2-, 3- and 4-byte sequences must pass the validator (the loop then
  // reaches the end and returns true; only the JSON layer may complain).
  stdoutCapture.str("");
  stderrCapture.str("");
  const std::string validMultibyte = jsonPrefix + std::string("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80") + jsonSuffix;
  static_cast<void>(mcp_stdio::StdioTransport::routeIncomingLine(*router, validMultibyte, stdoutCapture, &stderrCapture, options));
  REQUIRE(stderrCapture.str().find("non UTF-8") == std::string::npos);
}

TEST_CASE("coverage stdio: oversize frame with failing output stream logs the write failure", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  FailingOutputStream failing;
  std::ostringstream stderrCapture;

  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = true;
  options.emitParseErrors = true;
  options.limits.maxMessageSizeBytes = 32U;

  const std::string oversize(64, 'x');
  REQUIRE_FALSE(mcp_stdio::StdioTransport::routeIncomingLine(*router, oversize, failing, &stderrCapture, options));
  REQUIRE(stderrCapture.str().find("failed writing oversize parse error") != std::string::npos);
  REQUIRE(stderrCapture.str().find("max message size") != std::string::npos);
}

TEST_CASE("coverage stdio: parse-error frame with failing output stream logs the write failure", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  FailingOutputStream failing;
  std::ostringstream stderrCapture;

  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = true;
  options.emitParseErrors = true;

  REQUIRE_FALSE(mcp_stdio::StdioTransport::routeIncomingLine(*router, "not-json", failing, &stderrCapture, options));
  REQUIRE(stderrCapture.str().find("failed writing parse error") != std::string::npos);
  REQUIRE(stderrCapture.str().find("parse failed") != std::string::npos);
}

TEST_CASE("coverage stdio: attach routes a raw byte stream frame by frame", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  std::ostringstream stdoutCapture;

  const std::string stream = std::string(R"({"jsonrpc":"2.0","id":1,"method":"ping"})") + "\n"  // routed -> response
    + "not-json\n"  // parse error emitted
    + std::string(R"({"jsonrpc":"2.0","id":3,"method":"ping","params":{"x":")") + std::string("\xC3\x28") + "\"}}\n"  // invalid UTF-8 dropped
    + std::string(R"({"jsonrpc":"2.0","method":"notify.ok"})") + "\n"  // notification, no reply
    + R"({"jsonrpc":"2.0","id":9,"method":"pi)" + std::string("\xC3");  // EOF mid-frame, never routed

  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = false;  // diagnostics would go to the real std::cerr
  options.emitParseErrors = true;

  std::istringstream input(stream);
  mcp_stdio::StdioTransport::attach(*router, input, stdoutCapture, options);

  // The ping answer and the two parse errors (not-json, invalid UTF-8) can be
  // written by different threads (the completing thread vs. the read loop), so
  // the frames are asserted by content, not by order. The invalid-UTF-8 line
  // now gets a parse error (G-73), like the other rejected lines.
  const std::vector<std::string> frames = splitFrames(stdoutCapture.str());
  REQUIRE(frames.size() == 3);
  int successResponses = 0;
  int parseErrors = 0;
  for (const std::string &frame : frames)
  {
    const mcp_json::Message message = mcp_json::parseMessage(frame);
    if (const auto *success = std::get_if<mcp_json::SuccessResponse>(&message))
    {
      REQUIRE(success->id == mcp_json::RequestId {std::int64_t {1}});
      successResponses++;
    }
    else if (const auto *error = std::get_if<mcp_json::ErrorResponse>(&message))
    {
      REQUIRE(error->error.code == -32700);  // parse error, unknown id
      parseErrors++;
    }
  }
  REQUIRE(successResponses == 1);
  REQUIRE(parseErrors == 2);
}

TEST_CASE("coverage stdio: handler-future exception surfaces as an internal error frame", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  std::ostringstream stdoutCapture;
  std::ostringstream stderrCapture;
  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = true;
  options.emitParseErrors = false;

  // The router converts the handler's exceptional future into an
  // internal-error response before stdio's dispatch layer sees it: the frame
  // must still be a well-formed error response, never a dropped request.
  const bool accepted = mcp_stdio::StdioTransport::routeIncomingLine(*router, R"({"jsonrpc":"2.0","id":5,"method":"boom"})", stdoutCapture, &stderrCapture, options);
  REQUIRE(accepted);

  const mcp_json::Message message = mcp_json::parseMessage(stdoutCapture.str());
  REQUIRE(std::holds_alternative<mcp_json::ErrorResponse>(message));
  const auto &error = std::get<mcp_json::ErrorResponse>(message);
  REQUIRE(error.error.code == static_cast<std::int64_t>(mcp::JsonRpcErrorCode::kInternalError));
}

TEST_CASE("coverage stdio: response-shaped inbound frame is dispatched as a response", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();
  std::ostringstream stdoutCapture;
  std::ostringstream stderrCapture;
  mcp_stdio::StdioAttachOptions options;
  options.allowStderrLogs = true;
  options.emitParseErrors = false;

  const bool accepted = mcp_stdio::StdioTransport::routeIncomingLine(*router, successResponseBody(99), stdoutCapture, &stderrCapture, options);
  REQUIRE(accepted);
  REQUIRE(stdoutCapture.str().empty());
  REQUIRE(stderrCapture.str().find("failed") == std::string::npos);
}

TEST_CASE("coverage stdio: run() over redirected standard streams", "[coverage][transport]")
{
  std::shared_ptr<mcp_json::Router> router = makeStdioRouter();

  const std::string input = std::string(R"({"jsonrpc":"2.0","id":1,"method":"ping"})") + "\n" + std::string("\xC3\x28\xC3\x28 not json\n")  // invalid UTF-8: dropped, no frame
    + std::string(2U * 1024U * 1024U, 'x') + "\n"  // oversize: stderr log + parse-error frame
    + R"({"jsonrpc":"2.0","id":2,"method":"nope"})";  // EOF mid-frame: never routed

  std::istringstream stdinStream(input);
  std::ostringstream stdoutCapture;
  std::ostringstream stderrCapture;

  mcp_stdio::StdioServerOptions serverOptions;
  serverOptions.allowStderrLogs = true;
  {
    StandardStreamRedirect redirect(stdinStream, stdoutCapture, stderrCapture);
    mcp_stdio::StdioTransport::run(*router, serverOptions);
  }

  // run() forces emitParseErrors, so stdout carries the ping response and the
  // parse errors for the invalid-UTF-8 and oversize lines; the partial frame
  // stays out. The ping answer is written by the completing thread and the
  // parse errors by the read loop, so the frames are asserted by content, not
  // by order.
  const std::vector<std::string> frames = splitFrames(stdoutCapture.str());
  REQUIRE(frames.size() == 3);
  int successResponses = 0;
  int parseErrors = 0;
  for (const std::string &frame : frames)
  {
    const mcp_json::Message message = mcp_json::parseMessage(frame);
    if (const auto *success = std::get_if<mcp_json::SuccessResponse>(&message))
    {
      REQUIRE(success->id == mcp_json::RequestId {std::int64_t {1}});
      successResponses++;
    }
    else if (const auto *error = std::get_if<mcp_json::ErrorResponse>(&message))
    {
      REQUIRE(error->error.code == -32700);  // parse error, unknown id
      parseErrors++;
    }
  }
  REQUIRE(successResponses == 1);
  REQUIRE(parseErrors == 2);

  REQUIRE(stderrCapture.str().find("non UTF-8") != std::string::npos);
  REQUIRE(stderrCapture.str().find("max message size") != std::string::npos);
  REQUIRE(stderrCapture.str().find("unterminated EOF frame") != std::string::npos);
}

TEST_CASE("coverage stdio subprocess: default-state lifecycle queries", "[coverage][transport]")
{
  mcp_stdio::StdioSubprocess bare {};
  REQUIRE_FALSE(bare.valid());
  REQUIRE_FALSE(bare.isRunning());
  REQUIRE_FALSE(bare.exitCode().has_value());
  REQUIRE(bare.capturedStderr().empty());
  REQUIRE(bare.waitForExit(std::chrono::milliseconds {1}));
  REQUIRE(bare.shutdown());  // null impl -> immediate success
}

TEST_CASE("coverage stdio subprocess: TERM shutdown path and post-exit state", "[coverage][transport]")
{
  // The helper server blocks reading stdin, so it stays alive while the short
  // shutdown grace expires and shutdown() falls through to terminate (SIGTERM
  // on POSIX, TerminateProcess on Windows).
  mcp_stdio::StdioSubprocessSpawnOptions spawnOptions;
  spawnOptions.argv = {MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH};
  spawnOptions.envOverrides = {"MCP_COV_TEST_VAR=1"};  // exercises the KEY=VALUE override path
  spawnOptions.stderrMode = mcp_stdio::StdioClientStderrMode::kIgnore;

  mcp_stdio::StdioSubprocess child = mcp_stdio::StdioTransport::spawnSubprocess(spawnOptions);
  REQUIRE(child.valid());
  REQUIRE(child.isRunning());  // live query

  // stdin stays open: the helper never exits on its own, so the first wait must
  // time out and shutdown must fall through to the terminate branch.
  mcp_stdio::StdioSubprocessShutdownOptions shutdownOptions;
  shutdownOptions.waitForExitTimeout = std::chrono::milliseconds {20};
  shutdownOptions.waitAfterTerminateTimeout = std::chrono::milliseconds {500};
  REQUIRE(child.shutdown(shutdownOptions));

  REQUIRE_FALSE(child.isRunning());  // post-exit: marks exited, reports false
  REQUIRE(child.exitCode().has_value());
}

TEST_CASE("coverage stdio subprocess: malformed env override is rejected before spawn", "[coverage][transport]")
{
  mcp_stdio::StdioSubprocessSpawnOptions spawnOptions;
  spawnOptions.argv = {"/bin/echo", "hi"};

  SECTION("missing separator")
  {
    spawnOptions.envOverrides = {"NOEQUALS"};
    REQUIRE_THROWS_AS(mcp_stdio::StdioTransport::spawnSubprocess(spawnOptions), std::invalid_argument);
  }

  SECTION("empty key")
  {
    spawnOptions.envOverrides = {"=value"};
    REQUIRE_THROWS_AS(mcp_stdio::StdioTransport::spawnSubprocess(spawnOptions), std::invalid_argument);
  }

  SECTION("empty argv")
  {
    spawnOptions.envOverrides.clear();
    spawnOptions.argv.clear();
    REQUIRE_THROWS_AS(mcp_stdio::StdioTransport::spawnSubprocess(spawnOptions), std::invalid_argument);
  }
}

TEST_CASE("coverage stdio subprocess: message round-trip through pipes", "[coverage][transport]")
{
  // The helper server echoes a JSON-RPC reply for a ping request: a real
  // writeLine -> readLine round-trip through both pipes, cross-platform.
  mcp_stdio::StdioSubprocessSpawnOptions spawnOptions;
  spawnOptions.argv = {MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH};
  spawnOptions.envOverrides = {"MCP_COV_TEST_VAR=1"};
  spawnOptions.stderrMode = mcp_stdio::StdioClientStderrMode::kCapture;

  mcp_stdio::StdioSubprocess child = mcp_stdio::StdioTransport::spawnSubprocess(spawnOptions);
  REQUIRE(child.valid());

  child.writeLine(R"({"jsonrpc":"2.0","id":41,"method":"ping"})");
  std::string line;
  REQUIRE(child.readLine(line));
  REQUIRE(line.find("\"id\":41") != std::string::npos);
  REQUIRE(line.find("result") != std::string::npos);

  child.closeStdin();
  REQUIRE(child.waitForExit(std::chrono::milliseconds {2000}));
  // kCapture retains the helper's startup banner; the capture thread is joined
  // at exit, so the text is complete only now (same order as the existing
  // transport_stdio_subprocess_test).
  REQUIRE(child.capturedStderr().find("helper-server-started") != std::string::npos);
}

// ---------------------------------------------------------------------------
// (b) HTTP server runtime dispatchRequest error paths (loopback, raw sockets)
// ---------------------------------------------------------------------------

TEST_CASE("coverage http runtime: unsupported method maps to 405", "[coverage][transport]")
{
  mcp_http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(okHandler());
  server.start();
  REQUIRE(server.localPort() > 0);
  REQUIRE(server.isRunning());

  const std::string raw = "PUT /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\n\r\n{}";
  const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, kSocketTimeout));
  server.stop();

  REQUIRE(response.statusCode == 405);
}

TEST_CASE("coverage http runtime: throwing request handler maps to 500", "[coverage][transport]")
{
  std::vector<std::string> reportedErrors;

  SECTION("std::exception subtype")
  {
    g_throwNonStdException = false;
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.errorReporter = [&reportedErrors](const mcp::sdk::ErrorEvent &event) -> void
    { reportedErrors.push_back(std::string(event.component()) + "|" + std::string(event.message())); };

    mcp_http::HttpServerRuntime server(std::move(options));
    server.setRequestHandler(
      [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        if (g_throwNonStdException)
        {
          throw 42;  // non-std exception
        }

        throw std::runtime_error("handler failure");
      });
    server.start();

    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, kSocketTimeout));
    server.stop();

    REQUIRE(response.statusCode == 500);
    REQUIRE(response.body == "Internal server error: handler failure");
    REQUIRE_FALSE(reportedErrors.empty());
    REQUIRE(reportedErrors.front().find("HttpServerRuntime|") == 0);
  }

  SECTION("non-std exception")
  {
    g_throwNonStdException = true;
    mcp_http::HttpServerOptions options = makeServerOptions();
    options.errorReporter = [&reportedErrors](const mcp::sdk::ErrorEvent &event) -> void
    { reportedErrors.push_back(std::string(event.component()) + "|" + std::string(event.message())); };

    mcp_http::HttpServerRuntime server(std::move(options));
    server.setRequestHandler(
      [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
      {
        if (g_throwNonStdException)
        {
          throw 42;  // NOLINT(bugprone-throw-keyword-missing) - deliberate non-std throw
        }

        throw std::runtime_error("handler failure");
      });
    server.start();

    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, kSocketTimeout));
    server.stop();
    g_throwNonStdException = false;

    REQUIRE(response.statusCode == 500);
    REQUIRE(response.body == "Internal server error");
    REQUIRE_FALSE(reportedErrors.empty());
    REQUIRE(reportedErrors.front().find("Unknown exception") != std::string::npos);
  }
}

TEST_CASE("coverage http runtime: no request handler configured maps to 503", "[coverage][transport]")
{
  mcp_http::HttpServerRuntime server(makeServerOptions());
  server.start();

  const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
  const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, kSocketTimeout));
  server.stop();

  REQUIRE(response.statusCode == 503);
  REQUIRE(response.body == "No HTTP request handler configured.");
}

TEST_CASE("coverage http runtime: malformed framing boundaries drop the session", "[coverage][transport]")
{
  mcp_http::HttpServerRuntime server(makeServerOptions());
  server.setRequestHandler(okHandler());
  server.start();

  SECTION("absurd Content-Length returns 413 without invoking handler")
  {
    // Beast rejects the header before any body arrives: the session answers 413
    // Payload Too Large and closes without ever invoking the handler.
    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 18446744073709551615\r\n\r\n";
    const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, std::chrono::milliseconds {1200}));
    REQUIRE(response.statusCode == 413);
    REQUIRE(response.body != "ok");
  }

  SECTION("Content-Length with Transfer-Encoding conflict never answered")
  {
    const std::string raw =
      "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n";
    REQUIRE(sendRawAndReadRaw(server.localPort(), raw, std::chrono::milliseconds {1200}).empty());
  }

  SECTION("Expect 100-continue with absurd length returns 413 without invoking handler")
  {
    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nExpect: 100-continue\r\nContent-Length: 18446744073709551615\r\n\r\n";
    const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, std::chrono::milliseconds {1200}));
    REQUIRE(response.statusCode == 413);
    REQUIRE(response.body != "ok");
  }

  SECTION("garbage request line never answered")
  {
    REQUIRE(sendRawAndReadRaw(server.localPort(), "BROKEN-REQUEST\r\n\r\n", std::chrono::milliseconds {1200}).empty());
  }

  SECTION("valid request still round-trips after the abuse")
  {
    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    const RawResponse response = parseRawResponse(sendRawAndReadRaw(server.localPort(), raw, kSocketTimeout));
    REQUIRE(response.statusCode == 200);
    REQUIRE(response.body == "ok");
  }

  server.stop();
}

// ---------------------------------------------------------------------------
// (c) StreamableHttpServer routing / handler / session / auth error branches
// ---------------------------------------------------------------------------

TEST_CASE("coverage http server: legacy POST buffers responses per session", "[coverage][transport]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.enableLegacyHttpSseCompatibility = true;
  mcp_http::StreamableHttpServer server(std::move(options));
  server.setRequestHandler(echoHandler());

  const std::string sessionId = "cov-legacy-session";
  server.upsertSession(sessionId, mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));

  // Malformed body: handlePost rejects before any legacy buffering happens.
  {
    const mcp_http::ServerResponse bad = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", "not-json", sessionId));
    REQUIRE(bad.statusCode == 400);
    REQUIRE(bad.body.find("Invalid JSON-RPC message") != std::string::npos);
  }

  // Invalid session id syntax: rejected by the validator, not buffered.
  {
    const mcp_http::ServerResponse rejected = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", requestBody(11, "echo"), "bad id!"));
    REQUIRE(rejected.statusCode == 400);
    REQUIRE(rejected.body.find("Invalid MCP-Session-Id") != std::string::npos);
  }

  // Unknown-but-well-formed session: 404 via the session resolver.
  {
    const mcp_http::ServerResponse unknown = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", requestBody(12, "echo"), "cov-unknown-session"));
    REQUIRE(unknown.statusCode == 404);
    REQUIRE(unknown.body.find("Session is not active") != std::string::npos);
  }

  // Valid request for a live session: buffered and answered with 202.
  {
    const mcp_http::ServerResponse ok = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", requestBody(13, "echo"), sessionId));
    REQUIRE(ok.statusCode == 202);
  }

  // The legacy GET stream replays the buffered response.
  {
    const mcp_http::ServerResponse events = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kGet, "/events", std::nullopt, sessionId));
    REQUIRE(events.statusCode == 200);
    REQUIRE(events.body.find("event: endpoint") != std::string::npos);
    REQUIRE(events.body.find("\"echo\"") != std::string::npos);
  }

  // Wrong method on the legacy SSE endpoint: 405; wrong method on POST endpoint: 405.
  {
    const mcp_http::ServerResponse postToEvents = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/events", "{}"));
    REQUIRE(postToEvents.statusCode == 405);
  }
}

TEST_CASE("coverage http server: legacy SSE-shaped responses replay through the event buffer", "[coverage][transport]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.enableLegacyHttpSseCompatibility = true;
  mcp_http::StreamableHttpServer server(std::move(options));
  server.setRequestHandler(
    [](const mcp_json::RequestContext &, const mcp_json::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;
      result.terminateSseAfterResponse = true;

      mcp_json::SuccessResponse response;
      response.id = request.id;
      response.result = mcp_json::JsonValue::object();
      response.result["via"] = std::string("sse");
      result.response = response;
      return result;
    });

  // Anonymous legacy bucket: POST without a session header.
  const mcp_http::ServerResponse buffered = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", requestBody(21, "echo")));
  REQUIRE(buffered.statusCode == 202);

  const mcp_http::ServerResponse events = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kGet, "/events"));
  REQUIRE(events.statusCode == 200);
  REQUIRE(events.body.find("\"via\"") != std::string::npos);
}

TEST_CASE("coverage http server: legacy responses over the message limit are refused", "[coverage][transport]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.enableLegacyHttpSseCompatibility = true;
  options.http.limits.maxMessageSizeBytes = 96;  // request (41 B) fits, response (>96 B) does not
  mcp_http::StreamableHttpServer server(std::move(options));
  server.setRequestHandler(
    [](const mcp_json::RequestContext &, const mcp_json::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      mcp_json::SuccessResponse response;
      response.id = request.id;
      response.result = mcp_json::JsonValue::object();
      response.result["payload"] = std::string(64, 'y');
      result.response = response;
      return result;
    });

  const mcp_http::ServerResponse response = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/rpc", requestBody(31, "echo")));
  REQUIRE(response.statusCode == 400);
  REQUIRE(response.body.find("Legacy SSE response exceeds configured message limits") != std::string::npos);
}

TEST_CASE("coverage http server: throwing handlers propagate as transport-level failures", "[coverage][transport]")
{
  struct ThrowFixture
  {
    mcp_http::StreamableHttpServer server;

    explicit ThrowFixture(std::string throwKind)
    {
      if (throwKind == "request")
      {
        server.setRequestHandler([](const mcp_json::RequestContext &, const mcp_json::Request &) -> mcp_http::StreamableRequestResult
                                 { throw std::runtime_error("request handler down"); });
      }
      else if (throwKind == "notification")
      {
        server.setNotificationHandler([](const mcp_json::RequestContext &, const mcp_json::Notification &) -> bool { throw std::runtime_error("notification handler down"); });
      }
      else
      {
        server.setResponseHandler([](const mcp_json::RequestContext &, const mcp_json::Response &) -> bool { throw std::runtime_error("response handler down"); });
      }
    }
  };

  for (const bool modern : {false, true})
  {
    for (const std::string &kind : {"request", "notification", "response"})
    {
      if (modern && kind == "response")
      {
        // Response-shaped messages carry no params._meta, so they can never
        // satisfy the modern header/_meta version-match rule; the modern
        // response branch is unreachable through handleRequest.
        continue;
      }

      INFO(kind << " modern=" << modern);
      ThrowFixture fixture {kind};
      auto makeRequest = [modern](std::string body, std::optional<std::string_view> mcpMethod) -> mcp_http::ServerRequest
      {
        if (!modern)
        {
          return headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", std::move(body));
        }

        return modernRequest(std::move(body), std::string_view(mcp::sdk::kProtocolVersion20260728), mcpMethod);
      };

      auto modernNotificationBody = []
      {
        mcp_json::Notification notification;
        notification.method = "anything";
        mcp_json::JsonValue params = mcp_json::JsonValue::object();
        mcp_json::JsonValue meta = mcp_json::JsonValue::object();
        meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
        params["_meta"] = std::move(meta);
        notification.params = std::move(params);
        return mcp_json::serializeMessage(mcp_json::Message {notification});
      };

      bool threw = false;
      try
      {
        if (kind == "request")
        {
          static_cast<void>(
            fixture.server.handleRequest(modern ? makeRequest(modernBody(31, "boom"), std::string_view("boom")) : makeRequest(requestBody(31, "boom"), std::nullopt)));
        }
        else if (kind == "notification")
        {
          static_cast<void>(
            fixture.server.handleRequest(modern ? makeRequest(modernNotificationBody(), std::string_view("anything")) : makeRequest(notificationBody("anything"), std::nullopt)));
        }
        else
        {
          static_cast<void>(fixture.server.handleRequest(makeRequest(clientResponseMessage(7), std::nullopt)));
        }
      }

      catch (const std::exception &error)
      {
        threw = true;
        REQUIRE(std::string(error.what()).find("down") != std::string::npos);
      }

      REQUIRE(threw);

      // The transport lock must have been reacquired before the throw: a
      // follow-up request on the same server still gets served (no deadlock).
      fixture.server.setRequestHandler(echoHandler());
      const mcp_http::ServerResponse recovery = fixture.server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(32, "echo")));
      REQUIRE(recovery.statusCode == 200);
    }
  }
}

TEST_CASE("coverage http server: modern POST routing-header violations", "[coverage][transport]")
{
  mcp_http::StreamableHttpServer server;

  SECTION("missing Mcp-Method header")
  {
    const mcp_http::ServerResponse response = server.handleRequest(modernRequest(modernBody(41, "tools/list")));
    REQUIRE(response.statusCode == 400);
    const mcp_json::Message message = mcp_json::parseMessage(response.body);
    REQUIRE(std::holds_alternative<mcp_json::ErrorResponse>(message));
    const auto &error = std::get<mcp_json::ErrorResponse>(message);
    REQUIRE(error.error.code == -32020);
    REQUIRE(error.id.has_value());
    REQUIRE(*error.id == mcp_json::RequestId {std::int64_t {41}});
    REQUIRE(error.error.message.find("Mcp-Method") != std::string::npos);
  }

  SECTION("Mcp-Method disagrees with the body method")
  {
    const mcp_http::ServerResponse response = server.handleRequest(modernRequest(modernBody(42, "tools/list"), mcp::sdk::kProtocolVersion20260728, "prompts/list"));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("does not match body method") != std::string::npos);
  }

  SECTION("body _meta disagrees with the protocol version header")
  {
    const mcp_http::ServerResponse response =
      server.handleRequest(modernRequest(modernBody(43, "tools/list", mcp::sdk::kProtocolVersion20250618), mcp::sdk::kProtocolVersion20260728, "tools/list"));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("io.modelcontextprotocol/protocolVersion") != std::string::npos);
  }

  SECTION("modern initialize is refused as method-not-found (404)")
  {
    mcp_http::ServerRequest request = modernRequest(modernBody(44, "initialize"), mcp::sdk::kProtocolVersion20260728, "initialize");
    const mcp_http::ServerResponse response = server.handleRequest(request);
    INFO(response.body);
    REQUIRE(response.statusCode == 404);
    REQUIRE(response.body.find("Method not found") != std::string::npos);
  }
}

TEST_CASE("coverage http server: SSE responses over the message limit are refused", "[coverage][transport]")
{
  SECTION("legacy POST SSE pre-response message")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.limits.maxMessageSizeBytes = 96;
    mcp_http::StreamableHttpServer server(std::move(options));
    server.upsertSession("cov-sse-limit", mcp_http::SessionLookupState::kActive, std::string(mcp::sdk::kProtocolVersion20251125));
    server.setRequestHandler(
      [](const mcp_json::RequestContext &, const mcp_json::Request &) -> mcp_http::StreamableRequestResult
      {
        mcp_http::StreamableRequestResult result;
        result.useSse = true;
        result.preResponseMessages.push_back(makeBigNotification(64));
        return result;
      });

    const mcp_http::ServerResponse response = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(51, "big"), "cov-sse-limit"));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("SSE message exceeds configured max message size") != std::string::npos);
  }

  SECTION("modern POST SSE pre-response message")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.limits.maxMessageSizeBytes = 200;  // the modern body (~165 B) fits; the 256 B event does not
    mcp_http::StreamableHttpServer server(std::move(options));
    server.setRequestHandler(
      [](const mcp_json::RequestContext &, const mcp_json::Request &) -> mcp_http::StreamableRequestResult
      {
        mcp_http::StreamableRequestResult result;
        result.useSse = true;
        result.preResponseMessages.push_back(makeBigNotification(256));
        return result;
      });

    const mcp_http::ServerResponse response = server.handleRequest(modernRequest(modernBody(52, "tools/list"), mcp::sdk::kProtocolVersion20260728, "tools/list"));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("SSE message exceeds configured max message size") != std::string::npos);
  }

  SECTION("handler returning no response at all")
  {
    mcp_http::StreamableHttpServer server;
    server.setRequestHandler([](const mcp_json::RequestContext &, const mcp_json::Request &) -> mcp_http::StreamableRequestResult { return {}; });
    const mcp_http::ServerResponse response = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(53, "empty")));
    REQUIRE(response.statusCode == 500);
    REQUIRE(response.body.find("Request handler did not return a response") != std::string::npos);
  }
}

TEST_CASE("coverage http server: initialize captures sessions through the SSE path", "[coverage][transport]")
{
  mcp_http::StreamableHttpServerOptions options;
  options.http.requireSessionId = true;
  mcp_http::StreamableHttpServer server(std::move(options));
  server.setRequestHandler(
    [](const mcp_json::RequestContext &, const mcp_json::Request &request) -> mcp_http::StreamableRequestResult
    {
      mcp_http::StreamableRequestResult result;
      result.useSse = true;  // force the SSE initialize branch
      mcp_json::SuccessResponse response;
      response.id = request.id;
      response.result = mcp_json::JsonValue::object();
      response.result["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
      response.result["capabilities"] = mcp_json::JsonValue::object();
      mcp_json::JsonValue serverInfo = mcp_json::JsonValue::object();
      serverInfo["name"] = "coverage-server";
      serverInfo["version"] = "1.0.0";
      response.result["serverInfo"] = std::move(serverInfo);
      result.response = response;
      return result;
    });

  const mcp_http::ServerResponse initializeResponse = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", initializeBody(61)));
  REQUIRE(initializeResponse.statusCode == 200);
  const auto sessionId = mcp_http::getHeader(initializeResponse.headers, mcp_http::kHeaderMcpSessionId);
  REQUIRE(sessionId.has_value());

  // The session was captured as active: a follow-up request bearing it passes.
  const mcp_http::ServerResponse followup = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(62, "ping"), *sessionId));
  REQUIRE(followup.statusCode == 200);

  // Flipping the session to terminated makes both state transitions and 404s observable.
  REQUIRE(server.setSessionState(*sessionId, mcp_http::SessionLookupState::kTerminated));
  REQUIRE_FALSE(server.setSessionState("no-such-session", mcp_http::SessionLookupState::kTerminated));
  const mcp_http::ServerResponse rejected = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(63, "ping"), *sessionId));
  REQUIRE(rejected.statusCode == 404);
  REQUIRE(rejected.body.find("Session is not active") != std::string::npos);

  // DELETE on the terminated session reports 404 too; an unknown path 404s.
  const mcp_http::ServerResponse deleted = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kDelete, "/mcp", std::nullopt, *sessionId));
  REQUIRE(deleted.statusCode == 404);
  const mcp_http::ServerResponse offPath = server.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/other", "{}"));
  REQUIRE(offPath.statusCode == 404);
}

TEST_CASE("coverage http server: POST body validation rejections", "[coverage][transport]")
{
  mcp_http::StreamableHttpServer server;

  SECTION("missing Content-Type")
  {
    mcp_http::ServerRequest request;
    request.method = mcp_http::ServerRequestMethod::kPost;
    request.path = "/mcp";
    request.body = requestBody(71, "echo");
    const mcp_http::ServerResponse response = server.handleRequest(request);
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Missing required Content-Type") != std::string::npos);
  }

  SECTION("wrong Content-Type")
  {
    mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(72, "echo"));
    mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "text/plain");
    const mcp_http::ServerResponse response = server.handleRequest(request);
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Invalid Content-Type") != std::string::npos);
  }

  SECTION("session required but missing")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.http.requireSessionId = true;
    mcp_http::StreamableHttpServer gated(std::move(options));
    const mcp_http::ServerResponse response = gated.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(73, "echo")));
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Missing required MCP-Session-Id") != std::string::npos);
  }

  SECTION("invalid protocol version header")
  {
    mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(74, "echo"));
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, "not-a-date");
    const mcp_http::ServerResponse response = server.handleRequest(request);
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Invalid MCP-Protocol-Version") != std::string::npos);
  }

  SECTION("well-formed but unsupported protocol version")
  {
    mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(75, "echo"));
    mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, "2020-01-01");
    const mcp_http::ServerResponse response = server.handleRequest(request);
    REQUIRE(response.statusCode == 400);
    REQUIRE(response.body.find("Unsupported MCP-Protocol-Version") != std::string::npos);
  }

  SECTION("GET refused when allowGetSse is off")
  {
    mcp_http::StreamableHttpServerOptions options;
    options.allowGetSse = false;
    mcp_http::StreamableHttpServer noGet(std::move(options));
    const mcp_http::ServerResponse response = noGet.handleRequest(headeredRequest(mcp_http::ServerRequestMethod::kGet, "/mcp"));
    REQUIRE(response.statusCode == 405);
  }
}

TEST_CASE("coverage http server: bearer token parse rejections never reach the verifier", "[coverage][transport]")
{
  auto authorizationServer = makeAuthorizationServer(std::make_shared<CoverageTokenVerifier>(CoverageTokenVerifier::Behaviour::kReturnInvalid));
  int handlerCalls = 0;
  authorizationServer->setRequestHandler(
    [&handlerCalls](const mcp_json::RequestContext &, const mcp_json::Request &request) -> mcp_http::StreamableRequestResult
    {
      ++handlerCalls;
      mcp_http::StreamableRequestResult result;
      mcp_json::SuccessResponse response;
      response.id = request.id;
      response.result = mcp_json::JsonValue::object();
      result.response = response;
      return result;
    });

  struct Case
  {
    std::string_view name;
    std::string value;
  };

  const std::vector<Case> cases = {
    {"whitespace-only", "   "},
    {"no-scheme-separator", "Beareronlytoken"},
    {"wrong-scheme", "Basic dXNlcjpwYXNz"},
    {"empty-token", "Bearer "},
    {"token-with-internal-space", "Bearer abc def"},
    {"no-credentials-at-all", ""},
  };

  for (const Case &testCase : cases)
  {
    INFO(testCase.name);
    mcp_http::ServerRequest request = headeredRequest(mcp_http::ServerRequestMethod::kPost, "/mcp", requestBody(81, "anything"));
    if (!testCase.value.empty())
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, std::string(testCase.value));
    }

    const mcp_http::ServerResponse response = authorizationServer->handleRequest(request);
    REQUIRE(response.statusCode == 401);
    REQUIRE(mcp_http::getHeader(response.headers, mcp_http::kHeaderWwwAuthenticate).has_value());
  }

  REQUIRE(handlerCalls == 0);

  // Verifier that throws must be contained as 401, not propagated.
  {
    auto throwingServer = makeAuthorizationServer(std::make_shared<CoverageTokenVerifier>(CoverageTokenVerifier::Behaviour::kThrow));
    const mcp_http::ServerResponse response = throwingServer->handleRequest(postWithAuthorization(requestBody(82, "anything"), "Bearer good-token"));
    REQUIRE(response.statusCode == 401);
  }
}

TEST_CASE("coverage http server: custom challenge metadata URL is advertised", "[coverage][transport]")
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<CoverageTokenVerifier>(CoverageTokenVerifier::Behaviour::kReturnInvalid);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.metadataPublication.challengeResourceMetadataUrl = "https://cdn.example.com/.well-known/oauth-protected-resource";
  authorization.defaultRequiredScopes.values = {"mcp:read"};

  mcp_http::StreamableHttpServerOptions options;
  options.http.authorization = authorization;
  mcp_http::StreamableHttpServer server(std::move(options));

  const mcp_http::ServerResponse response = server.handleRequest(postWithAuthorization(requestBody(91, "anything"), "Bearer some-token"));
  REQUIRE(response.statusCode == 401);
  const auto challenge = mcp_http::getHeader(response.headers, mcp_http::kHeaderWwwAuthenticate);
  REQUIRE(challenge.has_value());
  REQUIRE(challenge->find("https://cdn.example.com/.well-known/oauth-protected-resource") != std::string::npos);
}

TEST_CASE("coverage http server: invalid authorization configuration is refused", "[coverage][transport]")
{
  auto withOptions = [](auto &&mutate) -> void
  {
    mcp::auth::OAuthServerAuthorizationOptions authorization;
    authorization.tokenVerifier = std::make_shared<CoverageTokenVerifier>();
    authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
    authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
    mutate(authorization);

    mcp_http::StreamableHttpServerOptions options;
    options.http.authorization = authorization;
    REQUIRE_THROWS_AS(mcp_http::StreamableHttpServer(std::move(options)), std::invalid_argument);
  };

  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.tokenVerifier.reset(); });
  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.protectedResourceMetadata.resource.clear(); });
  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.protectedResourceMetadata.resource = "https://mcp.example.com/mcp#frag"; });
  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.protectedResourceMetadata.authorizationServers.clear(); });
  withOptions(
    [](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void
    {
      auth.metadataPublication.publishAtPathBasedWellKnownUri = false;
      auth.metadataPublication.publishAtRootWellKnownUri = false;
    });
  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.metadataPublication.challengeResourceMetadataUrl = "   "; });
  withOptions([](mcp::auth::OAuthServerAuthorizationOptions &auth) -> void { auth.metadataPublication.challengeResourceMetadataUrl = "http://insecure.example.com/x"; });
}

// ---------------------------------------------------------------------------
// (d) legacy HTTP+SSE client fallback parse paths
// ---------------------------------------------------------------------------

TEST_CASE("coverage http client: legacy SSE post responses deliver, defer, or refuse", "[coverage][transport]")
{
  // Common executor skeleton: /mcp is 405 (triggers the fallback), /events is
  // the legacy GET stream, /rpc is the legacy POST endpoint.
  auto runScenario = [](std::function<mcp_http::ServerResponse(const mcp_http::ServerRequest &)> rpcResponder,
                        std::uint32_t maxRetryAttempts = 64U) -> mcp_http::StreamableHttpSendResult
  {
    mcp_http::StreamableHttpClient client(fastLegacyClientOptions(maxRetryAttempts),
                                          [rpcResponder = std::move(rpcResponder)](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            mcp_http::ServerResponse response;
                                            if (request.path == "/mcp")
                                            {
                                              response.statusCode = 405;  // push the client into legacy fallback
                                              return response;
                                            }

                                            if (request.method == mcp_http::ServerRequestMethod::kGet)
                                            {
                                              response.statusCode = 200;
                                              mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                              response.body = legacySseEvent("endpoint", "/rpc");
                                              return response;
                                            }

                                            return rpcResponder(request);
                                          });

    return client.send(legacyInitialize(81));
  };

  auto sseResponseOf = [](std::int64_t id) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    response.statusCode = 200;
    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
    response.body = legacySseEvent("message", successResponseBody(id));
    return response;
  };

  SECTION("SSE post response carrying the matching response returns immediately")
  {
    const mcp_http::StreamableHttpSendResult result = runScenario([sseResponseOf](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse { return sseResponseOf(81); });
    REQUIRE(result.response.has_value());
    REQUIRE(result.statusCode == 200);
    REQUIRE(std::holds_alternative<mcp_json::SuccessResponse>(*result.response));
  }

  SECTION("SSE post response with a foreign id polls the event stream until exhausted")
  {
    int getAttempts = 0;
    mcp_http::StreamableHttpClient client(fastLegacyClientOptions(2),
                                          [&getAttempts, sseResponseOf](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                          {
                                            if (request.path == "/mcp")
                                            {
                                              mcp_http::ServerResponse nope;
                                              nope.statusCode = 405;
                                              return nope;
                                            }

                                            if (request.method == mcp_http::ServerRequestMethod::kGet)
                                            {
                                              ++getAttempts;
                                              mcp_http::ServerResponse response;
                                              response.statusCode = 200;
                                              mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                              response.body = legacySseEvent("endpoint", "/rpc");  // never carries our response
                                              return response;
                                            }

                                            return sseResponseOf(999);  // right shape, wrong id
                                          });

    REQUIRE_THROWS_WITH(client.send(legacyInitialize(81)), Catch::Matchers::ContainsSubstring("Exceeded configured legacy SSE retry attempts"));
    REQUIRE(getAttempts == 3);  // bootstrap GET from beginLegacyFallback + maxRetryAttempts polls
  }

  SECTION("unsupported content type with a body throws the content-type error")
  {
    REQUIRE_THROWS_WITH(runScenario(
                          [](const mcp_http::ServerRequest &) -> mcp_http::ServerResponse
                          {
                            mcp_http::ServerResponse response;
                            response.statusCode = 200;
                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/plain");
                            response.body = R"({"ok":true})";
                            return response;
                          }),
                        Catch::Matchers::ContainsSubstring("unsupported content type"));
  }
}

TEST_CASE("coverage http client: legacy notification with 200 SSE updates the post path", "[coverage][transport]")
{
  std::vector<std::string> postPaths;

  mcp_http::StreamableHttpClient client(fastLegacyClientOptions(),
                                        [&postPaths](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                                        {
                                          mcp_http::ServerResponse response;
                                          if (request.path == "/mcp")
                                          {
                                            response.statusCode = 405;
                                            return response;
                                          }

                                          if (request.method == mcp_http::ServerRequestMethod::kGet)
                                          {
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.statusCode = 200;
                                            response.body = legacySseEvent("endpoint", "/rpc");
                                            return response;
                                          }

                                          postPaths.push_back(request.path);
                                          if (request.body.find("\"initialize\"") != std::string::npos)
                                          {
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.statusCode = 200;
                                            response.body = legacySseEvent("message", successResponseBody(1));
                                            return response;
                                          }

                                          if (request.body.find("notifications/") != std::string::npos)
                                          {
                                            // The notification: 200 with an endpoint event redirecting POSTs.
                                            mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                            response.statusCode = 200;
                                            response.body = legacySseEvent("endpoint", "/alt-rpc");
                                            return response;
                                          }

                                          // Plain request (ping): answer directly with the matching response event.
                                          mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
                                          response.statusCode = 200;
                                          response.body = legacySseEvent("message", successResponseBody(2));
                                          return response;
                                        });

  const mcp_http::StreamableHttpSendResult initialized = client.send(legacyInitialize(1));
  REQUIRE(initialized.response.has_value());

  mcp_json::Notification initializedNotification;
  initializedNotification.method = "notifications/initialized";
  const mcp_http::StreamableHttpSendResult notified = client.send(mcp_json::Message {initializedNotification});
  REQUIRE(notified.statusCode == 200);
  REQUIRE_FALSE(notified.response.has_value());

  // The endpoint event from the notification reply must have redirected POSTs.
  mcp_json::Request ping;
  ping.id = 2;
  ping.method = "ping";
  static_cast<void>(client.send(mcp_json::Message {ping}));
  REQUIRE(postPaths.size() >= 3);
  REQUIRE(postPaths[2].find("alt-rpc") != std::string::npos);
}

TEST_CASE("coverage http client: move construction and move assignment preserve the session", "[coverage][transport]")
{
  auto responder = [](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    mcp_http::ServerResponse response;
    if (request.path == "/mcp")
    {
      response.statusCode = 405;
      return response;
    }

    if (request.method == mcp_http::ServerRequestMethod::kGet)
    {
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
      response.statusCode = 200;
      response.body = legacySseEvent("endpoint", "/rpc");
      return response;
    }

    mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "text/event-stream");
    response.statusCode = 200;
    response.body = legacySseEvent("message", successResponseBody(request.body.find("\"initialize\"") != std::string::npos ? 1 : 2));
    return response;
  };

  mcp_http::StreamableHttpClient moved(fastLegacyClientOptions(), responder);
  mcp_http::StreamableHttpClient constructed(std::move(moved));  // move ctor
  REQUIRE(constructed.send(legacyInitialize(1)).response.has_value());

  mcp_http::StreamableHttpClient assigned(fastLegacyClientOptions(), responder);
  assigned = std::move(constructed);  // move assignment
  mcp_json::Request ping;
  ping.id = 2;
  ping.method = "ping";
  REQUIRE(assigned.send(mcp_json::Message {ping}).response.has_value());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity,
// cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, misc-const-correctness,
// bugprone-throw-keyword-missing)

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/http/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace mcp_http = mcp::transport::http;

auto makeRequest(std::int64_t id, std::string method, mcp::jsonrpc::JsonValue params) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = std::move(params);
  return mcp::jsonrpc::Message {request};
}

auto makeRequest(std::int64_t id, std::string method) -> mcp::jsonrpc::Message
{
  return makeRequest(id, std::move(method), mcp::jsonrpc::JsonValue::object());
}

auto makeSuccessResponse(std::int64_t id) -> mcp::jsonrpc::Message
{
  mcp::jsonrpc::SuccessResponse response;
  response.id = id;
  response.result = mcp::jsonrpc::JsonValue::object();
  response.result["ok"] = true;
  return mcp::jsonrpc::Message {response};
}

auto makeModernHeaderState() -> std::shared_ptr<mcp_http::SharedHeaderState>
{
  auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
  headerState->setProtocolVersion("2026-07-28");
  return headerState;
}

auto makeClientOptions(std::shared_ptr<mcp_http::SharedHeaderState> headerState) -> mcp_http::StreamableHttpClientOptions
{
  mcp_http::StreamableHttpClientOptions options;
  options.endpointUrl = "http://localhost/mcp";
  options.headerState = std::move(headerState);
  return options;
}

/// Executor that records every request and answers requests with a matching
/// JSON-RPC success response (and notifications with 202 Accepted).
class RecordingExecutor
{
public:
  auto execute(const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
  {
    requests.push_back(request);

    mcp_http::ServerResponse response;
    const mcp::jsonrpc::Message message = mcp::jsonrpc::parseMessage(request.body);
    if (std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      const std::int64_t id = std::get<mcp::jsonrpc::Request>(message).id.index() == 0 ? std::get<std::int64_t>(std::get<mcp::jsonrpc::Request>(message).id) : 0;
      response.statusCode = 200;
      mcp_http::setHeader(response.headers, mcp_http::kHeaderContentType, "application/json");
      response.body = mcp::jsonrpc::serializeMessage(makeSuccessResponse(id));
      return response;
    }

    response.statusCode = 202;
    return response;
  }

  std::vector<mcp_http::ServerRequest> requests;
};

auto findHeader(const std::vector<mcp_http::Header> &headers, std::string_view name) -> std::optional<std::string>
{
  return mcp_http::getHeader(headers, name);
}

}  // namespace

TEST_CASE("Mcp header value codec encodes spec examples", "[transport][http][headers][codec]")
{
  REQUIRE(mcp_http::encodeMcpHeaderValue("us-west1") == "us-west1");
  REQUIRE(mcp_http::encodeMcpHeaderValue("Hello, 世界") == "=?base64?SGVsbG8sIOS4lueVjA==?=");
  REQUIRE(mcp_http::encodeMcpHeaderValue(" padded ") == "=?base64?IHBhZGRlZCA=?=");
  REQUIRE(mcp_http::encodeMcpHeaderValue("line1\nline2") == "=?base64?bGluZTEKbGluZTI=?=");
  REQUIRE(mcp_http::encodeMcpHeaderValue("=?base64?literal?=") == "=?base64?PT9iYXNlNjQ/bGl0ZXJhbD89?=");
}

TEST_CASE("Mcp header value codec decodes spec examples and round-trips", "[transport][http][headers][codec]")
{
  REQUIRE(mcp_http::decodeMcpHeaderValue("us-west1") == std::optional<std::string>("us-west1"));
  REQUIRE(mcp_http::decodeMcpHeaderValue("=?base64?SGVsbG8sIOS4lueVjA==?=") == std::optional<std::string>("Hello, 世界"));
  REQUIRE(mcp_http::decodeMcpHeaderValue("=?base64?IHBhZGRlZCA=?=") == std::optional<std::string>(" padded "));
  REQUIRE(mcp_http::decodeMcpHeaderValue("=?base64?bGluZTEKbGluZTI=?=") == std::optional<std::string>("line1\nline2"));
  REQUIRE(mcp_http::decodeMcpHeaderValue("=?base64?PT9iYXNlNjQ/bGl0ZXJhbD89?=") == std::optional<std::string>("=?base64?literal?="));

  REQUIRE(mcp_http::decodeMcpHeaderValue(mcp_http::encodeMcpHeaderValue("Hello, 世界")) == std::optional<std::string>("Hello, 世界"));
  REQUIRE(mcp_http::decodeMcpHeaderValue(mcp_http::encodeMcpHeaderValue(" p ")) == std::optional<std::string>(" p "));
  REQUIRE(mcp_http::decodeMcpHeaderValue(mcp_http::encodeMcpHeaderValue("tab\there")) == std::optional<std::string>("tab\there"));
}

TEST_CASE("Mcp header value codec rejects malformed sentinel values", "[transport][http][headers][codec]")
{
  // Payload with characters outside the Base64 alphabet.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?inva!id?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?inva!id?=").has_value());

  // Payload whose length is 1 mod 4.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?a?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?a?=").has_value());

  // More than two padding characters.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?===?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?===?=").has_value());

  // Padding without a complete quantum.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?YQ=?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?YQ=?=").has_value());

  // Non-canonical low bits must not decode to an alternate byte sequence.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?YR==?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?YR==?=").has_value());
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("=?base64?YWJ=?="));
  REQUIRE_FALSE(mcp_http::decodeMcpHeaderValue("=?base64?YWJ=?=").has_value());

  // Invalid characters in a plain value.
  REQUIRE_FALSE(mcp_http::isValidMcpHeaderValue("plain\nvalue"));

  // Leading/trailing whitespace is not a safe plain representation.
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe(" padded "));
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe("padded "));
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe(" padded"));

  // Interior spaces remain safe.
  REQUIRE(mcp_http::isMcpHeaderValueSafe("a b"));
}

TEST_CASE("Mcp header value safety and token predicates", "[transport][http][headers][codec]")
{
  REQUIRE(mcp_http::isAsciiToken("Region"));
  REQUIRE(mcp_http::isAsciiToken("Re-gion_x.y"));
  REQUIRE(mcp_http::isAsciiToken("a1B"));
  REQUIRE_FALSE(mcp_http::isAsciiToken(""));
  REQUIRE_FALSE(mcp_http::isAsciiToken("Re gion"));
  REQUIRE_FALSE(mcp_http::isAsciiToken("Région"));

  REQUIRE(mcp_http::isMcpHeaderValueSafe("us-west1"));
  REQUIRE(mcp_http::isMcpHeaderValueSafe("simple"));
  REQUIRE(mcp_http::isMcpHeaderValueSafe("a b"));
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe("Hello, 世界"));
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe("line1\nline2"));
  REQUIRE_FALSE(mcp_http::isMcpHeaderValueSafe("=?base64?literal?="));

  REQUIRE(mcp_http::extractMcpParamHeaderSuffix("Mcp-Param-Region") == std::optional<std::string_view>("Region"));
  REQUIRE(mcp_http::extractMcpParamHeaderSuffix("mcp-param-X") == std::optional<std::string_view>("X"));
  REQUIRE(mcp_http::extractMcpParamHeaderSuffix("MCP-PARAM-y") == std::optional<std::string_view>("y"));
  REQUIRE_FALSE(mcp_http::extractMcpParamHeaderSuffix("Mcp-Param").has_value());
  REQUIRE_FALSE(mcp_http::extractMcpParamHeaderSuffix("Authorization").has_value());

  REQUIRE(mcp_http::makeMcpParamHeaderName("Region") == "Mcp-Param-Region");
}

namespace
{

auto validSchema() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
  schema["type"] = "object";
  mcp::jsonrpc::JsonValue properties = mcp::jsonrpc::JsonValue::object();

  mcp::jsonrpc::JsonValue region = mcp::jsonrpc::JsonValue::object();
  region["type"] = "string";
  region["x-mcp-header"] = "Region";
  properties["region"] = std::move(region);

  mcp::jsonrpc::JsonValue count = mcp::jsonrpc::JsonValue::object();
  count["type"] = "integer";
  count["x-mcp-header"] = "Count";
  properties["count"] = std::move(count);

  mcp::jsonrpc::JsonValue enabled = mcp::jsonrpc::JsonValue::object();
  enabled["type"] = "boolean";
  enabled["x-mcp-header"] = "Enabled";
  properties["enabled"] = std::move(enabled);

  mcp::jsonrpc::JsonValue query = mcp::jsonrpc::JsonValue::object();
  query["type"] = "string";
  properties["query"] = std::move(query);

  schema["properties"] = std::move(properties);
  return schema;
}

}  // namespace

TEST_CASE("x-mcp-header annotation validation accepts valid schemas", "[transport][http][headers][annotations]")
{
  const mcp::jsonrpc::JsonValue schema = validSchema();
  REQUIRE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());

  const std::optional<std::vector<mcp_http::XMcpHeaderAnnotation>> annotations = mcp_http::collectXMcpHeaderAnnotations(schema);
  REQUIRE(annotations.has_value());
  REQUIRE(annotations->size() == 3);
  const auto hasAnnotation = [&annotations](std::string_view name, const std::vector<std::string> &path) -> bool
  {
    return std::any_of(annotations->begin(),
                       annotations->end(),
                       [name, &path](const mcp_http::XMcpHeaderAnnotation &annotation) -> bool { return annotation.name == name && annotation.propertyPath == path; });
  };
  REQUIRE(hasAnnotation("Region", {"region"}));
  REQUIRE(hasAnnotation("Count", {"count"}));
  REQUIRE(hasAnnotation("Enabled", {"enabled"}));
}

TEST_CASE("x-mcp-header annotation validation rejects invalid annotations", "[transport][http][headers][annotations]")
{
  // Non-string annotation.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["region"]["x-mcp-header"] = 42;
    REQUIRE_FALSE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());
  }

  // Empty annotation name.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["region"]["x-mcp-header"] = "";
    const std::vector<std::string> violations = mcp_http::validateXMcpHeaderAnnotations(schema);
    REQUIRE(std::any_of(violations.begin(), violations.end(), [](const std::string &violation) -> bool { return violation.find("must not be empty") != std::string::npos; }));
  }

  // Non-token annotation name.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["region"]["x-mcp-header"] = "Bad Name";
    const std::vector<std::string> violations = mcp_http::validateXMcpHeaderAnnotations(schema);
    REQUIRE(std::any_of(violations.begin(), violations.end(), [](const std::string &violation) -> bool { return violation.find("token") != std::string::npos; }));
  }

  // Case-insensitive duplicate annotation names.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["query"]["type"] = "string";
    schema["properties"]["query"]["x-mcp-header"] = "region";
    const std::vector<std::string> violations = mcp_http::validateXMcpHeaderAnnotations(schema);
    REQUIRE(std::any_of(violations.begin(), violations.end(), [](const std::string &violation) -> bool { return violation.find("unique") != std::string::npos; }));
  }

  // number type is prohibited.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["count"]["type"] = "number";
    const std::vector<std::string> violations = mcp_http::validateXMcpHeaderAnnotations(schema);
    REQUIRE(std::any_of(violations.begin(), violations.end(), [](const std::string &violation) -> bool { return violation.find("number") != std::string::npos; }));
  }

  // Missing type is not a primitive parameter.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["region"].erase("type");
    REQUIRE_FALSE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());
  }

  // Non-primitive (object) parameter type.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    schema["properties"]["region"]["type"] = "object";
    REQUIRE_FALSE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());
  }

  // Annotations reachable only through array items are invalid.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    mcp::jsonrpc::JsonValue items = mcp::jsonrpc::JsonValue::object();
    items["type"] = "string";
    items["x-mcp-header"] = "ItemHeader";
    schema["properties"]["query"]["type"] = "array";
    schema["properties"]["query"]["items"] = std::move(items);
    REQUIRE_FALSE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());
  }

  // Annotations reachable only through oneOf are invalid.
  {
    mcp::jsonrpc::JsonValue schema = validSchema();
    mcp::jsonrpc::JsonValue oneOfMember = mcp::jsonrpc::JsonValue::object();
    oneOfMember["type"] = "string";
    oneOfMember["x-mcp-header"] = "OneOfHeader";
    mcp::jsonrpc::JsonValue oneOf = mcp::jsonrpc::JsonValue::array();
    oneOf.push_back(std::move(oneOfMember));
    schema["properties"]["query"]["oneOf"] = std::move(oneOf);
    REQUIRE_FALSE(mcp_http::validateXMcpHeaderAnnotations(schema).empty());
  }
}

TEST_CASE("x-mcp-header extraction mirrors primitive arguments and omits absent values", "[transport][http][headers][annotations]")
{
  const mcp::jsonrpc::JsonValue schema = validSchema();

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["region"] = "us-west1";
  arguments["count"] = 42;
  arguments["enabled"] = true;
  arguments["query"] = "SELECT 1";

  const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
  REQUIRE(mcp_http::getHeader(headers, "Mcp-Param-Region") == std::optional<std::string>("us-west1"));
  REQUIRE(mcp_http::getHeader(headers, "Mcp-Param-Count") == std::optional<std::string>("42"));
  REQUIRE(mcp_http::getHeader(headers, "Mcp-Param-Enabled") == std::optional<std::string>("true"));

  arguments["count"] = std::uint64_t {42};
  const mcp_http::HeaderList unsignedHeaders = mcp_http::extractMcpParamHeaders(schema, arguments);
  REQUIRE(mcp_http::getHeader(unsignedHeaders, "Mcp-Param-Count") == std::optional<std::string>("42"));
  // Unannotated argument is not mirrored.
  REQUIRE_FALSE(mcp_http::getHeader(headers, "Mcp-Param-Query").has_value());
}

TEST_CASE("x-mcp-header extraction omits absent, null, and unsafe values", "[transport][http][headers][annotations]")
{
  const mcp::jsonrpc::JsonValue schema = validSchema();

  {
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["region"] = mcp::jsonrpc::JsonValue::null();
    const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
    REQUIRE(headers.empty());
  }

  {
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
    REQUIRE(headers.empty());
  }

  // Unsafe string values are Base64 sentinel encoded.
  {
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["region"] = "Hello, 世界";
    const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
    REQUIRE(mcp_http::getHeader(headers, "Mcp-Param-Region") == std::optional<std::string>("=?base64?SGVsbG8sIOS4lueVjA==?="));
  }

  // Integers beyond the JavaScript safe range are not mirrored.
  {
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["count"] = std::int64_t {1} << 60U;
    const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
    REQUIRE_FALSE(mcp_http::getHeader(headers, "Mcp-Param-Count").has_value());
  }

  {
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["count"] = static_cast<std::uint64_t>(mcp_http::kJsSafeIntegerMaximum) + 1U;
    const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
    REQUIRE_FALSE(mcp_http::getHeader(headers, "Mcp-Param-Count").has_value());
  }
}

TEST_CASE("x-mcp-header extraction follows nested property chains", "[transport][http][headers][annotations]")
{
  mcp::jsonrpc::JsonValue schema = mcp::jsonrpc::JsonValue::object();
  schema["type"] = "object";
  mcp::jsonrpc::JsonValue db = mcp::jsonrpc::JsonValue::object();
  db["type"] = "object";
  mcp::jsonrpc::JsonValue host = mcp::jsonrpc::JsonValue::object();
  host["type"] = "string";
  host["x-mcp-header"] = "DbHost";
  mcp::jsonrpc::JsonValue dbProperties = mcp::jsonrpc::JsonValue::object();
  dbProperties["host"] = std::move(host);
  db["properties"] = std::move(dbProperties);
  mcp::jsonrpc::JsonValue properties = mcp::jsonrpc::JsonValue::object();
  properties["db"] = std::move(db);
  schema["properties"] = std::move(properties);

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  mcp::jsonrpc::JsonValue dbArgs = mcp::jsonrpc::JsonValue::object();
  dbArgs["host"] = "db1.internal";
  arguments["db"] = std::move(dbArgs);

  const mcp_http::HeaderList headers = mcp_http::extractMcpParamHeaders(schema, arguments);
  REQUIRE(mcp_http::getHeader(headers, "Mcp-Param-DbHost") == std::optional<std::string>("db1.internal"));
}

TEST_CASE("validateRoutingHeaders accepts consistent modern requests", "[transport][http][headers][validation]")
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "get_weather";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  params["_meta"] = std::move(meta);
  const mcp::jsonrpc::Message message = makeRequest(1, "tools/call", std::move(params));

  mcp_http::HeaderList headers;
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpProtocolVersion, "2026-07-28");
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "get_weather");

  REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
}

TEST_CASE("validateRoutingHeaders rejects missing or mismatched Mcp-Method", "[transport][http][headers][validation]")
{
  const mcp::jsonrpc::Message message = makeRequest(1, "tools/call");

  {
    mcp_http::HeaderList headers;
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "prompts/get");
    const std::optional<std::string> violation = mcp_http::validateRoutingHeaders(headers, message);
    REQUIRE(violation.has_value());
    REQUIRE(violation->find("does not match body method") != std::string::npos);
  }

  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "bad\nmethod");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }
}

TEST_CASE("validateRoutingHeaders enforces Mcp-Name on named methods", "[transport][http][headers][validation]")
{
  // tools/call requires Mcp-Name.
  {
    const mcp::jsonrpc::Message message = makeRequest(1, "tools/call");
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Wrong Mcp-Name value.
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "get_weather";
    const mcp::jsonrpc::Message message = makeRequest(1, "tools/call", std::move(params));
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "other_tool");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Sentinel-encoded Mcp-Name that decodes to the body value.
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "Hello, 世界";
    const mcp::jsonrpc::Message message = makeRequest(2, "tools/call", std::move(params));
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "=?base64?SGVsbG8sIOS4lueVjA==?=");
    REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Malformed sentinel Mcp-Name.
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "get_weather";
    const mcp::jsonrpc::Message message = makeRequest(3, "tools/call", std::move(params));
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "=?base64?inva!id?=");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // resources/read sources Mcp-Name from params.uri.
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["uri"] = "file:///tmp/config.json";
    const mcp::jsonrpc::Message message = makeRequest(4, "resources/read", std::move(params));
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "resources/read");
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "file:///tmp/config.json");
    REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // prompts/get sources Mcp-Name from params.name.
  {
    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "welcome";
    const mcp::jsonrpc::Message message = makeRequest(5, "prompts/get", std::move(params));
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "prompts/get");
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "welcome");
    REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }
}

TEST_CASE("validateRoutingHeaders ignores Mcp-Name on non-named methods", "[transport][http][headers][validation]")
{
  const mcp::jsonrpc::Message message = makeRequest(1, "tools/list");
  mcp_http::HeaderList headers;
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/list");
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "anything");
  REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
}

TEST_CASE("validateRoutingHeaders checks MCP-Protocol-Version against body _meta", "[transport][http][headers][validation]")
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "get_weather";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  params["_meta"] = std::move(meta);
  const mcp::jsonrpc::Message message = makeRequest(1, "tools/call", std::move(params));

  mcp_http::HeaderList headers;
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpProtocolVersion, "2025-11-25");
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "tools/call");
  mcp_http::setHeader(headers, mcp_http::kHeaderMcpName, "get_weather");
  const std::optional<std::string> violation = mcp_http::validateRoutingHeaders(headers, message);
  REQUIRE(violation.has_value());
  REQUIRE(violation->find("MCP-Protocol-Version") != std::string::npos);
}

TEST_CASE("validateRoutingHeaders checks Mcp-Param header well-formedness", "[transport][http][headers][validation]")
{
  const mcp::jsonrpc::Message message = makeRequest(1, "server/discover");
  // Well-formed Mcp-Param header is accepted.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "server/discover");
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    REQUIRE_FALSE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Invalid value characters.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "server/discover");
    mcp_http::setHeader(headers, "Mcp-Param-Region", "bad\nvalue");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Non-token header suffix.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "server/discover");
    mcp_http::setHeader(headers, "Mcp-Param-Bad Name", "value");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }

  // Malformed sentinel value.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, mcp_http::kHeaderMcpMethod, "server/discover");
    mcp_http::setHeader(headers, "Mcp-Param-Region", "=?base64?inva!id?=");
    REQUIRE(mcp_http::validateRoutingHeaders(headers, message).has_value());
  }
}

TEST_CASE("validateMcpParamHeadersAgainstBody checks mirror consistency", "[transport][http][headers][validation]")
{
  const mcp::jsonrpc::JsonValue schema = validSchema();

  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["region"] = "us-west1";
  arguments["count"] = 42;
  arguments["enabled"] = true;
  arguments["query"] = "SELECT 1";

  // Consistent headers.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments).empty());
  }

  // Integer values compared numerically (42 vs 42.0).
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42.0");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments).empty());
  }

  // Unsigned integer values inside the safe range receive the same numeric
  // comparison as signed integer values.
  {
    mcp::jsonrpc::JsonValue unsignedArguments = arguments;
    unsignedArguments["count"] = std::uint64_t {42};

    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42.0");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, unsignedArguments).empty());
  }

  // Numeric comparison applies only to integer parameter values; a string
  // value that looks numeric must still match byte-for-byte.
  {
    mcp::jsonrpc::JsonValue numericStringArguments = arguments;
    numericStringArguments["region"] = "42";

    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "42.0");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    const std::vector<std::string> violations = mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, numericStringArguments);
    REQUIRE(violations.size() == 1);
  }

  // Sentinel-encoded parameter value.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "=?base64?dXMtd2VzdDE=?=");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments).empty());
  }

  // Missing expected header.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    const std::vector<std::string> violations = mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments);
    REQUIRE(violations.size() == 2);
  }

  // Value mismatch.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "europe-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    const std::vector<std::string> violations = mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments);
    REQUIRE(violations.size() == 1);
  }

  // Unexpected parameter header.
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    mcp_http::setHeader(headers, "Mcp-Param-Foreign", "sneaky");
    const std::vector<std::string> violations = mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, arguments);
    REQUIRE(violations.size() == 1);
  }

  // Null body value: no header expected, none required.
  {
    mcp::jsonrpc::JsonValue nullArguments = mcp::jsonrpc::JsonValue::object();
    nullArguments["region"] = mcp::jsonrpc::JsonValue::null();
    nullArguments["count"] = 42;
    nullArguments["enabled"] = true;
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    mcp_http::setHeader(headers, "Mcp-Param-Enabled", "true");
    REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(headers, schema, nullArguments).empty());
  }
}

TEST_CASE("Modern client POST carries Mcp-Method and Mcp-Name", "[transport][http][headers][client]")
{
  RecordingExecutor executor;
  mcp_http::StreamableHttpClient client(makeClientOptions(makeModernHeaderState()),
                                        [&executor](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return executor.execute(request); });

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "get_weather";
  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["location"] = "Seattle, WA";
  params["arguments"] = std::move(arguments);
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  meta["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);

  const auto result = client.send(makeRequest(1, "tools/call", std::move(params)));
  REQUIRE(result.statusCode == 200);

  REQUIRE(executor.requests.size() == 1);
  const mcp_http::ServerRequest &request = executor.requests.front();
  REQUIRE(findHeader(request.headers, "Mcp-Method") == std::optional<std::string>("tools/call"));
  REQUIRE(findHeader(request.headers, "Mcp-Name") == std::optional<std::string>("get_weather"));
  REQUIRE(findHeader(request.headers, "MCP-Protocol-Version") == std::optional<std::string>("2026-07-28"));
}

TEST_CASE("Modern client POST encodes unsafe Mcp-Name values", "[transport][http][headers][client]")
{
  RecordingExecutor executor;
  mcp_http::StreamableHttpClient client(makeClientOptions(makeModernHeaderState()),
                                        [&executor](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return executor.execute(request); });

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "Hello, 世界";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  meta["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);

  const auto result = client.send(makeRequest(2, "tools/call", std::move(params)));
  REQUIRE(result.statusCode == 200);
  REQUIRE(findHeader(executor.requests.front().headers, "Mcp-Name") == std::optional<std::string>("=?base64?SGVsbG8sIOS4lueVjA==?="));
}

TEST_CASE("Modern client POST merges Mcp-Param headers from the annotation provider", "[transport][http][headers][client]")
{
  RecordingExecutor executor;
  mcp_http::StreamableHttpClientOptions options = makeClientOptions(makeModernHeaderState());
  options.headerAnnotationProvider = [](const mcp::jsonrpc::Message &) -> mcp_http::HeaderList
  {
    mcp_http::HeaderList headers;
    mcp_http::setHeader(headers, "Mcp-Param-Region", "us-west1");
    mcp_http::setHeader(headers, "Mcp-Param-Count", "42");
    return headers;
  };
  mcp_http::StreamableHttpClient client(std::move(options), [&executor](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return executor.execute(request); });

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "execute_sql";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  meta["io.modelcontextprotocol/clientCapabilities"] = mcp::jsonrpc::JsonValue::object();
  params["_meta"] = std::move(meta);

  const auto result = client.send(makeRequest(3, "tools/call", std::move(params)));
  REQUIRE(result.statusCode == 200);
  REQUIRE(findHeader(executor.requests.front().headers, "Mcp-Param-Region") == std::optional<std::string>("us-west1"));
  REQUIRE(findHeader(executor.requests.front().headers, "Mcp-Param-Count") == std::optional<std::string>("42"));
}

TEST_CASE("Legacy client POST omits routing headers", "[transport][http][headers][client]")
{
  // No negotiated version: pre-initialize legacy behavior.
  {
    RecordingExecutor executor;
    mcp_http::StreamableHttpClient client(makeClientOptions(std::make_shared<mcp_http::SharedHeaderState>()),
                                          [&executor](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return executor.execute(request); });

    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "legacy-tool";
    const auto result = client.send(makeRequest(1, "tools/call", std::move(params)));
    REQUIRE(result.statusCode == 200);
    REQUIRE_FALSE(findHeader(executor.requests.front().headers, "Mcp-Method").has_value());
    REQUIRE_FALSE(findHeader(executor.requests.front().headers, "Mcp-Name").has_value());
    REQUIRE_FALSE(findHeader(executor.requests.front().headers, "MCP-Protocol-Version").has_value());
  }

  // Negotiated 2025-11-25: protocol version header only, no routing headers.
  {
    RecordingExecutor executor;
    auto headerState = std::make_shared<mcp_http::SharedHeaderState>();
    const bool captured = headerState->captureFromInitializeResponse("legacy-session", "2025-11-25");
    REQUIRE(captured);
    mcp_http::StreamableHttpClient client(makeClientOptions(std::move(headerState)),
                                          [&executor](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse { return executor.execute(request); });

    mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
    params["name"] = "legacy-tool";
    const auto result = client.send(makeRequest(2, "tools/call", std::move(params)));
    REQUIRE(result.statusCode == 200);
    REQUIRE_FALSE(findHeader(executor.requests.front().headers, "Mcp-Method").has_value());
    REQUIRE_FALSE(findHeader(executor.requests.front().headers, "Mcp-Name").has_value());
    REQUIRE(findHeader(executor.requests.front().headers, "MCP-Protocol-Version") == std::optional<std::string>("2025-11-25"));
  }
}

TEST_CASE("validateRoutingHeaders rejects duplicate MCP-Protocol-Version, Mcp-Method, Mcp-Name, and Mcp-Param headers", "[transport][http][headers][validation][F1-N-433]")
{
  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["name"] = "get_weather";
  mcp::jsonrpc::JsonValue meta = mcp::jsonrpc::JsonValue::object();
  meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
  params["_meta"] = std::move(meta);
  const mcp::jsonrpc::Message toolCall = makeRequest(1, "tools/call", std::move(params));

  SECTION("duplicate MCP-Protocol-Version headers with differing or identical values")
  {
    mcp_http::HeaderList differing;
    differing.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    differing.push_back(mcp_http::Header {"mcp-protocol-version", "2025-11-25"});
    differing.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    differing.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    const std::optional<std::string> violation = mcp_http::validateRoutingHeaders(differing, toolCall);
    REQUIRE(violation.has_value());
    REQUIRE(violation->find("MCP-Protocol-Version") != std::string::npos);

    mcp_http::HeaderList identical;
    identical.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    identical.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    identical.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    identical.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    REQUIRE(mcp_http::validateRoutingHeaders(identical, toolCall).has_value());
  }

  SECTION("comma-joined MCP-Protocol-Version in one field line")
  {
    const mcp::jsonrpc::Message noMeta = makeRequest(2, "ping");
    mcp_http::HeaderList folded;
    folded.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28, 2025-11-25"});
    folded.push_back(mcp_http::Header {"Mcp-Method", "ping"});
    REQUIRE(mcp_http::validateRoutingHeaders(folded, noMeta).has_value());

    mcp_http::HeaderList foldedSame;
    foldedSame.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28, 2026-07-28"});
    foldedSame.push_back(mcp_http::Header {"Mcp-Method", "ping"});
    REQUIRE(mcp_http::validateRoutingHeaders(foldedSame, noMeta).has_value());
  }

  SECTION("duplicate or comma-joined Mcp-Method header")
  {
    mcp_http::HeaderList differing;
    differing.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    differing.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    differing.push_back(mcp_http::Header {"mcp-method", "resources/read"});
    differing.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    REQUIRE(mcp_http::validateRoutingHeaders(differing, toolCall).has_value());

    mcp_http::HeaderList identical;
    identical.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    identical.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    identical.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    identical.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    REQUIRE(mcp_http::validateRoutingHeaders(identical, toolCall).has_value());

    const mcp::jsonrpc::Message commaMethod = makeRequest(3, "tools/call, resources/read");
    mcp_http::HeaderList foldedMethod;
    foldedMethod.push_back(mcp_http::Header {"Mcp-Method", "tools/call, resources/read"});
    REQUIRE(mcp_http::validateRoutingHeaders(foldedMethod, commaMethod).has_value());
  }

  SECTION("duplicate Mcp-Name header on named, non-named, and direct validation")
  {
    mcp_http::HeaderList namedDup;
    namedDup.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    namedDup.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    namedDup.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    namedDup.push_back(mcp_http::Header {"mcp-name", "evil_tool"});
    REQUIRE(mcp_http::validateRoutingHeaders(namedDup, toolCall).has_value());
    REQUIRE(mcp_http::validateMcpNameHeader(namedDup, "tools/call", "get_weather").has_value());

    mcp_http::HeaderList identicalName;
    identicalName.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    identicalName.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    identicalName.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    identicalName.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    REQUIRE(mcp_http::validateRoutingHeaders(identicalName, toolCall).has_value());

    const mcp::jsonrpc::Message listTools = makeRequest(4, "tools/list");
    mcp_http::HeaderList nonNamedDup;
    nonNamedDup.push_back(mcp_http::Header {"Mcp-Method", "tools/list"});
    nonNamedDup.push_back(mcp_http::Header {"Mcp-Name", "a"});
    nonNamedDup.push_back(mcp_http::Header {"Mcp-Name", "b"});
    REQUIRE(mcp_http::validateRoutingHeaders(nonNamedDup, listTools).has_value());

    mcp_http::HeaderList commaJoinedName;
    commaJoinedName.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    commaJoinedName.push_back(mcp_http::Header {"Mcp-Name", "get_weather, evil_tool"});
    REQUIRE(mcp_http::validateRoutingHeaders(commaJoinedName, toolCall).has_value());
  }

  SECTION("duplicate Mcp-Param-* header in syntax and body validation")
  {
    const mcp::jsonrpc::JsonValue schema = validSchema();
    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["region"] = "us-west1";
    arguments["count"] = 42;
    arguments["enabled"] = true;

    mcp_http::HeaderList dupParam;
    dupParam.push_back(mcp_http::Header {"MCP-Protocol-Version", "2026-07-28"});
    dupParam.push_back(mcp_http::Header {"Mcp-Method", "tools/call"});
    dupParam.push_back(mcp_http::Header {"Mcp-Name", "get_weather"});
    dupParam.push_back(mcp_http::Header {"Mcp-Param-Region", "us-west1"});
    dupParam.push_back(mcp_http::Header {"mcp-param-region", "eu-central1"});
    dupParam.push_back(mcp_http::Header {"Mcp-Param-Count", "42"});
    dupParam.push_back(mcp_http::Header {"Mcp-Param-Enabled", "true"});

    REQUIRE(mcp_http::validateRoutingHeaders(dupParam, toolCall).has_value());
    REQUIRE_FALSE(mcp_http::validateMcpParamHeadersAgainstBody(dupParam, schema, arguments).empty());

    mcp_http::HeaderList commaJoinedParam;
    commaJoinedParam.push_back(mcp_http::Header {"Mcp-Param-Region", "us-west1, eu-central1"});
    commaJoinedParam.push_back(mcp_http::Header {"Mcp-Param-Count", "42"});
    commaJoinedParam.push_back(mcp_http::Header {"Mcp-Param-Enabled", "true"});
    REQUIRE_FALSE(mcp_http::validateMcpParamHeadersAgainstBody(commaJoinedParam, schema, arguments).empty());
  }
}

TEST_CASE("validateRoutingHeaders and validateMcpParamHeadersAgainstBody accept single values containing literal commas", "[transport][http][headers][validation][F1-P-434]")
{
  mcp::jsonrpc::JsonValue readParams = mcp::jsonrpc::JsonValue::object();
  readParams["uri"] = "file:///projects/a,b.csv";
  const mcp::jsonrpc::Message readMessage = makeRequest(1, "resources/read", std::move(readParams));
  mcp_http::HeaderList readHeaders;
  mcp_http::setHeader(readHeaders, mcp_http::kHeaderMcpProtocolVersion, "2026-07-28");
  mcp_http::setHeader(readHeaders, mcp_http::kHeaderMcpMethod, "resources/read");
  mcp_http::setHeader(readHeaders, mcp_http::kHeaderMcpName, "file:///projects/a,b.csv");
  REQUIRE_FALSE(mcp_http::validateRoutingHeaders(readHeaders, readMessage).has_value());

  const mcp::jsonrpc::JsonValue schema = validSchema();
  mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
  arguments["region"] = "Seattle, WA";
  arguments["count"] = 42;
  arguments["enabled"] = true;

  mcp_http::HeaderList paramHeaders;
  mcp_http::setHeader(paramHeaders, "Mcp-Param-Region", "Seattle, WA");
  mcp_http::setHeader(paramHeaders, "Mcp-Param-Count", "42");
  mcp_http::setHeader(paramHeaders, "Mcp-Param-Enabled", "true");
  REQUIRE(mcp_http::validateMcpParamHeadersAgainstBody(paramHeaders, schema, arguments).empty());
}

TEST_CASE("validateServerRequest rejects duplicate and comma-joined MCP-Protocol-Version headers", "[transport][http][headers][validation][F1-N-752]")
{
  mcp_http::RequestValidationOptions options;
  options.supportedProtocolVersions = {"2025-06-18", "2025-11-25", "2026-07-28"};

  SECTION("differing duplicate MCP-Protocol-Version headers")
  {
    mcp_http::HeaderList headers;
    headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25"});
    headers.push_back(mcp_http::Header {"mcp-protocol-version", "2025-06-18"});

    const mcp_http::RequestValidationResult result = mcp_http::validateServerRequest(headers, options);
    REQUIRE_FALSE(result.accepted);
    REQUIRE(result.statusCode == 400);
    REQUIRE(result.effectiveProtocolVersion.empty());
  }

  SECTION("identical duplicate MCP-Protocol-Version headers")
  {
    mcp_http::HeaderList headers;
    headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25"});
    headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25"});

    const mcp_http::RequestValidationResult result = mcp_http::validateServerRequest(headers, options);
    REQUIRE_FALSE(result.accepted);
    REQUIRE(result.statusCode == 400);
    REQUIRE(result.effectiveProtocolVersion.empty());
  }

  SECTION("comma-joined MCP-Protocol-Version in one header line")
  {
    mcp_http::HeaderList headers;
    headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25, 2025-06-18"});

    const mcp_http::RequestValidationResult result = mcp_http::validateServerRequest(headers, options);
    REQUIRE_FALSE(result.accepted);
    REQUIRE(result.statusCode == 400);
    REQUIRE(result.effectiveProtocolVersion.empty());
  }

  SECTION("duplicate MCP-Protocol-Version is rejected even with an active session")
  {
    mcp_http::RequestValidationOptions sessionOptions = options;
    sessionOptions.sessionRequired = true;
    sessionOptions.sessionResolver = [](std::string_view) -> mcp_http::SessionResolution
    { return mcp_http::SessionResolution {mcp_http::SessionLookupState::kActive, std::string("2025-11-25")}; };

    mcp_http::HeaderList headers;
    headers.push_back(mcp_http::Header {"MCP-Session-Id", "session-123"});
    headers.push_back(mcp_http::Header {"MCP-Protocol-Version", "2025-11-25"});
    headers.push_back(mcp_http::Header {"mcp-protocol-version", "2026-07-28"});

    const mcp_http::RequestValidationResult result = mcp_http::validateServerRequest(headers, sessionOptions);
    REQUIRE_FALSE(result.accepted);
    REQUIRE(result.statusCode == 400);
    REQUIRE(result.effectiveProtocolVersion.empty());
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

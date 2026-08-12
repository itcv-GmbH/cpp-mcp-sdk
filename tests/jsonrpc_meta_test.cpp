#include <stdexcept>
#include <string>
#include <variant>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/jsonrpc/types.hpp>

// NOLINTBEGIN(readability-function-cognitive-complexity)

namespace
{

using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::SuccessResponse;
namespace meta = mcp::jsonrpc::meta;

constexpr std::string_view kValidTraceParent = "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-01";
constexpr std::string_view kValidTraceState = "congo=t61rcWkgMzE,rojo=00f067aa0ba902b7";
constexpr std::string_view kValidBaggage = "userId=Am%C3%A9lie,serverNode=DF%2028;prop1;prop2=value2";

auto containsText(const std::string &text, const std::string &needle) -> bool
{
  return text.find(needle) != std::string::npos;
}

auto asRequest(const Message &message) -> const Request &
{
  return std::get<Request>(message);
}

auto asNotification(const Message &message) -> const Notification &
{
  return std::get<Notification>(message);
}

auto asSuccessResponse(const Message &message) -> const SuccessResponse &
{
  return std::get<SuccessResponse>(message);
}

}  // namespace

TEST_CASE("Trace metadata round-trips through request codec unchanged", "[jsonrpc][meta][trace]")
{
  const std::string input = std::string(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"x","_meta":{)") + "\"traceparent\":\"" + std::string(kValidTraceParent)
    + "\",\"tracestate\":\"" + std::string(kValidTraceState) + "\",\"baggage\":\"" + std::string(kValidBaggage)
    + "\",\"com.example/custom\":{\"keep\":true},\"progressToken\":\"tok-1\"}}}";

  const Message parsed = mcp::jsonrpc::parseMessage(input);
  const Request &request = asRequest(parsed);

  const JsonValue *metaObject = meta::metaOf(request);
  REQUIRE(metaObject != nullptr);
  REQUIRE(metaObject->at("traceparent").as<std::string>() == kValidTraceParent);
  REQUIRE(metaObject->at("tracestate").as<std::string>() == kValidTraceState);
  REQUIRE(metaObject->at("baggage").as<std::string>() == kValidBaggage);
  REQUIRE(metaObject->at("com.example/custom").at("keep").as<bool>() == true);
  REQUIRE(metaObject->at("progressToken").as<std::string>() == "tok-1");

  const meta::TraceContext context = meta::extractTraceContext(*metaObject);
  REQUIRE(context.traceparent.has_value());
  REQUIRE(*context.traceparent == kValidTraceParent);
  REQUIRE(context.tracestate.has_value());
  REQUIRE(*context.tracestate == kValidTraceState);
  REQUIRE(context.baggage.has_value());
  REQUIRE(*context.baggage == kValidBaggage);

  const std::string encoded = mcp::jsonrpc::serializeMessage(parsed);
  REQUIRE(containsText(encoded, std::string(kValidTraceParent)));
  REQUIRE(containsText(encoded, std::string(kValidTraceState)));
  REQUIRE(containsText(encoded, std::string(kValidBaggage)));
  REQUIRE(containsText(encoded, "\"com.example/custom\""));
  REQUIRE(containsText(encoded, "\"progressToken\":\"tok-1\""));
}

TEST_CASE("Trace metadata round-trips through notification codec unchanged", "[jsonrpc][meta][trace]")
{
  const std::string input = std::string(R"({"jsonrpc":"2.0","method":"notifications/resources/updated","params":{"uri":"x://y","_meta":{)") + "\"traceparent\":\""
    + std::string(kValidTraceParent) + "\"}}}";

  const Message parsed = mcp::jsonrpc::parseMessage(input);
  const Notification &notification = asNotification(parsed);

  const JsonValue *metaObject = meta::metaOf(notification);
  REQUIRE(metaObject != nullptr);
  REQUIRE(metaObject->at("traceparent").as<std::string>() == kValidTraceParent);

  const std::string encoded = mcp::jsonrpc::serializeMessage(parsed);
  REQUIRE(containsText(encoded, std::string(kValidTraceParent)));
}

TEST_CASE("Trace metadata round-trips through success result codec unchanged", "[jsonrpc][meta][trace]")
{
  const std::string input = std::string(R"({"jsonrpc":"2.0","id":3,"result":{"content":[{"type":"text","text":"hi"}],"_meta":{)") + "\"traceparent\":\""
    + std::string(kValidTraceParent) + "\",\"tracestate\":\"" + std::string(kValidTraceState) + "\"}}}";

  const Message parsed = mcp::jsonrpc::parseMessage(input);
  const SuccessResponse &response = asSuccessResponse(parsed);

  const JsonValue *metaObject = meta::metaOf(response);
  REQUIRE(metaObject != nullptr);
  REQUIRE(metaObject->at("traceparent").as<std::string>() == kValidTraceParent);
  REQUIRE(metaObject->at("tracestate").as<std::string>() == kValidTraceState);

  const std::string encoded = mcp::jsonrpc::serializeMessage(parsed);
  REQUIRE(containsText(encoded, std::string(kValidTraceParent)));
  REQUIRE(containsText(encoded, std::string(kValidTraceState)));
}

TEST_CASE("mergeMeta preserves caller metadata while adding reserved keys", "[jsonrpc][meta][merge]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["traceparent"] = std::string(kValidTraceParent);
  metaObject["com.example/vendor"] = JsonValue::object();
  metaObject["com.example/vendor"]["a"] = 1;

  JsonValue additions = JsonValue::object();
  additions["io.modelcontextprotocol/serverInfo"] = JsonValue::object();
  additions["io.modelcontextprotocol/serverInfo"]["name"] = "test-server";
  additions["io.modelcontextprotocol/serverInfo"]["version"] = "1.0.0";
  additions["com.example/vendor"] = JsonValue::object();
  additions["com.example/vendor"]["b"] = 2;

  meta::mergeMeta(metaObject, additions);

  // Caller trace metadata survives.
  REQUIRE(metaObject.at("traceparent").as<std::string>() == kValidTraceParent);
  // Reserved additions present.
  REQUIRE(metaObject.at("io.modelcontextprotocol/serverInfo").at("name").as<std::string>() == "test-server");
  // Deep merge of nested objects.
  REQUIRE(metaObject.at("com.example/vendor").at("a").as<int>() == 1);
  REQUIRE(metaObject.at("com.example/vendor").at("b").as<int>() == 2);
}

TEST_CASE("mergeMeta base wins on conflicting scalar values", "[jsonrpc][meta][merge]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["com.example/flag"] = false;
  metaObject["traceparent"] = std::string(kValidTraceParent);

  JsonValue additions = JsonValue::object();
  additions["com.example/flag"] = true;
  additions["com.example/other"] = 42;

  meta::mergeMeta(metaObject, additions);

  REQUIRE(metaObject.at("com.example/flag").as<bool>() == false);
  REQUIRE(metaObject.at("com.example/other").as<int>() == 42);
  REQUIRE(metaObject.at("traceparent").as<std::string>() == kValidTraceParent);
}

TEST_CASE("mergeMeta move variant and setMetaKey", "[jsonrpc][meta][merge]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["traceparent"] = std::string(kValidTraceParent);

  JsonValue additions = JsonValue::object();
  additions["io.modelcontextprotocol/logLevel"] = "info";
  meta::mergeMeta(metaObject, std::move(additions));
  REQUIRE(metaObject.at("io.modelcontextprotocol/logLevel").as<std::string>() == "info");

  // setMetaKey inserts absent keys.
  meta::setMetaKey(metaObject, "io.modelcontextprotocol/subscriptionId", JsonValue(std::string("sub-1")));
  REQUIRE(metaObject.at("io.modelcontextprotocol/subscriptionId").as<std::string>() == "sub-1");
  // ... and preserves the caller trace metadata.
  REQUIRE(metaObject.at("traceparent").as<std::string>() == kValidTraceParent);

  // Conflicting scalar on setMetaKey keeps the existing value.
  meta::setMetaKey(metaObject, "io.modelcontextprotocol/subscriptionId", JsonValue(std::string("spoofed")));
  REQUIRE(metaObject.at("io.modelcontextprotocol/subscriptionId").as<std::string>() == "sub-1");
}

TEST_CASE("mergeMeta rejects non-object arguments", "[jsonrpc][meta][merge]")
{
  JsonValue notAnObject = JsonValue(std::string("scalar"));
  JsonValue object = JsonValue::object();
  REQUIRE_THROWS_AS(meta::mergeMeta(object, notAnObject), std::invalid_argument);
  REQUIRE_THROWS_AS(meta::mergeMeta(notAnObject, object), std::invalid_argument);
}

TEST_CASE("obtainMeta attaches _meta without disturbing other params", "[jsonrpc][meta][message]")
{
  Request request;
  request.method = "tools/call";
  request.id = std::int64_t {9};
  request.params = JsonValue::object();
  (*request.params)["name"] = "x";

  JsonValue &metaObject = meta::obtainMeta(request);
  REQUIRE(metaObject.is_object());
  metaObject["traceparent"] = std::string(kValidTraceParent);

  REQUIRE((*request.params).at("name").as<std::string>() == "x");

  const Message encoded = mcp::jsonrpc::parseMessage(mcp::jsonrpc::serializeMessage(Message(std::move(request))));
  const Request &parsed = asRequest(encoded);
  const JsonValue *parsedMeta = meta::metaOf(parsed);
  REQUIRE(parsedMeta != nullptr);
  REQUIRE(parsedMeta->at("traceparent").as<std::string>() == kValidTraceParent);
  REQUIRE(parsed.params->at("name").as<std::string>() == "x");
}

TEST_CASE("obtainMeta creates params when absent and throws on malformed shapes", "[jsonrpc][meta][message]")
{
  Request request;
  request.method = "ping";
  JsonValue &metaObject = meta::obtainMeta(request);
  metaObject["baggage"] = std::string(kValidBaggage);
  REQUIRE(request.params.has_value());
  REQUIRE(request.params->is_object());

  Notification notification;
  notification.method = "notifications/ping";
  JsonValue &notificationMeta = meta::obtainMeta(notification);
  notificationMeta["traceparent"] = std::string(kValidTraceParent);
  REQUIRE(notification.params.has_value());

  SuccessResponse response;
  response.id = std::int64_t {1};
  response.result = JsonValue::object();
  JsonValue &resultMeta = meta::obtainMeta(response);
  resultMeta["tracestate"] = std::string(kValidTraceState);
  REQUIRE(response.result.contains("_meta"));

  // Non-object params cannot carry _meta.
  Request malformed;
  malformed.params = JsonValue(std::string("not-an-object"));
  REQUIRE_THROWS_AS(meta::obtainMeta(malformed), std::invalid_argument);

  // Non-object result cannot carry _meta.
  SuccessResponse scalarResult;
  scalarResult.result = JsonValue(std::int64_t {42});
  REQUIRE_THROWS_AS(meta::obtainMeta(scalarResult), std::invalid_argument);
}

TEST_CASE("metaOf returns nullptr for absent or malformed metadata", "[jsonrpc][meta][message]")
{
  const Message plain = mcp::jsonrpc::parseMessage(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
  REQUIRE(meta::metaOf(asRequest(plain)) == nullptr);

  // Scalar params cannot be parsed through the method schema, so construct
  // the message shape directly.
  Request scalarParams;
  scalarParams.id = std::int64_t {1};
  scalarParams.method = "ping";
  scalarParams.params = JsonValue(std::int64_t {42});
  REQUIRE(meta::metaOf(scalarParams) == nullptr);

  // A directly-constructed request with non-object _meta (bypassing the
  // schema-validating parse) exposes no usable metadata.
  Request nonObjectMetaParams;
  nonObjectMetaParams.id = std::int64_t {1};
  nonObjectMetaParams.method = "ping";
  nonObjectMetaParams.params = JsonValue::object();
  (*nonObjectMetaParams.params)["_meta"] = "oops";
  REQUIRE(meta::metaOf(nonObjectMetaParams) == nullptr);

  // Non-object _meta is rejected at parse time by the pinned schema
  // (RequestParams._meta must be an object).
  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{"_meta":"oops"}})"), mcp::jsonrpc::MessageValidationError);
}

TEST_CASE("isValidMetaKey accepts spec-valid keys and rejects malformed ones", "[jsonrpc][meta][keys]")
{
  // Valid: bare names, prefixed keys, dotted/hyphened labels and names.
  REQUIRE(meta::isValidMetaKey("progressToken"));
  REQUIRE(meta::isValidMetaKey("traceparent"));
  REQUIRE(meta::isValidMetaKey("io.modelcontextprotocol/protocolVersion"));
  REQUIRE(meta::isValidMetaKey("dev.mcp/"));
  REQUIRE(meta::isValidMetaKey("com.example.mcp/key_name.with-dots"));
  REQUIRE(meta::isValidMetaKey("a1-b2.c3/d4_e5.f6"));

  // Invalid: empty, digit-leading labels, empty labels, bad name chars.
  REQUIRE_FALSE(meta::isValidMetaKey(""));
  REQUIRE_FALSE(meta::isValidMetaKey("9abc/"));
  REQUIRE_FALSE(meta::isValidMetaKey("com..example/key"));
  REQUIRE_FALSE(meta::isValidMetaKey("com.example-/key"));
  // A name after a valid prefix may begin with any alphanumeric (spec
  // basic/index.md, "_meta" Name rule).
  REQUIRE(meta::isValidMetaKey("prefix/9name"));
  REQUIRE_FALSE(meta::isValidMetaKey("prefix/name-"));
  REQUIRE_FALSE(meta::isValidMetaKey("prefix/name with space"));
  REQUIRE_FALSE(meta::isValidMetaKey("/"));
  // Bare dotted names are valid meta names (no prefix).
  REQUIRE(meta::isValidMetaKey("com.example"));
}

TEST_CASE("isValidTraceParent accepts valid values and rejects malformed ones", "[jsonrpc][meta][trace]")
{
  REQUIRE(meta::isValidTraceParent(kValidTraceParent));
  REQUIRE(meta::isValidTraceParent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00"));

  // Version ff is forbidden.
  REQUIRE_FALSE(meta::isValidTraceParent("ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"));
  // All-zero trace-id and parent-id are forbidden.
  REQUIRE_FALSE(meta::isValidTraceParent("00-00000000000000000000000000000000-00f067aa0ba902b7-01"));
  REQUIRE_FALSE(meta::isValidTraceParent("00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01"));
  // Wrong length.
  REQUIRE_FALSE(meta::isValidTraceParent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7"));
  // Uppercase hex is not HEXDIGLC.
  REQUIRE_FALSE(meta::isValidTraceParent("00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-01"));
  // Non-hex characters and missing dashes.
  REQUIRE_FALSE(meta::isValidTraceParent("00-4bf92f3577b34da6a3ce929d0e0e47g6-00f067aa0ba902b7-01"));
  REQUIRE_FALSE(meta::isValidTraceParent("00_4bf92f3577b34da6a3ce929d0e0e4736_00f067aa0ba902b7_01"));
}

TEST_CASE("isValidTraceState accepts REC-valid values and rejects malformed ones", "[jsonrpc][meta][trace]")
{
  // Simple keys, multi-tenant keys, OWS and empty members tolerated.
  REQUIRE(meta::isValidTraceState(kValidTraceState));
  REQUIRE(meta::isValidTraceState("congo=t61rcWkgMzE"));
  REQUIRE(meta::isValidTraceState("tenant@system=value"));
  REQUIRE(meta::isValidTraceState("congo=t61rcWkgMzE, rojo=00f067aa0ba902b7"));
  REQUIRE(meta::isValidTraceState("congo=t61rcWkgMzE,,"));
  REQUIRE(meta::isValidTraceState("key=value with spaces;allowed"));

  // Empty string and whitespace-only strings have no list-member.
  REQUIRE_FALSE(meta::isValidTraceState(""));
  REQUIRE_FALSE(meta::isValidTraceState("   "));
  // Missing '='.
  REQUIRE_FALSE(meta::isValidTraceState("congo"));
  // Key must start with a lowercase letter (simple-key = lcalpha ...).
  REQUIRE_FALSE(meta::isValidTraceState("9congo=t61rcWkgMzE"));
  REQUIRE_FALSE(meta::isValidTraceState("Congo=t61rcWkgMzE"));
  // Multi-tenant key: tenant-id starts letter/digit, system-id starts letter, sizes bounded.
  REQUIRE_FALSE(meta::isValidTraceState("@system=value"));
  REQUIRE_FALSE(meta::isValidTraceState("tenant@=value"));
  REQUIRE_FALSE(meta::isValidTraceState("tenant@system@extra=value"));
  // Value excludes comma and equals.
  REQUIRE_FALSE(meta::isValidTraceState("congo=val,ue"));
  REQUIRE_FALSE(meta::isValidTraceState("congo=val=ue"));
  // More than 32 members.
  {
    std::string manyMembers;
    for (int i = 0; i < 33; ++i)
    {
      if (i > 0)
      {
        manyMembers += ",";
      }
      manyMembers += "k" + std::to_string(i) + "=v";
    }
    REQUIRE_FALSE(meta::isValidTraceState(manyMembers));
  }
}

TEST_CASE("isValidBaggage accepts CR-valid values and rejects malformed ones", "[jsonrpc][meta][trace]")
{
  // Basic members, OWS, properties (key=value and bare keys), '=' in values.
  REQUIRE(meta::isValidBaggage(kValidBaggage));
  REQUIRE(meta::isValidBaggage("key1=value1;property1;property2, key2 = value2"));
  REQUIRE(meta::isValidBaggage("userId=Am%C3%A9lie,serverNode=DF%2028"));
  REQUIRE(meta::isValidBaggage("a=b=c"));
  REQUIRE(meta::isValidBaggage("key=value;prop=with=equals"));

  // The initial list-member is required; trailing separators are invalid.
  REQUIRE_FALSE(meta::isValidBaggage(""));
  REQUIRE_FALSE(meta::isValidBaggage("   "));
  REQUIRE_FALSE(meta::isValidBaggage("key=value,"));
  REQUIRE_FALSE(meta::isValidBaggage(",key=value"));

  // Backslash and DQUOTE are not baggage-octets; commas/semicolons delimit.
  REQUIRE_FALSE(meta::isValidBaggage("key=va\\lue"));
  REQUIRE_FALSE(meta::isValidBaggage("key=\"quoted\""));
  REQUIRE_FALSE(meta::isValidBaggage("key=value with space"));
  // Key must be an RFC 7230 token.
  REQUIRE_FALSE(meta::isValidBaggage("ke y=value"));
  REQUIRE_FALSE(meta::isValidBaggage("key value"));
  // Missing '=' between key and value.
  REQUIRE_FALSE(meta::isValidBaggage("key"));
  REQUIRE_FALSE(meta::isValidBaggage("key1=value1,,key2=value2"));
}

TEST_CASE("setTraceContext validates strictly and preserves unrelated keys", "[jsonrpc][meta][trace]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["com.example/extension"] = std::int64_t {1};

  meta::setTraceParent(metaObject, kValidTraceParent);
  meta::setTraceState(metaObject, kValidTraceState);
  meta::setBaggage(metaObject, kValidBaggage);
  REQUIRE(metaObject.at("traceparent").as<std::string>() == kValidTraceParent);
  REQUIRE(metaObject.at("tracestate").as<std::string>() == kValidTraceState);
  REQUIRE(metaObject.at("baggage").as<std::string>() == kValidBaggage);
  REQUIRE(metaObject.at("com.example/extension").as<std::int64_t>() == 1);

  // Malformed values are rejected and never written.
  JsonValue before = metaObject;
  REQUIRE_THROWS_AS(meta::setTraceParent(metaObject, "not-a-traceparent"), std::invalid_argument);
  REQUIRE_THROWS_AS(meta::setTraceState(metaObject, "bad key=value"), std::invalid_argument);
  REQUIRE_THROWS_AS(meta::setBaggage(metaObject, "bad key=value"), std::invalid_argument);
  REQUIRE(metaObject == before);

  // Non-object meta cannot carry trace context.
  JsonValue scalar = JsonValue(std::string("nope"));
  REQUIRE_THROWS_AS(meta::setTraceParent(scalar, kValidTraceParent), std::invalid_argument);
}

TEST_CASE("setTraceContext merges and clearTraceContext removes only trace keys", "[jsonrpc][meta][trace]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["progressToken"] = std::string("tok-9");
  metaObject["com.example/extension"] = std::int64_t {2};

  meta::TraceContext context;
  context.traceparent = std::string(kValidTraceParent);
  context.baggage = std::string(kValidBaggage);
  meta::setTraceContext(metaObject, context);

  // tracestate absent in context: existing value untouched (merge semantics).
  REQUIRE(metaObject.at("traceparent").as<std::string>() == kValidTraceParent);
  REQUIRE(metaObject.at("baggage").as<std::string>() == kValidBaggage);
  REQUIRE_FALSE(metaObject.contains("tracestate"));

  meta::clearTraceContext(metaObject);
  REQUIRE_FALSE(metaObject.contains("traceparent"));
  REQUIRE_FALSE(metaObject.contains("baggage"));
  REQUIRE_FALSE(metaObject.contains("tracestate"));
  REQUIRE(metaObject.at("progressToken").as<std::string>() == "tok-9");
  REQUIRE(metaObject.at("com.example/extension").as<std::int64_t>() == 2);
}

TEST_CASE("extractTraceContext is transparent to malformed and non-string values", "[jsonrpc][meta][trace]")
{
  JsonValue metaObject = JsonValue::object();
  metaObject["traceparent"] = std::string("garbage-but-preserved");
  metaObject["tracestate"] = std::int64_t {42};
  metaObject["baggage"] = std::string(kValidBaggage);

  const meta::TraceContext context = meta::extractTraceContext(metaObject);
  REQUIRE(context.traceparent.has_value());
  REQUIRE(*context.traceparent == "garbage-but-preserved");
  // Non-string values are treated as absent but never modified.
  REQUIRE_FALSE(context.tracestate.has_value());
  REQUIRE(context.baggage.has_value());

  // Non-object input yields an empty context.
  const meta::TraceContext empty = meta::extractTraceContext(JsonValue(std::int64_t {1}));
  REQUIRE_FALSE(empty.traceparent.has_value());
  REQUIRE_FALSE(empty.tracestate.has_value());
  REQUIRE_FALSE(empty.baggage.has_value());
}

// NOLINTEND(readability-function-cognitive-complexity)

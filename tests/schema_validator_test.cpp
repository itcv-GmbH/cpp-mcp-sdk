#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#  include <pthread.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/validator.hpp>

// NOLINTBEGIN(readability-function-cognitive-complexity)

namespace test_detail
{

auto containsText(const std::string &text, const std::string &needle) -> bool
{
  return std::search(text.begin(), text.end(), needle.begin(), needle.end()) != text.end();
}

/// The stack of the threads an SDK runtime validates peer messages on (the default thread
/// stack on macOS).
constexpr std::size_t kWorkerStackBytes = static_cast<std::size_t>(512U * 1024U);

/// Runs `work` on a new thread with a stack of `stackBytes` and waits for it; false when the
/// thread could not be started. Windows gives the thread its default stack (1 MiB).
auto runOnStack(std::size_t stackBytes, std::function<void()> work) -> bool
{
#if defined(_WIN32)
  static_cast<void>(stackBytes);
  std::thread worker(std::move(work));
  worker.join();
  return true;
#else
  pthread_attr_t attributes {};
  if (pthread_attr_init(&attributes) != 0)
  {
    return false;
  }
  pthread_t thread {};
  const auto start = [](void *argument) -> void *
  {
    (*static_cast<std::function<void()> *>(argument))();
    return nullptr;
  };
  const bool started = pthread_attr_setstacksize(&attributes, stackBytes) == 0 && pthread_create(&thread, &attributes, start, &work) == 0;
  static_cast<void>(pthread_attr_destroy(&attributes));
  return started && pthread_join(thread, nullptr) == 0;
#endif
}

/// `depth` arrays nested in one another around an empty array.
auto nestedArrays(std::size_t depth) -> mcp::schema::JsonValue
{
  mcp::schema::JsonValue value = mcp::schema::JsonValue::array();
  for (std::size_t level = 0; level < depth; ++level)
  {
    mcp::schema::JsonValue outer = mcp::schema::JsonValue::array();
    outer.push_back(std::move(value));
    value = std::move(outer);
  }
  return value;
}

/// A sampling/createMessage request whose params carry `metadata`.
auto samplingRequest(mcp::schema::JsonValue metadata) -> mcp::schema::JsonValue
{
  mcp::schema::JsonValue message = mcp::schema::JsonValue::parse(R"({"jsonrpc":"2.0","id":1,"method":"sampling/createMessage","params":{"messages":[],"maxTokens":5}})");
  message["params"]["metadata"] = std::move(metadata);
  return message;
}

}  // namespace test_detail

TEST_CASE("Schema validator accepts valid initialize request", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue initializeRequest = mcp::schema::JsonValue::parse(R"({
    "jsonrpc":"2.0",
    "id":1,
    "method":"initialize",
    "params":{
      "protocolVersion":"2025-11-25",
      "capabilities":{},
      "clientInfo":{
        "name":"test-client",
        "version":"1.0.0"
      }
    }
  })");

  const mcp::schema::ValidationResult result = validator.validateMcpMethodMessage(initializeRequest);
  REQUIRE(result.valid);
  REQUIRE(result.diagnostics.empty());
}

TEST_CASE("Schema validator reports structured diagnostics for invalid initialize request", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue invalidInitializeRequest = mcp::schema::JsonValue::parse(R"({
    "jsonrpc":"2.0",
    "id":1,
    "method":"initialize",
    "params":{
      "capabilities":{},
      "clientInfo":{
        "name":"test-client",
        "version":"1.0.0"
      }
    }
  })");

  const mcp::schema::ValidationResult result = validator.validateMcpMethodMessage(invalidInitializeRequest);
  REQUIRE_FALSE(result.valid);
  REQUIRE_FALSE(result.diagnostics.empty());
  REQUIRE_FALSE(result.diagnostics.front().message.empty());

  const std::string diagnostics = mcp::schema::formatDiagnostics(result);
  REQUIRE(test_detail::containsText(diagnostics, "instanceLocation"));
  REQUIRE(test_detail::containsText(diagnostics, "error"));
}

TEST_CASE("Tool schema validation defaults to JSON Schema 2020-12", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue toolSchema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{
      "name":{"type":"string"}
    },
    "required":["name"],
    "unevaluatedProperties":false
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(toolSchema, mcp::schema::ToolSchemaKind::kInput);
  REQUIRE(result.valid);
  REQUIRE(result.effectiveDialect == "https://json-schema.org/draft/2020-12/schema");
}

TEST_CASE("Tool schema validation handles unsupported dialect gracefully", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue toolSchema = mcp::schema::JsonValue::parse(R"({
    "$schema":"https://example.com/schema",
    "type":"object"
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(toolSchema, mcp::schema::ToolSchemaKind::kOutput);
  REQUIRE_FALSE(result.valid);
  REQUIRE_FALSE(result.diagnostics.empty());
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "Unsupported JSON Schema dialect"));
}

TEST_CASE("Tool schema validation rejects invalid schema objects", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue invalidToolSchema = mcp::schema::JsonValue::parse(R"({
    "type":42
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(invalidToolSchema, mcp::schema::ToolSchemaKind::kInput);
  REQUIRE_FALSE(result.valid);
  REQUIRE_FALSE(result.diagnostics.empty());
}

TEST_CASE("JSON-RPC parser applies MCP method-specific schema validation", "[schema][validator][jsonrpc]")
{
  const std::string invalidInitializeRequest = R"({
    "jsonrpc":"2.0",
    "id":1,
    "method":"initialize",
    "params":{
      "capabilities":{},
      "clientInfo":{
        "name":"test-client",
        "version":"1.0.0"
      }
    }
  })";

  REQUIRE_THROWS_AS(mcp::jsonrpc::parseMessage(invalidInitializeRequest), mcp::jsonrpc::MessageValidationError);

  try
  {
    (void)mcp::jsonrpc::parseMessage(invalidInitializeRequest);
    FAIL("Expected MessageValidationError for invalid initialize request");
  }
  catch (const mcp::jsonrpc::MessageValidationError &error)
  {
    REQUIRE(test_detail::containsText(error.what(), "MCP schema validation failed"));
    REQUIRE(test_detail::containsText(error.what(), "instanceLocation"));
  }
}

TEST_CASE("Schema validator metadata contains required fields", "[schema][validator][metadata]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::PinnedSchemaMetadata &metadata = validator.metadata();

  REQUIRE_FALSE(metadata.localPath.empty());
  REQUIRE_FALSE(metadata.sha256.empty());
  REQUIRE_FALSE(metadata.upstreamSchemaUrl.empty());
  REQUIRE_FALSE(metadata.upstreamRef.empty());
}

TEST_CASE("validateInstance succeeds for known definition with valid instance", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue validRequest = mcp::schema::JsonValue::parse(R"({
    "jsonrpc":"2.0",
    "id":1,
    "method":"test",
    "params":{}
  })");

  const mcp::schema::ValidationResult result = validator.validateInstance(validRequest, "JSONRPCRequest");
  REQUIRE(result.valid);
  REQUIRE(result.diagnostics.empty());
}

TEST_CASE("validateInstance fails for unknown definition with diagnostic", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue validRequest = mcp::schema::JsonValue::parse(R"({
    "jsonrpc":"2.0",
    "id":1,
    "method":"test"
  })");

  const mcp::schema::ValidationResult result = validator.validateInstance(validRequest, "UnknownDefinitionXYZ");
  REQUIRE_FALSE(result.valid);
  REQUIRE_FALSE(result.diagnostics.empty());
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "UnknownDefinitionXYZ"));
}

TEST_CASE("validateMcpMethodMessage handles unknown methods gracefully", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();

  SECTION("Unknown method with id validates as generic JSONRPCRequest")
  {
    const mcp::schema::JsonValue unknownMethodRequest = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "id":1,
      "method":"unknown/method",
      "params":{}
    })");

    const mcp::schema::ValidationResult result = validator.validateMcpMethodMessage(unknownMethodRequest);
    REQUIRE(result.valid);
    REQUIRE(result.diagnostics.empty());
  }

  SECTION("Unknown method without id validates as JSONRPCNotification")
  {
    const mcp::schema::JsonValue unknownMethodNotification = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "method":"unknown/notification",
      "params":{}
    })");

    const mcp::schema::ValidationResult result = validator.validateMcpMethodMessage(unknownMethodNotification);
    REQUIRE(result.valid);
    REQUIRE(result.diagnostics.empty());
  }

  SECTION("Unknown method with invalid type produces diagnostics")
  {
    const mcp::schema::JsonValue invalidUnknownMethod = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "method":123
    })");

    const mcp::schema::ValidationResult result = validator.validateMcpMethodMessage(invalidUnknownMethod);
    REQUIRE_FALSE(result.valid);
    REQUIRE_FALSE(result.diagnostics.empty());
  }
}

TEST_CASE("formatDiagnostics includes key fields for multiple diagnostics", "[schema][validator]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue invalidInstance = mcp::schema::JsonValue::parse(R"({
    "jsonrpc":"2.0",
    "id":"invalid-string-id",
    "method":123,
    "params":"not-an-object"
  })");

  const mcp::schema::ValidationResult result = validator.validateInstance(invalidInstance, "JSONRPCRequest");
  REQUIRE_FALSE(result.valid);
  REQUIRE(result.diagnostics.size() > 1);

  const std::string diagnostics = mcp::schema::formatDiagnostics(result);

  REQUIRE(test_detail::containsText(diagnostics, "instanceLocation"));
  REQUIRE(test_detail::containsText(diagnostics, "evaluationPath"));
  REQUIRE(test_detail::containsText(diagnostics, "schemaLocation"));
  REQUIRE(test_detail::containsText(diagnostics, "error"));

  const std::vector<std::string> diagnosticObjects = [&diagnostics]
  {
    std::vector<std::string> objects;
    std::size_t start = 0;
    std::size_t braceDepth = 0;
    std::size_t objectStart = std::string::npos;
    for (std::size_t i = 0; i < diagnostics.size(); ++i)
    {
      if (diagnostics[i] == '{')
      {
        if (braceDepth == 0)
        {
          objectStart = i;
        }
        ++braceDepth;
      }
      else if (diagnostics[i] == '}')
      {
        --braceDepth;
        if (braceDepth == 0 && objectStart != std::string::npos)
        {
          objects.emplace_back(diagnostics.substr(objectStart, i - objectStart + 1));
          objectStart = std::string::npos;
        }
      }
    }
    return objects;
  }();

  REQUIRE(diagnosticObjects.size() > 1);
}

TEST_CASE("Pinned schemas validate JSON data in messages to the JSON nesting limit on a worker thread's stack", "[schema][validator][depth]")
{
  // The 2026-07-28 schema types sampling metadata as JSONObject. The metadata value is at
  // depth 2 of the message, its member "nested" at depth 3, so `levels` further arrays reach
  // depth 3 + `levels`; kMaxJsonNestingDepth (1024) is the deepest the parser delivers.
  constexpr std::size_t kDeepestLevels = mcp::schema::kMaxJsonNestingDepth - 3;
  const auto messageWithNestedMetadata = [](std::size_t levels) -> mcp::schema::JsonValue
  {
    mcp::schema::JsonValue metadata = mcp::schema::JsonValue::object();
    metadata["nested"] = test_detail::nestedArrays(levels);
    return test_detail::samplingRequest(std::move(metadata));
  };
  const mcp::schema::JsonValue deepest = messageWithNestedMetadata(kDeepestLevels);
  const mcp::schema::JsonValue tooDeep = messageWithNestedMetadata(kDeepestLevels + 1);

  for (const std::string_view revision : {std::string_view("2025-11-25"), std::string_view("2026-07-28")})
  {
    DYNAMIC_SECTION(revision)
    {
      const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchemaForRevision(revision);
      mcp::schema::ValidationResult deepestResult;
      mcp::schema::ValidationResult tooDeepResult;
      REQUIRE(test_detail::runOnStack(test_detail::kWorkerStackBytes,
                                      [&]() -> void
                                      {
                                        deepestResult = validator.validateMcpMethodMessage(deepest);
                                        tooDeepResult = validator.validateMcpMethodMessage(tooDeep);
                                      }));
      INFO(mcp::schema::formatDiagnostics(deepestResult));
      REQUIRE(deepestResult.valid);
      REQUIRE_FALSE(tooDeepResult.valid);
      REQUIRE(test_detail::containsText(tooDeepResult.diagnostics.front().message, "Instance exceeds the maximum nesting depth of 1024"));
    }
  }

  SECTION("ext-tasks/2026-07-28")
  {
    const mcp::schema::Validator validator = mcp::schema::Validator::loadTasksExtensionSchema();
    mcp::schema::ValidationResult deepestResult;
    REQUIRE(
      test_detail::runOnStack(test_detail::kWorkerStackBytes, [&]() -> void { deepestResult = validator.validateInstance(deepest["params"], "CreateMessageRequestParams"); }));
    INFO(mcp::schema::formatDiagnostics(deepestResult));
    REQUIRE(deepestResult.valid);
  }
}

TEST_CASE("JSON-typed fields of the pinned schemas accept every JSON value schema.ts allows", "[schema][validator][revision]")
{
  // schema.ts defines JSONValue as string | number | boolean | null | JSONObject | JSONArray;
  // the vendored schema.json files narrow its leaves to string, integer and boolean.
  const auto params = [](std::string_view metadata) -> mcp::schema::JsonValue
  { return mcp::schema::JsonValue::parse(R"({"messages":[],"maxTokens":5,"metadata":)" + std::string(metadata) + "}"); };

  for (const std::string_view schema : {std::string_view("2026-07-28"), std::string_view("ext-tasks/2026-07-28")})
  {
    DYNAMIC_SECTION(schema)
    {
      const mcp::schema::Validator validator =
        schema == "2026-07-28" ? mcp::schema::Validator::loadPinnedMcpSchemaForRevision(schema) : mcp::schema::Validator::loadTasksExtensionSchema();
      CHECK(validator.validateInstance(params(R"({"temperature":0.7})"), "CreateMessageRequestParams").valid);
      CHECK(validator.validateInstance(params(R"({"stop":null,"nested":[1.5,null,{"inner":null}]})"), "CreateMessageRequestParams").valid);
      CHECK_FALSE(validator.validateInstance(params("5"), "CreateMessageRequestParams").valid);
      CHECK_FALSE(validator.validateInstance(params("[1]"), "CreateMessageRequestParams").valid);
      CHECK_FALSE(validator.validateInstance(params("null"), "CreateMessageRequestParams").valid);
    }
  }

  const mcp::schema::Validator modern = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2026-07-28");
  CHECK(modern.validateMcpMethodMessage(test_detail::samplingRequest(mcp::schema::JsonValue::parse(R"({"temperature":0.7})"))).valid);
}

// NOLINTEND(readability-function-cognitive-complexity)

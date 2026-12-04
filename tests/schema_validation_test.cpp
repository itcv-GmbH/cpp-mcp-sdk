#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <mcp/schema/schema_validation_options.hpp>
#include <mcp/schema/validator.hpp>

// NOLINTBEGIN(readability-function-cognitive-complexity)

namespace test_detail
{

auto containsText(const std::string &text, const std::string &needle) -> bool
{
  return std::search(text.begin(), text.end(), needle.begin(), needle.end()) != text.end();
}

auto modernOptions() -> mcp::schema::SchemaValidationOptions
{
  mcp::schema::SchemaValidationOptions options;
  options.mode = mcp::schema::ToolSchemaMode::kModern;
  return options;
}

}  // namespace test_detail

TEST_CASE("Tool schema mode dispatch follows the protocol revision", "[schema][validation][mode]")
{
  using mcp::schema::ToolSchemaMode;

  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("2024-11-05") == ToolSchemaMode::kLegacy);
  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("2025-03-26") == ToolSchemaMode::kLegacy);
  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("2025-11-25") == ToolSchemaMode::kLegacy);
  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("2026-07-28") == ToolSchemaMode::kModern);
  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("2027-01-01") == ToolSchemaMode::kModern);
  REQUIRE(mcp::schema::toolSchemaModeForProtocolVersion("") == ToolSchemaMode::kLegacy);
}

TEST_CASE("Modern tool schema validation accepts composed 2020-12 schemas", "[schema][validation][modern]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{
      "kind":{"type":"string"},
      "flag":true,
      "nested":{"$ref":"#/$defs/nested"}
    },
    "required":["kind"],
    "$defs":{
      "nested":{"type":"object","properties":{"value":{"type":"integer"}}}
    },
    "allOf":[{"required":["kind"]}],
    "anyOf":[{"properties":{"kind":{"const":"a"}}},{"properties":{"kind":{"const":"b"}}}],
    "oneOf":[{"required":["flag"]},{"properties":{"flag":{"const":false}},"required":["flag"]}],
    "not":{"type":"null"},
    "unevaluatedProperties":false
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
  REQUIRE(result.diagnostics.empty());
  REQUIRE(result.effectiveDialect == "https://json-schema.org/draft/2020-12/schema");
}

TEST_CASE("Modern tool input schema requires root type object", "[schema][validation][modern]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();

  SECTION("Array-root input schema is rejected")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "type":"array",
      "items":{"type":"string"}
    })");

    const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(test_detail::containsText(result.diagnostics.front().message, "requires root 'type' of 'object'"));
  }

  SECTION("Missing type is rejected")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "properties":{"name":{"type":"string"}}
    })");

    const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
    REQUIRE_FALSE(result.valid);
    REQUIRE(test_detail::containsText(result.diagnostics.front().message, "requires root 'type' of 'object'"));
  }
}

TEST_CASE("Modern output schema permits non-object roots", "[schema][validation][modern]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"array",
    "items":{"type":"string"}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kOutput, options);
  REQUIRE(result.valid);
}

TEST_CASE("Legacy mode keeps the strict object-root behavior", "[schema][validation][legacy]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();

  SECTION("Legacy output schema still requires an object root")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "type":"array",
      "items":{"type":"string"}
    })");

    const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kOutput);
    REQUIRE_FALSE(result.valid);
  }

  SECTION("Legacy input schema rejects boolean property subschemas")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "type":"object",
      "properties":{"flag":true}
    })");

    const mcp::schema::ValidationResult legacyResult = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput);
    REQUIRE_FALSE(legacyResult.valid);

    const mcp::schema::ValidationResult modernResult = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, test_detail::modernOptions());
    REQUIRE(modernResult.valid);
  }

  SECTION("Legacy external refs are rejected without a resolver")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "type":"object",
      "properties":{"count":{"$ref":"https://schemas.example/count.json"}}
    })");

    const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput);
    REQUIRE_FALSE(result.valid);
    REQUIRE(test_detail::containsText(result.diagnostics.front().message, "no schema resolver is configured"));
  }
}

TEST_CASE("External refs resolve through the supplied resolver", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.rootDocumentUri = "https://schemas.example/root.json";
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/count.json")
    {
      return mcp::schema::JsonValue::parse(R"({
        "$schema":"https://json-schema.org/draft/2020-12/schema",
        "type":"integer",
        "minimum":0
      })");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"count":{"$ref":"https://schemas.example/count.json"}},
    "required":["count"]
  })");

  const mcp::schema::ValidationResult toolResult = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(toolResult.valid);

  const mcp::schema::ValidationResult validInstance = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"count":5})"), options);
  REQUIRE(validInstance.valid);

  const mcp::schema::ValidationResult wrongType = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"count":"five"})"), options);
  REQUIRE_FALSE(wrongType.valid);

  const mcp::schema::ValidationResult belowMinimum = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"count":-1})"), options);
  REQUIRE_FALSE(belowMinimum.valid);
}

TEST_CASE("Nested external refs resolve through the resolver", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.rootDocumentUri = "https://schemas.example/root.json";
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/wrapper.json")
    {
      return mcp::schema::JsonValue::parse(R"({
        "type":"object",
        "properties":{"value":{"$ref":"https://schemas.example/leaf.json"}},
        "required":["value"]
      })");
    }
    if (documentUri == "https://schemas.example/leaf.json")
    {
      return mcp::schema::JsonValue::parse(R"({"type":"string"})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"payload":{"$ref":"https://schemas.example/wrapper.json"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);

  const mcp::schema::ValidationResult validInstance = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"payload":{"value":"ok"}})"), options);
  REQUIRE(validInstance.valid);

  const mcp::schema::ValidationResult invalidInstance = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"payload":{"value":42}})"), options);
  REQUIRE_FALSE(invalidInstance.valid);
}

TEST_CASE("External refs without a resolver fail predictably", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"count":{"$ref":"https://schemas.example/count.json"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "no schema resolver is configured"));
}

TEST_CASE("Resolver returning a non-schema document fails predictably", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  { return documentUri == "https://schemas.example/not-a-schema.json" ? mcp::schema::JsonValue::array() : mcp::schema::JsonValue::null(); };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"value":{"$ref":"https://schemas.example/not-a-schema.json"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "did not provide a schema document"));
}

TEST_CASE("Relative refs without a base URI fail predictably", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"value":{"$ref":"other.json"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "cannot be resolved without a base URI"));
}

TEST_CASE("Embedded $id resources resolve without the resolver", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{
      "a":{"$id":"https://schemas.example/embedded","type":"string"},
      "b":{"$ref":"https://schemas.example/embedded"}
    }
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
}

TEST_CASE("Ref-like keys in data do not confuse the schema walk", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  bool resolverCalled = false;
  options.resolver = [&resolverCalled](const std::string &) -> mcp::schema::JsonValue
  {
    resolverCalled = true;
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"$ref":{"type":"string"}},
    "const":{"$ref":"https://schemas.example/never.json"},
    "examples":[{"$ref":"https://schemas.example/never.json"}]
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
  REQUIRE_FALSE(resolverCalled);
}

TEST_CASE("Reference depth budget rejects deep external chains", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxRefDepth = 2;
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/a.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/b.json"})");
    }
    if (documentUri == "https://schemas.example/b.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/c.json"})");
    }
    if (documentUri == "https://schemas.example/c.json")
    {
      return mcp::schema::JsonValue::parse(R"({"type":"string"})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "$ref":"https://schemas.example/a.json"
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "exceeds the maximum depth"));
}

TEST_CASE("External reference cycles within the cycle budget remain valid", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/a.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/b.json"})");
    }
    if (documentUri == "https://schemas.example/b.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/a.json"})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "$ref":"https://schemas.example/a.json"
  })");

  // A single A <-> B back-edge is legal cross-document recursion and stays
  // within the default cycle budget.
  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
}

TEST_CASE("Reference cycle budget rejects cycle-heavy schemas", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxRefCycles = 0;
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/a.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/b.json"})");
    }
    if (documentUri == "https://schemas.example/b.json")
    {
      return mcp::schema::JsonValue::parse(R"({"$ref":"https://schemas.example/a.json"})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "$ref":"https://schemas.example/a.json"
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "cycle exceeds the maximum cycle budget"));
}

TEST_CASE("In-document self-recursion is not charged as a cycle", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxRefCycles = 0;

  // A tree-node schema recursing through "#" is legal 2020-12 and must not
  // consume the external-cycle budget.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{
      "value":{"type":"string"},
      "children":{"type":"array","items":{"$ref":"#"}}
    }
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
}

TEST_CASE("A document referencing its own URI is exempt from the cycle budget", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxRefCycles = 0;
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/node.json")
    {
      return mcp::schema::JsonValue::parse(R"({
        "type":"object",
        "properties":{"next":{"$ref":"https://schemas.example/node.json"}}
      })");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "$ref":"https://schemas.example/node.json"
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
}

TEST_CASE("Byte-size budget rejects oversized schemas", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxSchemaBytes = 64;

  const std::string longDescription(256, 'x');
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "description":")" + longDescription + R"("
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "maximum total size"));
}

TEST_CASE("Depth budget rejects deeply nested schemas", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxSchemaDepth = 4;

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "not":{"not":{"not":{"not":{"not":true}}}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kOutput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "maximum nesting depth"));
}

TEST_CASE("Subschema count budget rejects composition expansion", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxSubschemas = 2;

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"a":{"type":"string"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "maximum subschema count"));
}

TEST_CASE("Reference count budget rejects ref-heavy schemas", "[schema][validation][budget]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.budget.maxRefCount = 1;
  options.resolver = [](const std::string &) -> mcp::schema::JsonValue { return mcp::schema::JsonValue::parse(R"({"type":"string"})"); };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{
      "a":{"$ref":"https://schemas.example/a.json"},
      "b":{"$ref":"https://schemas.example/b.json"}
    }
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(result.diagnostics.front().message, "maximum $ref count"));
}

TEST_CASE("Malformed ref URIs fail with explicit diagnostics", "[schema][validation][refs]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"value":{"$ref":"http://[broken"}}
  })");

  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE_FALSE(result.valid);
  REQUIRE_FALSE(result.diagnostics.front().message.empty());
}

TEST_CASE("Legacy instance validation matches modern for plain object schemas", "[schema][validation][instance]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"name":{"type":"string"}},
    "required":["name"]
  })");

  const mcp::schema::ValidationResult validInstance = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"name":"ok"})"));
  REQUIRE(validInstance.valid);

  const mcp::schema::ValidationResult invalidInstance = validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"name":42})"));
  REQUIRE_FALSE(invalidInstance.valid);
  REQUIRE_FALSE(invalidInstance.diagnostics.empty());
}

TEST_CASE("Dual-era pinned schemas validate their respective protocol revisions", "[schema][validation][revision]")
{
  const mcp::schema::Validator legacyValidator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::Validator modernValidator = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2026-07-28");
  const mcp::schema::Validator legacyByRevision = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2025-11-25");

  SECTION("Legacy initialize validates against the legacy pinned schema")
  {
    const mcp::schema::JsonValue initializeRequest = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "id":1,
      "method":"initialize",
      "params":{
        "protocolVersion":"2025-11-25",
        "capabilities":{},
        "clientInfo":{"name":"test-client","version":"1.0.0"}
      }
    })");

    const mcp::schema::ValidationResult result = legacyValidator.validateMcpMethodMessage(initializeRequest);
    REQUIRE(result.valid);
    REQUIRE(result.diagnostics.empty());
  }

  SECTION("Modern server/discover validates against the modern pinned schema")
  {
    const mcp::schema::JsonValue discoverRequest = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "id":1,
      "method":"server/discover",
      "params":{
        "_meta":{
          "io.modelcontextprotocol/protocolVersion":"2026-07-28",
          "io.modelcontextprotocol/clientCapabilities":{}
        }
      }
    })");

    const mcp::schema::ValidationResult result = modernValidator.validateMcpMethodMessage(discoverRequest);
    REQUIRE(result.valid);
    REQUIRE(result.diagnostics.empty());
  }

  SECTION("Modern schema rejects requests missing the required request _meta")
  {
    const mcp::schema::JsonValue bareToolsList = mcp::schema::JsonValue::parse(R"({
      "jsonrpc":"2.0",
      "id":1,
      "method":"tools/list",
      "params":{}
    })");

    // The 2026-07-28 schema requires params._meta with protocolVersion and
    // clientCapabilities on every request; the legacy schema does not.
    const mcp::schema::ValidationResult modernResult = modernValidator.validateMcpMethodMessage(bareToolsList);
    REQUIRE_FALSE(modernResult.valid);

    const mcp::schema::ValidationResult legacyResult = legacyValidator.validateMcpMethodMessage(bareToolsList);
    REQUIRE(legacyResult.valid);
  }

  SECTION("Revision loader selects the legacy schema for pre-2026 revisions")
  {
    REQUIRE(legacyByRevision.metadata().upstreamRef == "2025-11-25");
  }
}

TEST_CASE("Modern pinned schema metadata matches the pinned mirror", "[schema][validation][revision]")
{
  const mcp::schema::Validator modernValidator = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2026-07-28");
  const mcp::schema::PinnedSchemaMetadata &metadata = modernValidator.metadata();

  REQUIRE(metadata.upstreamRef == "2026-07-28");
  REQUIRE(metadata.sha256 == "2e3a8972df2154523045cd33e388f8856b3505cbcd7d38d048f3cd3cf6c5d937");
  REQUIRE(metadata.localPath.find("mcp-spec-2026-07-28/schema/schema.json") != std::string::npos);
  REQUIRE(metadata.upstreamSchemaUrl.find("2026-07-28") != std::string::npos);
}

TEST_CASE("Pinned schema upstream URLs name a commit, not a branch", "[schema][validation][revision]")
{
  // A branch URL stops describing the embedded copy as soon as upstream edits the file.
  const std::string modernUrl = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2026-07-28").metadata().upstreamSchemaUrl;
  const std::string legacyUrl = mcp::schema::Validator::loadPinnedMcpSchemaForRevision("2025-11-25").metadata().upstreamSchemaUrl;

  REQUIRE(modernUrl.find("/d1671b88867e0a533e684deadcda3d3db8a41bfa/schema/2026-07-28/schema.json") != std::string::npos);
  REQUIRE(legacyUrl.find("/c4c367f9f58296a7053f5c78a52fd02bfbb56a49/schema/2025-11-25/schema.json") != std::string::npos);
  REQUIRE(modernUrl.find("/main/") == std::string::npos);
  REQUIRE(legacyUrl.find("/main/") == std::string::npos);
}

TEST_CASE("Legacy pinned schema carries the upstream corrections to Task.ttl and NumberSchema", "[schema][validation][revision]")
{
  const mcp::schema::Validator legacyValidator = mcp::schema::Validator::loadPinnedMcpSchema();
  REQUIRE(legacyValidator.metadata().sha256 == "268a5f82ba70fd7e4b6dc4aa1e64f116f74b4d0edcb69dc046829c79dd4e97e7");

  // A task without a time limit: `ttl` is required and may be null.
  const mcp::schema::JsonValue unlimitedTask =
    mcp::schema::JsonValue::parse(R"({"taskId":"task-1","status":"working","createdAt":"2026-01-01T00:00:00Z","lastUpdatedAt":"2026-01-01T00:00:00Z","ttl":null})");
  REQUIRE(legacyValidator.validateInstance(unlimitedTask, "Task").valid);

  const mcp::schema::JsonValue textTtlTask =
    mcp::schema::JsonValue::parse(R"({"taskId":"task-1","status":"working","createdAt":"2026-01-01T00:00:00Z","lastUpdatedAt":"2026-01-01T00:00:00Z","ttl":"never"})");
  REQUIRE_FALSE(legacyValidator.validateInstance(textTtlTask, "Task").valid);

  // Bounds and default of a number field are numbers, not only integers.
  const mcp::schema::JsonValue fractionalBounds = mcp::schema::JsonValue::parse(R"({"type":"number","minimum":0.5,"maximum":99.5,"default":1.25})");
  REQUIRE(legacyValidator.validateInstance(fractionalBounds, "NumberSchema").valid);

  const mcp::schema::JsonValue textBound = mcp::schema::JsonValue::parse(R"({"type":"number","minimum":"low"})");
  REQUIRE_FALSE(legacyValidator.validateInstance(textBound, "NumberSchema").valid);
}

// NOLINTEND(readability-function-cognitive-complexity)

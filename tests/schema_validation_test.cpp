#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  define MCP_SCHEMA_TEST_CHECKS_IN_PROCESS 1
#elif defined(__APPLE__)
// libSystem's fork handlers allocate in the child while a lock of AddressSanitizer's
// allocation stack depot may still be held for the parent's thread, which crashes the child.
#  if defined(__has_feature)
#    if __has_feature(address_sanitizer)
#      define MCP_SCHEMA_TEST_CHECKS_IN_PROCESS 1
#    endif
#  endif
#  if defined(__SANITIZE_ADDRESS__) && !defined(MCP_SCHEMA_TEST_CHECKS_IN_PROCESS)
#    define MCP_SCHEMA_TEST_CHECKS_IN_PROCESS 1
#  endif
#endif

#if !defined(_WIN32)
#  include <pthread.h>
#endif
#if !defined(MCP_SCHEMA_TEST_CHECKS_IN_PROCESS)
#  include <sys/wait.h>
#  include <unistd.h>
#endif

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

auto firstMessage(const mcp::schema::ValidationResult &result) -> std::string
{
  return result.diagnostics.empty() ? std::string {} : result.diagnostics.front().message;
}

/// The stack of the threads an SDK runtime validates peer messages on (the default thread
/// stack on macOS); an evaluation that recursed without a bound overflows it at once.
/// GCC's AddressSanitizer pads every frame with red zones that the compiler does not share
/// between scopes, so an instrumented evaluation at the depth limit needs several times the
/// stack of a shipped build; that lane gets the room and still ends an unbounded recursion.
#if defined(__GNUC__) && !defined(__clang__) && defined(__SANITIZE_ADDRESS__)
constexpr std::size_t kWorkerStackBytes = static_cast<std::size_t>(4U * 512U * 1024U);
#else
constexpr std::size_t kWorkerStackBytes = static_cast<std::size_t>(512U * 1024U);
#endif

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

/// Runs `check` on a kWorkerStackBytes thread of a child process, so a check that overflows the
/// stack ends the child instead of the test. Returns how the child ended: empty when `check`
/// returned true. Windows, and Apple platforms under AddressSanitizer, run the check in this
/// process.
auto endingInChildProcess(const std::function<bool()> &check) -> std::string
{
#if defined(MCP_SCHEMA_TEST_CHECKS_IN_PROCESS)
  bool passed = false;
  const bool ran = runOnStack(kWorkerStackBytes, [&]() -> void { passed = check(); });
  return ran && passed ? std::string {} : std::string("the check failed");
#else
  const pid_t child = ::fork();
  if (child == 0)
  {
    bool passed = false;
    const bool ran = runOnStack(kWorkerStackBytes, [&]() -> void { passed = check(); });
    ::_exit(ran && passed ? 0 : 1);
  }
  if (child < 0)
  {
    return "fork failed";
  }
  int status = 0;
  if (::waitpid(child, &status, 0) != child)
  {
    return "waitpid failed";
  }
  if (WIFSIGNALED(status))
  {
    return "the child process ended with signal " + std::to_string(WTERMSIG(status));
  }
  return WEXITSTATUS(status) == 0 ? std::string {} : "the child process exited with status " + std::to_string(WEXITSTATUS(status));
#endif
}

/// Whether validating `instance` against `schema` returned a refusal with a diagnostic.
auto refused(const std::string &schema, const std::string &instance, const mcp::schema::SchemaValidationOptions &options = {}) -> bool
{
  const mcp::schema::ValidationResult result =
    mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(schema), mcp::schema::JsonValue::parse(instance), options);
  return !result.valid && !firstMessage(result).empty();
}

/// Whether every entry point a peer's schema reaches refuses `schema`: instance validation in
/// both modes, and tool schema registration as a legacy input and a modern output schema.
auto refusedEverywhere(const std::string &schema, const std::string &instance) -> bool
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue schemaJson = mcp::schema::JsonValue::parse(schema);
  return refused(schema, instance) && refused(schema, instance, modernOptions()) && !validator.validateToolSchema(schemaJson, mcp::schema::ToolSchemaKind::kInput).valid
    && !validator.validateToolSchema(schemaJson, mcp::schema::ToolSchemaKind::kOutput, modernOptions()).valid;
}

/// The JSON-value instance of `levels` nested arrays and objects, alternating, around 1.
auto alternatingNesting(std::size_t levels) -> mcp::schema::JsonValue
{
  mcp::schema::JsonValue value(1);
  for (std::size_t level = 0; level < levels; ++level)
  {
    mcp::schema::JsonValue outer;
    if (level % 2 == 0)
    {
      outer = mcp::schema::JsonValue::array();
      outer.push_back(std::move(value));
    }
    else
    {
      outer = mcp::schema::JsonValue::object();
      outer["k"] = std::move(value);
    }
    value = std::move(outer);
  }
  return value;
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
      return mcp::schema::JsonValue::parse(R"({"properties":{"next":{"$ref":"https://schemas.example/b.json"}}})");
    }
    if (documentUri == "https://schemas.example/b.json")
    {
      return mcp::schema::JsonValue::parse(R"({"properties":{"next":{"$ref":"https://schemas.example/a.json"}}})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "$ref":"https://schemas.example/a.json"
  })");

  // A single A <-> B back-edge that descends into the instance is legal
  // cross-document recursion and stays within the default cycle budget.
  const mcp::schema::ValidationResult result = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, options);
  REQUIRE(result.valid);
  REQUIRE(validator.validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"next":{"next":{"next":{}}}})"), options).valid);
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
      return mcp::schema::JsonValue::parse(R"({"properties":{"next":{"$ref":"https://schemas.example/b.json"}}})");
    }
    if (documentUri == "https://schemas.example/b.json")
    {
      return mcp::schema::JsonValue::parse(R"({"properties":{"next":{"$ref":"https://schemas.example/a.json"}}})");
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

TEST_CASE("A reference that applies itself to the same instance location is refused", "[schema][validation][cycles]")
{
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"a":{"$ref":"#/properties/a"}}})");

  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"a":1})"));
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "reference cycle at '#/properties/a'"));

  REQUIRE_FALSE(validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput).valid);
  REQUIRE_FALSE(validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, test_detail::modernOptions()).valid);
}

TEST_CASE("Reference cycles that consume no instance are refused in every reference form", "[schema][validation][cycles]")
{
  struct CycleCase
  {
    std::string_view name;
    std::string_view schema;
  };

  const std::array<CycleCase, 11> cases {
    {
      {"root self reference", R"({"$ref":"#"})"},
      {"two references through $defs", R"({"$defs":{"a":{"$ref":"#/$defs/b"},"b":{"$ref":"#/$defs/a"}},"$ref":"#/$defs/a"})"},
      {"in-place applicators", R"({"$defs":{"a":{"anyOf":[{"type":"string"},{"not":{"not":{"$ref":"#/$defs/a"}}}]}},"$ref":"#/$defs/a"})"},
      {"conditional", R"({"if":{"$ref":"#"}})"},
      {"dependent schemas", R"({"dependentSchemas":{"a":{"$ref":"#"}}})"},
      {"$id",
       R"({"$defs":{"a":{"$id":"https://schemas.example/a","$ref":"https://schemas.example/b"},"b":{"$id":"https://schemas.example/b","allOf":[{"$ref":"https://schemas.example/a"}]}},"$ref":"https://schemas.example/a"})"},
      {"$anchor", R"({"$defs":{"a":{"$anchor":"first","$ref":"#second"},"b":{"$anchor":"second","oneOf":[{"$ref":"#first"}]}},"$ref":"#first"})"},
      {"$dynamicRef", R"({"$dynamicAnchor":"node","anyOf":[{"$dynamicRef":"#node"}]})"},
      {"$recursiveRef", R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$recursiveAnchor":true,"allOf":[{"$recursiveRef":"#"}]})"},
      {"draft-07 definitions",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"a":{"$ref":"#/definitions/b"},"b":{"$ref":"#/definitions/a"}},"$ref":"#/definitions/a"})"},
      // Draft 7 compiles the definitions beside a "$ref" under the enclosing schema's URIs.
      {"draft-07 definitions beside $ref",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"p":{"$ref":"#/definitions/loop","definitions":{"loop":{"$ref":"#/properties/p"}}}}})"},
    },
  };

  for (const CycleCase &cycle : cases)
  {
    DYNAMIC_SECTION(cycle.name)
    {
      const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(std::string(cycle.schema));
      const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"a":{"a":1},"p":1})"));
      REQUIRE_FALSE(result.valid);
      REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "reference cycle"));
    }
  }
}

TEST_CASE("Reference cycles across documents that consume no instance are refused", "[schema][validation][cycles]")
{
  mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
  options.rootDocumentUri = "https://schemas.example/root.json";
  options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
  {
    if (documentUri == "https://schemas.example/other.json")
    {
      return mcp::schema::JsonValue::parse(R"({"allOf":[{"$ref":"https://schemas.example/root.json"}]})");
    }
    return mcp::schema::JsonValue::null();
  };

  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"object","$ref":"https://schemas.example/other.json"})");
  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"a":1})"), options);
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "reference cycle"));
}

TEST_CASE("Draft-07 references cycling through unknown keywords are refused before they compile", "[schema][validation][cycles]")
{
  // jsoncons compiles the content of an unknown keyword when a reference names it, and
  // records it only once that compile finishes, so these references recurse while it compiles.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "$schema":"http://json-schema.org/draft-07/schema#",
    "definitions":{"group":{
      "first":{"properties":{"next":{"$ref":"#/definitions/group/second"}}},
      "second":{"properties":{"next":{"$ref":"#/definitions/group/first"}}}
    }},
    "properties":{"start":{"$ref":"#/definitions/group/first"}}
  })");

  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"start":{}})"));
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "cycle through the content of unknown keywords"));
}

TEST_CASE("A subschema that changes the dialect is refused", "[schema][validation][cycles]")
{
  // jsoncons identifies such a subschema by its parent's URI, so its "$ref" to the
  // document resolves to the subschema itself.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "$schema":"https://json-schema.org/draft/2020-12/schema",
    "$id":"https://schemas.example/root.json",
    "properties":{"x":{"$schema":"http://json-schema.org/draft-07/schema#","$ref":"https://schemas.example/root.json"}}
  })");

  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"x":1})"));
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "changing the dialect below a document root is not supported"));
}

TEST_CASE("Schemas that cycle through URIs jsoncons gives their subschemas are refused without overflowing the stack", "[schema][validation][cycles]")
{
  // Each schema cycles through a subschema jsoncons identifies other than by its location
  // and its "$id": a resource the compile's resolver served as a document, content of an
  // unknown keyword compiled under the URI that names it, an identifier with a fragment, a
  // member of "dependentSchemas", "dependencies" or "patternProperties" (identified by the
  // keyword alone), "items" beside "prefixItems" (identified as "additionalItems"), or the
  // anchor "$dynamicRef" finds through the dynamic anchor its target declares.
  struct BypassCase
  {
    std::string_view name;
    std::string_view schema;
    std::string_view instance;
  };

  const std::array<BypassCase, 18> cases {
    {
      {"draft-04 \"$id\", which draft 4 does not read", R"({"$schema":"http://json-schema.org/draft-04/schema#","$id":"http://e.x/r","$ref":"http://e.x/r"})", "1"},
      {"resource inside contentSchema, which is never compiled",
       R"({"type":"object","properties":{"p":{"$ref":"http://e.x/c"}},"contentSchema":{"$id":"http://e.x/c","$schema":"http://json-schema.org/draft-07/schema#","allOf":[{"$id":"#/x","$ref":"#/x"}]}})",
       R"({"p":1})"},
      {"draft-07 resource inside $defs, an unknown keyword",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"a":{"$ref":"http://e.x/d/a"}},"$defs":{"a":{"$id":"http://e.x/d/a","$ref":"a"}}})",
       R"({"a":1})"},
      {"unknown-keyword content compiled under the referencing URI, cycling while it compiles",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"S":{"$id":"http://e.x/d/B","x-defs":{"b":{"$ref":"#/definitions/S/x-defs/b"}}}},"properties":{"p":{"$ref":"#/definitions/S/x-defs/b"}}})",
       "1"},
      {"unknown-keyword content compiled under the referencing URI, cycling while it evaluates",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"S":{"$id":"http://e.x/d/B","x-defs":{"b":{"$ref":"#"}}}},"allOf":[{"$ref":"#/definitions/S/x-defs/b"}]})",
       "1"},
      {"\"const\" value inside unknown-keyword content", R"({"$schema":"http://json-schema.org/draft-07/schema#","x":{"const":{"$ref":"#/x/const"}},"$ref":"#/x/const"})", "1"},
      {"schema map inside unknown-keyword content compiled as a schema",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","x":{"properties":{"$ref":"#/x/properties"}},"$ref":"#/x/properties"})",
       "1"},
      {"draft-07 \"$id\" with a JSON pointer fragment", R"({"$schema":"http://json-schema.org/draft-07/schema#","$id":"#/x","$ref":"#/x"})", "1"},
      {"draft-06 \"$id\" with a JSON pointer fragment", R"({"$schema":"http://json-schema.org/draft-06/schema#","$id":"#/x","$ref":"#/x"})", "1"},
      {"draft-06 \"$id\" with a JSON pointer fragment named by a subschema", R"({"$schema":"http://json-schema.org/draft-06/schema#","$id":"#/x","not":{"$ref":"#/x"}})", "1"},
      {"draft-06 \"$id\" with a plain-name fragment in another document",
       R"({"$schema":"http://json-schema.org/draft-06/schema#","$id":"http://e.x/A#frag","$ref":"#/dependentSchemas/x~1y","dependentSchemas":{"x/y":{"$ref":"#/dependentSchemas/x~1y"}}})",
       "1"},
      {"dependentSchemas member named through the keyword", R"({"dependentSchemas":{"a":{"$ref":"#/dependentSchemas"}}})", R"({"a":1})"},
      {"draft-07 dependencies member named through the keyword",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","dependencies":{"a":{"$ref":"#/dependencies"}}})",
       R"({"a":1})"},
      {"patternProperties member named through the keyword", R"({"patternProperties":{"a":{"$ref":"#/patternProperties"}}})", R"({"a":1})"},
      {"subschema of a patternProperties member", R"({"patternProperties":{"a":{"not":{"$ref":"#/patternProperties/not"}}}})", R"({"a":1})"},
      {"items beside prefixItems, named as additionalItems", R"({"prefixItems":[true],"items":{"$ref":"#/additionalItems"}})", "[1,2]"},
      {"$dynamicRef reaching an $anchor of its target's dynamic anchor name",
       R"({"type":"object","$anchor":"node","$dynamicRef":"#meta","$defs":{"a":{"$anchor":"items","$ref":"#node"},"c":{"$anchor":"meta","$dynamicAnchor":"items"}}})",
       "{}"},
      // Found by tests/perf/schema_fuzz.cpp: draft 4 knows "contains" but never compiles it,
      // so nothing names "a" before "b" compiles at registration and compiles it on demand.
      {"draft-04 contains, which draft 4 knows and never compiles",
       R"({"$schema":"http://json-schema.org/draft-04/schema#","definitions":{"d":{"oneOf":[{"$ref":"#/definitions/d/x-defs/b"},{"contains":{"$ref":"#/definitions/d/x-defs/a"}}],"x-defs":{"a":{"$ref":"#/definitions/d/x-defs/a"},"b":{"not":{"$ref":"#/definitions/d/x-defs/a"}}}}}})",
       "1"},
    },
  };

  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  for (const BypassCase &bypass : cases)
  {
    DYNAMIC_SECTION(bypass.name)
    {
      const std::string schema(bypass.schema);
      const std::string instance(bypass.instance);
      const std::string ending = test_detail::endingInChildProcess(
        [&]() -> bool
        {
          const mcp::schema::JsonValue schemaJson = mcp::schema::JsonValue::parse(schema);
          return test_detail::refused(schema, instance) && test_detail::refused(schema, instance, test_detail::modernOptions())
            && !validator.validateToolSchema(schemaJson, mcp::schema::ToolSchemaKind::kInput).valid
            && !validator.validateToolSchema(schemaJson, mcp::schema::ToolSchemaKind::kOutput, test_detail::modernOptions()).valid;
        });
      INFO(schema);
      REQUIRE(ending == std::string {});
    }
  }
}

TEST_CASE("An external reference with a query is refused without overflowing the stack", "[schema][validation][cycles]")
{
  // jsoncons compiles the document it loads for "http://e.x/doc?x=1" under
  // "http://e.x/doc", where the references within it name its own unknown-keyword
  // content, which a compile follows without end; under its own URI they name another
  // document.
  const std::string ending = test_detail::endingInChildProcess(
    []() -> bool
    {
      mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
      options.resolver = [](const std::string &documentUri) -> mcp::schema::JsonValue
      {
        if (documentUri == "http://e.x/doc?x=1")
        {
          return mcp::schema::JsonValue::parse(R"({"$schema":"http://json-schema.org/draft-07/schema#","allOf":[{"$ref":"http://e.x/doc#/x-defs/b"}],
            "x-defs":{"a":{"$ref":"http://e.x/doc#/x-defs/a"},"b":{"not":{"$ref":"http://e.x/doc#/x-defs/a"}}}})");
        }
        return mcp::schema::JsonValue::parse(R"({"$schema":"http://json-schema.org/draft-07/schema#"})");
      };
      return test_detail::refused(R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"a":{"$ref":"http://e.x/doc?x=1"}}})", "{}", options);
    });
  REQUIRE(ending == std::string {});
}

TEST_CASE("Draft-07 references from unknown-keyword content of a schema with two base URIs still validate", "[schema][validation][cycles]")
{
  // The root is identified by jsoncons' default base URI and by its "$id"; "$defs" is an
  // unknown keyword in draft 7, whose content compiles under the URI that names it.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "$schema":"http://json-schema.org/draft-07/schema#",
    "$id":"https://schemas.example/list.json",
    "properties":{"head":{"$ref":"#/$defs/node"}},
    "$defs":{"node":{"type":"object","properties":{"next":{"$ref":"#/$defs/node"},"value":{"type":"integer"}}}}
  })");
  REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"head":{"value":1,"next":{"value":2}}})")).valid);
  REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"head":{"next":{"value":"two"}}})")).valid);
}

TEST_CASE("Identifiers and anchors that name more than one schema are refused", "[schema][validation][refs]")
{
  const auto firstMessageOf = [](std::string_view schema) -> std::string
  {
    return test_detail::firstMessage(mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(std::string(schema)), mcp::schema::JsonValue::object()));
  };

  CHECK(test_detail::containsText(firstMessageOf(R"({"$defs":{"a":{"$anchor":"x"},"b":{"$anchor":"x"}}})"), "identifies more than one schema"));
  CHECK(
    test_detail::containsText(firstMessageOf(R"({"$defs":{"a":{"$id":"https://schemas.example/a"},"b":{"$id":"https://schemas.example/a"}}})"), "identifies more than one schema"));
  CHECK(test_detail::containsText(firstMessageOf(R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"a":{"$id":"#x"},"b":{"$id":"#x"}}})"),
                                  "identifies more than one schema"));

  // One schema may carry an anchor and a dynamic anchor of the same name.
  CHECK(mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(R"({"$defs":{"a":{"$anchor":"x","$dynamicAnchor":"x"}}})"),
                                                              mcp::schema::JsonValue::object())
          .valid);
}

TEST_CASE("Analysing a schema's references takes bounded time however many anchors and references it repeats", "[schema][validation][budget]")
{
  const auto repeated = [](std::string_view element, std::size_t count) -> std::string
  {
    std::string joined;
    for (std::size_t index = 0; index < count; ++index)
    {
      joined += index == 0 ? "" : ",";
      joined += element;
    }
    return joined;
  };
  // Generous: these validations take milliseconds, while an analysis whose cost grows with
  // the square of the input takes seconds and gigabytes.
  constexpr std::chrono::seconds kBound {2};
  const auto timed = [](const std::string &schema, std::string_view instance, mcp::schema::ValidationResult &result) -> std::chrono::steady_clock::duration
  {
    const mcp::schema::JsonValue schemaJson = mcp::schema::JsonValue::parse(schema);
    const mcp::schema::JsonValue instanceJson = mcp::schema::JsonValue::parse(std::string(instance));
    const auto start = std::chrono::steady_clock::now();
    result = mcp::schema::Validator::validateInstanceAgainstSchema(schemaJson, instanceJson);
    return std::chrono::steady_clock::now() - start;
  };

  constexpr std::string_view kAnchoredReference = R"({"$anchor":"a","$ref":"#a"})";
  mcp::schema::ValidationResult result;

  // An unknown keyword is an annotation jsoncons never compiles, whatever it holds.
  for (const std::size_t count : {std::size_t {20000}, std::size_t {10000}})
  {
    INFO(count << " anchored references in an annotation");
    CHECK(timed(R"({"type":"object","x-junk":[)" + repeated(kAnchoredReference, count) + "]}", "{}", result) < kBound);
    CHECK(result.valid);
  }

  // So a reference to one of its anchors names nothing.
  CHECK(timed(R"({"type":"object","properties":{"p":{"$ref":"#a"}},"x-junk":[)" + repeated(kAnchoredReference, 5000) + "]}", R"({"p":1})", result) < kBound);
  CHECK_FALSE(result.valid);
  CHECK_FALSE(test_detail::firstMessage(result).empty());

  // At positions jsoncons compiles, the second schema with the anchor is refused.
  CHECK(timed(R"({"type":"object","allOf":[)" + repeated(kAnchoredReference, 1000) + "]}", "{}", result) < kBound);
  CHECK_FALSE(result.valid);
  CHECK(test_detail::containsText(test_detail::firstMessage(result), "identifies more than one schema"));

  // In draft 7, unknown-keyword content may compile; its references count against the budget.
  std::string members;
  for (std::size_t index = 0; index < 5000; ++index)
  {
    members += (index == 0 ? "\"k" : ",\"k") + std::to_string(index) + R"(":{"$ref":"#/x-junk/k)" + std::to_string((index + 1) % 5000) + "\"}";
  }
  CHECK(timed(R"({"$schema":"http://json-schema.org/draft-07/schema#","$ref":"#/x-junk/k0","x-junk":{)" + members + "}}", "1", result) < kBound);
  CHECK_FALSE(result.valid);
  CHECK(test_detail::containsText(test_detail::firstMessage(result), "maximum reference count of 1024"));
}

TEST_CASE("Recursive schemas that descend into the instance still validate", "[schema][validation][cycles]")
{
  SECTION("Tree node through properties and items")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "type":"object",
      "properties":{"value":{"type":"string"},"children":{"type":"array","items":{"$ref":"#"}}},
      "required":["value"]
    })");

    const mcp::schema::JsonValue tree =
      mcp::schema::JsonValue::parse(R"({"value":"root","children":[{"value":"a","children":[{"value":"a1"},{"value":"a2","children":[{"value":"a2x"}]}]},{"value":"b"}]})");
    REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, tree).valid);

    const mcp::schema::JsonValue badLeaf = mcp::schema::JsonValue::parse(R"({"value":"root","children":[{"value":"a","children":[{"value":7}]}]})");
    const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, badLeaf);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.diagnostics.front().instanceLocation == "/children/0/children/0/value");
  }

  SECTION("Linked list through $defs and $dynamicRef")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "$id":"https://schemas.example/list.json",
      "$dynamicAnchor":"node",
      "type":"object",
      "properties":{"next":{"$dynamicRef":"#node"},"value":{"$ref":"#/$defs/value"}},
      "$defs":{"value":{"type":"integer"}}
    })");
    REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"value":1,"next":{"value":2,"next":{"value":3}}})")).valid);
    REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"value":1,"next":{"value":"two"}})")).valid);
  }

  SECTION("Draft-07 definitions")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "$schema":"http://json-schema.org/draft-07/schema#",
      "definitions":{"node":{"type":"object","properties":{"next":{"$ref":"#/definitions/node"},"value":{"type":"integer"}}}},
      "$ref":"#/definitions/node"
    })");
    REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"value":1,"next":{"value":2,"next":{}}})")).valid);
    REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"next":{"value":"two"}})")).valid);
  }

  SECTION("Draft-07 recursion through $defs, which draft 7 compiles on demand")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
      "$schema":"http://json-schema.org/draft-07/schema#",
      "properties":{"head":{"$ref":"#/$defs/node"}},
      "$defs":{
        "node":{"type":"object","properties":{"next":{"$ref":"#/$defs/node"},"value":{"type":"integer"}}},
        "unused":{"properties":{"self":{"$ref":"#/$defs/unused"}}}
      }
    })");
    REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"head":{"value":1,"next":{"value":2}}})")).valid);
    REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"head":{"next":{"value":"two"}}})")).valid);
  }
}

TEST_CASE("Evaluation depth is bounded by the schema depth budget", "[schema][validation][depth]")
{
  // Each level of these arrays applies "items" and then "$ref": two nested
  // subschema applications per level.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"array","items":{"$ref":"#"}})");
  constexpr std::size_t kDeepestLevel = mcp::schema::kDefaultMaxSchemaDepth / 2;

  REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, test_detail::nestedArrays(kDeepestLevel)).valid);

  const mcp::schema::ValidationResult tooDeep = mcp::schema::Validator::validateInstanceAgainstSchema(schema, test_detail::nestedArrays(kDeepestLevel + 1));
  REQUIRE_FALSE(tooDeep.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(tooDeep), "deeper than the maximum depth of " + std::to_string(mcp::schema::kDefaultMaxSchemaDepth)));

  // A budget raises the limit for callers whose threads have the stack for it.
  mcp::schema::SchemaValidationOptions deeper;
  deeper.budget.maxSchemaDepth = 2 * mcp::schema::kDefaultMaxSchemaDepth;
  REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, test_detail::nestedArrays(kDeepestLevel + 1), deeper).valid);
}

TEST_CASE("Evaluation depth follows the instance path the recursion takes", "[schema][validation][depth]")
{
  // Only "tree" recurses; the depth of the unrelated "payload" does not count against it.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({
    "type":"object",
    "properties":{"tree":{"$ref":"#/$defs/node"},"payload":{}},
    "$defs":{"node":{"type":"array","items":{"$ref":"#/$defs/node"}}}
  })");

  mcp::schema::JsonValue instance = mcp::schema::JsonValue::object();
  instance["tree"] = test_detail::nestedArrays(3);
  instance["payload"] = test_detail::nestedArrays(500);
  REQUIRE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance).valid);

  instance["tree"] = test_detail::nestedArrays(500);
  const mcp::schema::ValidationResult tooDeep = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance);
  REQUIRE_FALSE(tooDeep.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(tooDeep), "deeper than the maximum depth"));
}

TEST_CASE("Reference chains deeper than the schema depth budget are refused", "[schema][validation][depth]")
{
  // A chain of references that each apply the next to the same instance location.
  std::string definitions;
  constexpr std::size_t kLinks = 2 * mcp::schema::kDefaultMaxSchemaDepth;
  for (std::size_t link = 0; link < kLinks; ++link)
  {
    definitions += "\"d" + std::to_string(link) + "\":{\"$ref\":\"#/$defs/d" + std::to_string(link + 1) + "\"},";
  }
  definitions += "\"d" + std::to_string(kLinks) + "\":true";
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse("{\"type\":\"object\",\"$defs\":{" + definitions + "},\"$ref\":\"#/$defs/d0\"}");

  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  const mcp::schema::ValidationResult registration = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, test_detail::modernOptions());
  REQUIRE_FALSE(registration.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(registration),
                                    "nest subschema applications deeper than the maximum depth of " + std::to_string(mcp::schema::kDefaultMaxSchemaDepth)));
  REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::object()).valid);
}

TEST_CASE("Instances and schemas nested beyond the parser's limit are refused without recursing", "[schema][validation][depth]")
{
  // Far deeper than any stack holds one frame per level for.
  constexpr std::size_t kFarTooDeep = 100000;
  const mcp::schema::JsonValue recursive = mcp::schema::JsonValue::parse(R"({"type":"array","items":{"$ref":"#"}})");
  const mcp::schema::ValidationResult deepInstance = mcp::schema::Validator::validateInstanceAgainstSchema(recursive, test_detail::nestedArrays(kFarTooDeep));
  REQUIRE_FALSE(deepInstance.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(deepInstance), "Instance exceeds the maximum nesting depth of 1024"));

  const mcp::schema::JsonValue unique = mcp::schema::JsonValue::parse(R"({"uniqueItems":true})");
  mcp::schema::JsonValue pair = mcp::schema::JsonValue::array();
  pair.push_back(test_detail::nestedArrays(kFarTooDeep));
  pair.push_back(test_detail::nestedArrays(kFarTooDeep));
  REQUIRE_FALSE(mcp::schema::Validator::validateInstanceAgainstSchema(unique, pair).valid);

  mcp::schema::JsonValue deepDefault = mcp::schema::JsonValue::object();
  deepDefault["default"] = test_detail::nestedArrays(kFarTooDeep);
  const mcp::schema::ValidationResult deepSchema = mcp::schema::Validator::validateInstanceAgainstSchema(deepDefault, mcp::schema::JsonValue::object());
  REQUIRE_FALSE(deepSchema.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(deepSchema), "Schema exceeds the maximum nesting depth of 128"));
}

TEST_CASE("A deep instance is refused on a thread with a worker thread's stack", "[schema][validation][depth]")
{
  // SDK worker threads run validations with the default thread stack (512 KiB on macOS),
  // which an unbounded evaluation of this instance overflows; the thread here gets that
  // stack on every POSIX platform.
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"array","items":{"$ref":"#"}})");
  const mcp::schema::JsonValue instance = test_detail::nestedArrays(1000);
  mcp::schema::ValidationResult result;
  REQUIRE(test_detail::runOnStack(test_detail::kWorkerStackBytes, [&]() -> void { result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance); }));
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "deeper than the maximum depth of " + std::to_string(mcp::schema::kDefaultMaxSchemaDepth)));
}

TEST_CASE("Malformed keyword values surface as diagnostics instead of exceptions", "[schema][validation][malformed]")
{
  SECTION("A non-array enum is refused when the schema is read")
  {
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"enum":3})");
    mcp::schema::ValidationResult result;
    REQUIRE_NOTHROW(result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue(1)));
    REQUIRE_FALSE(result.valid);
    REQUIRE(test_detail::firstMessage(result) == "JSON Schema 'enum' value must be an array.");

    const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
    const mcp::schema::JsonValue nested = mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"a":{"enum":"x"}}})");
    REQUIRE_FALSE(validator.validateToolSchema(nested, mcp::schema::ToolSchemaKind::kInput).valid);
  }

  SECTION("A non-array enum only evaluation reaches is reported by the evaluation")
  {
    // Draft 7 compiles the unknown keyword "choice" only because "$ref" names it.
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"$schema":"http://json-schema.org/draft-07/schema#","choice":{"enum":3},"$ref":"#/choice"})");
    mcp::schema::ValidationResult result;
    REQUIRE_NOTHROW(result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue(1)));
    REQUIRE_FALSE(result.valid);
    REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "Schema evaluation failed"));
  }
}

TEST_CASE("Member names with a percent-encoded octet are refused beside JSON pointer references without overflowing the stack", "[schema][validation][cycles]")
{
  // jsoncons registers a member under its name with the octet as it is, and a reference whose
  // fragment spells the octet the same way names it, while the reference graph decodes the
  // fragment: each of these cycles applies a member to its own instance location.
  struct PercentCase
  {
    std::string_view name;
    std::string_view schema;
    std::string_view instance;
  };

  const std::array<PercentCase, 6> cases {
    {
      {"$defs member", R"({"$defs":{"a%2Fb":{"$ref":"#/$defs/a%2Fb"}},"$ref":"#/$defs/a%2Fb"})", "1"},
      {"properties member", R"({"type":"object","properties":{"a%41":{"$ref":"#/properties/a%41"}}})", R"({"a%41":1})"},
      {"draft-07 definitions member",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"x%20y":{"allOf":[{"$ref":"#/definitions/x%20y"}]}},"properties":{"p":{"$ref":"#/definitions/x%20y"}}})",
       R"({"p":1})"},
      {"member with an encoded tilde", R"({"$defs":{"a%7E0b":{"not":{"$ref":"#/$defs/a%7E0b"}}},"$ref":"#/$defs/a%7E0b"})", "1"},
      {"dependentSchemas member", R"({"type":"object","dependentSchemas":{"%41":{"$ref":"#/dependentSchemas/%41"}}})", R"({"%41":1})"},
      {"draft-07 unknown-keyword content", R"({"$schema":"http://json-schema.org/draft-07/schema#","x":{"a%41":{"$ref":"#/x/a%41"}},"$ref":"#/x/a%41"})", "1"},
    },
  };

  for (const PercentCase &percent : cases)
  {
    DYNAMIC_SECTION(percent.name)
    {
      const std::string schema(percent.schema);
      const std::string instance(percent.instance);
      INFO(schema);
      REQUIRE(test_detail::endingInChildProcess([&]() -> bool { return test_detail::refusedEverywhere(schema, instance); }) == std::string {});
    }
  }

  // Without a reference that has a JSON pointer fragment the name identifies nothing.
  CHECK(mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"a%41":{"type":"string"}}})"),
                                                              mcp::schema::JsonValue::parse(R"({"a%41":"x"})"))
          .valid);
  const mcp::schema::ValidationResult withPointer = mcp::schema::Validator::validateInstanceAgainstSchema(
    mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"a%41":{"type":"string"},"b":{"$ref":"#/properties/b2"},"b2":true}})"), mcp::schema::JsonValue::object());
  CHECK(test_detail::containsText(test_detail::firstMessage(withPointer), "percent-encoded octet"));
}

TEST_CASE("Keywords of another JSON type than jsoncons reads them as are refused without overflowing the stack", "[schema][validation][malformed]")
{
  // jsoncons reads a reference 1 as "1" and a non-zero integer "$recursiveAnchor" as true,
  // where the reference graph saw no reference and no anchor.
  struct TypeCase
  {
    std::string_view name;
    std::string_view schema;
    std::string_view instance;
  };

  const std::array<TypeCase, 9> cases {
    {
      {"$dynamicRef number", R"({"$id":"http://e.x/1","$dynamicRef":1})", "1"},
      {"$dynamicRef boolean in anyOf", R"({"$id":"http://e.x/true","type":"object","anyOf":[{"$dynamicRef":true}]})", "{}"},
      {"$dynamicRef number beside a resource", R"({"$defs":{"z":{"$id":"0","allOf":[{"$ref":"https://jsoncons.com"}]}},"$dynamicRef":0})", "1"},
      {"$recursiveRef number", R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$id":"http://e.x/1","$recursiveRef":1})", "1"},
      {"$recursiveRef number in allOf", R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$id":"http://e.x/1","type":"object","allOf":[{"$recursiveRef":1}]})", "{}"},
      {"draft-07 $ref number in unknown-keyword content",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","$id":"http://e.x/1","x":{"$ref":1},"allOf":[{"$ref":"#/x"}]})",
       "1"},
      {"draft-07 $ref number named through another resource",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","$id":"http://e.x/","definitions":{"one":{"$id":"http://e.x/1","allOf":[{"$ref":"http://e.x/#/x"}]}},"x":{"$ref":1},"properties":{"p":{"$ref":"http://e.x/1"}}})",
       R"({"p":1})"},
      {"$recursiveAnchor integer",
       R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$recursiveAnchor":1,"$defs":{"t":{"$recursiveAnchor":true}},"$recursiveRef":"#/$defs/t"})",
       "1"},
      {"$recursiveAnchor integer beside a resource",
       R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$recursiveAnchor":1,"$defs":{"T":{"$id":"http://e.x/t","$recursiveAnchor":true,"type":"object"}},"allOf":[{"$recursiveRef":"http://e.x/t"}]})",
       "{}"},
    },
  };

  for (const TypeCase &typed : cases)
  {
    DYNAMIC_SECTION(typed.name)
    {
      const std::string schema(typed.schema);
      const std::string instance(typed.instance);
      INFO(schema);
      REQUIRE(test_detail::endingInChildProcess([&]() -> bool { return test_detail::refusedEverywhere(schema, instance); }) == std::string {});
    }
  }

  // The other keywords jsoncons converts or reads as another type.
  for (const std::string_view schema : {R"json({"pattern":["(a)"]})json",
                                        R"({"format":1})",
                                        R"({"uniqueItems":1})",
                                        R"({"required":[1]})",
                                        R"({"contains":true,"minContains":"1"})",
                                        R"({"dependentRequired":{"a":[1]}})",
                                        R"({"$schema":"http://json-schema.org/draft-07/schema#","dependencies":{"a":[1]}})",
                                        R"({"$schema":"http://json-schema.org/draft-04/schema#","maximum":1,"exclusiveMaximum":1})",
                                        R"({"$schema":"http://json-schema.org/draft-04/schema#","id":1})",
                                        R"({"$defs":{"a":{"$anchor":1}}})",
                                        R"({"$defs":{"a":{"$dynamicAnchor":1}}})",
                                        R"({"allOf":[{"$schema":1}]})"})
  {
    INFO(schema);
    const mcp::schema::ValidationResult result =
      mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(std::string(schema)), mcp::schema::JsonValue(1));
    CHECK_FALSE(result.valid);
    CHECK(test_detail::containsText(test_detail::firstMessage(result), "must be"));
  }
}

TEST_CASE("Referenced documents whose $schema spells the dialect otherwise compile without reloading themselves", "[schema][validation][refs]")
{
  // jsoncons compiles a document whose "$schema" differs from the dialect identifier byte for
  // byte with a factory of its own, which reloaded the document through the resolver for each
  // reference it could not resolve.
  struct DialectCase
  {
    std::string_view name;
    std::string_view schema;
    std::string_view document;
    bool valid = false;
  };

  const std::array<DialectCase, 4> cases {
    {
      {"2020-12 with a trailing #, unresolved anchor",
       R"({"type":"object","properties":{"a":{"$ref":"http://e.x/A"}}})",
       R"({"$schema":"https://json-schema.org/draft/2020-12/schema#","$ref":"#nope"})",
       false},
      {"draft-07 without the #, unresolved pointer",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"a":{"$ref":"http://e.x/A"}}})",
       R"({"$schema":"http://json-schema.org/draft-07/schema","properties":{"b":{"$ref":"#/definitions/missing"}}})",
       false},
      {"https draft-07, unresolved pointer",
       R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"a":{"$ref":"http://e.x/A"}}})",
       R"({"$schema":"https://json-schema.org/draft-07/schema","properties":{"b":{"$ref":"#/definitions/missing"}}})",
       false},
      {"2020-12 with a trailing #, resolved",
       R"({"type":"object","properties":{"a":{"$ref":"http://e.x/A"}}})",
       R"({"$schema":"https://json-schema.org/draft/2020-12/schema#","type":"integer"})",
       true},
    },
  };

  for (const DialectCase &dialect : cases)
  {
    DYNAMIC_SECTION(dialect.name)
    {
      const std::string schema(dialect.schema);
      const std::string document(dialect.document);
      const bool valid = dialect.valid;
      const std::string ending = test_detail::endingInChildProcess(
        [&]() -> bool
        {
          mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
          options.resolver = [&document](const std::string &documentUri) -> mcp::schema::JsonValue
          { return documentUri == "http://e.x/A" ? mcp::schema::JsonValue::parse(document) : mcp::schema::JsonValue::null(); };
          const mcp::schema::ValidationResult result =
            mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(schema), mcp::schema::JsonValue::parse(R"({"a":1})"), options);
          const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
          const bool registered = validator.validateToolSchema(mcp::schema::JsonValue::parse(schema), mcp::schema::ToolSchemaKind::kOutput, options).valid;
          return result.valid == valid && registered == valid && (valid || !test_detail::firstMessage(result).empty());
        });
      INFO(document);
      REQUIRE(ending == std::string {});
    }
  }

  // A root "$schema" in another spelling compiles as that dialect: in draft 7 "$ref" replaces
  // the keywords beside it.
  for (const std::string_view dialect : {"http://json-schema.org/draft-07/schema", "https://json-schema.org/draft-07/schema", "https://json-schema.org/draft-07/schema#"})
  {
    INFO(dialect);
    mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"definitions":{"s":{"type":"string"}},"properties":{"a":{"$ref":"#/definitions/s","minLength":5}}})");
    schema["$schema"] = std::string(dialect);
    const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"a":"x"})"));
    CHECK(result.valid);
    CHECK(result.effectiveDialect == "http://json-schema.org/draft-07/schema#");
  }
}

TEST_CASE("The schema resolver is never asked for a meta-schema, however its URI is spelled", "[schema][validation][refs]")
{
  // A document served for a meta-schema URI may name itself as its own dialect, which jsoncons
  // then resolved through the resolver without end.
  for (const std::string_view metaSchema : {"https://json-schema.org/draft-07/schema",
                                            "https://json-schema.org/draft-07/schema#",
                                            "HTTP://JSON-SCHEMA.ORG/draft-07/schema",
                                            "http://json-schema.org:80/draft-07/schema",
                                            "http://json-schema.org/./draft-07/schema",
                                            "http://json-schema.org/draft-07/%73chema",
                                            "https://json-schema.org/draft/2019-09/meta/core",
                                            "https://json-schema.org/draft/2020-12/meta/applicator",
                                            "http://json-schema.org/draft-04/schema"})
  {
    const std::string uri(metaSchema);
    INFO(uri);
    const std::string ending = test_detail::endingInChildProcess(
      [&uri]() -> bool
      {
        auto asked = std::make_shared<std::vector<std::string>>();
        mcp::schema::SchemaValidationOptions options = test_detail::modernOptions();
        options.resolver = [asked, &uri](const std::string &documentUri) -> mcp::schema::JsonValue
        {
          asked->push_back(documentUri);
          mcp::schema::JsonValue document = mcp::schema::JsonValue::object();
          document["$schema"] = uri;
          return document;
        };
        mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"$schema":"http://json-schema.org/draft-07/schema#","properties":{"a":{}}})");
        schema["properties"]["a"]["$ref"] = uri;
        static_cast<void>(mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::parse(R"({"a":1})"), options));
        return asked->empty();
      });
    REQUIRE(ending == std::string {});
  }
}

TEST_CASE("Checking the evaluation depth of a wide instance takes bounded time and memory", "[schema][validation][depth]")
{
  // A free-form JSON value, plain and as a union of 50 more types, and an instance with
  // hundreds of thousands of elements beside one chain deeper than the depth limit admits.
  std::string unionDefinitions;
  std::string unionReferences;
  for (std::size_t type = 0; type < 50; ++type)
  {
    unionDefinitions += R"(,"T)" + std::to_string(type) + R"(":{"type":"number","maximum":)" + std::to_string(type) + "}";
    unionReferences += R"(,{"$ref":"#/$defs/T)" + std::to_string(type) + R"("})";
  }
  const auto jsonValueSchema = [](const std::string &alternatives, const std::string &definitions) -> std::string
  {
    return R"({"type":"object","properties":{"meta":{"$ref":"#/$defs/JSONValue"}},"$defs":{"JSONValue":{"anyOf":[{"$ref":"#/$defs/JSONObject"},{"items":{"$ref":"#/$defs/JSONValue"},"type":"array"})"
      + alternatives + R"(]},"JSONObject":{"additionalProperties":{"$ref":"#/$defs/JSONValue"},"type":"object"})" + definitions + "}}";
  };
  const std::array<std::pair<std::string, std::size_t>, 2> shapes {
    {
      {jsonValueSchema(R"(,{"type":["string","number","boolean","null"]})", ""), 400000},
      {jsonValueSchema(unionReferences, unionDefinitions), 300000},
    },
  };

  for (const auto &[schemaText, elements] : shapes)
  {
    mcp::schema::JsonValue meta = mcp::schema::JsonValue::array();
    for (std::size_t element = 0; element < elements; ++element)
    {
      meta.push_back(0);
    }
    // Each level of the chain applies at least two subschemas.
    meta.push_back(test_detail::nestedArrays((mcp::schema::kDefaultMaxSchemaDepth / 2) + 1));
    mcp::schema::JsonValue instance = mcp::schema::JsonValue::object();
    instance["meta"] = std::move(meta);
    const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(schemaText);

    // Generous: the check takes milliseconds; one that keeps every pair of subschema and
    // element takes seconds and gigabytes.
    const auto start = std::chrono::steady_clock::now();
    const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    INFO(elements << " elements");
    CHECK(elapsed < std::chrono::seconds(2));
    CHECK_FALSE(result.valid);
    CHECK(test_detail::containsText(test_detail::firstMessage(result), "deeper than the maximum depth"));
  }
}

TEST_CASE("Recursive schemas evaluate at the default depth limit on a worker thread's stack", "[schema][validation][depth]")
{
  // The recursive shapes whose evaluation takes the most stack per level, each with the
  // deepest instance the default depth limit admits.
  struct RecursiveShape
  {
    std::string_view name;
    std::string_view schema;
    std::function<mcp::schema::JsonValue(std::size_t)> instance;
  };

  const auto nestedUnder = [](std::string_view key) -> std::function<mcp::schema::JsonValue(std::size_t)>
  {
    return [key](std::size_t levels) -> mcp::schema::JsonValue
    {
      mcp::schema::JsonValue value = mcp::schema::JsonValue::object();
      for (std::size_t level = 0; level < levels; ++level)
      {
        mcp::schema::JsonValue outer = mcp::schema::JsonValue::object();
        outer[std::string(key)] = std::move(value);
        value = std::move(outer);
      }
      return value;
    };
  };
  const auto children = [](std::size_t levels) -> mcp::schema::JsonValue
  {
    mcp::schema::JsonValue node = mcp::schema::JsonValue::parse(R"({"children":[]})");
    for (std::size_t level = 0; level < levels; ++level)
    {
      mcp::schema::JsonValue outer = mcp::schema::JsonValue::object();
      outer["children"] = mcp::schema::JsonValue::array();
      outer["children"].push_back(std::move(node));
      node = std::move(outer);
    }
    return node;
  };

  const std::vector<RecursiveShape> shapes {
    {"items", R"({"type":"array","items":{"$ref":"#"}})", test_detail::nestedArrays},
    {"additionalProperties", R"({"type":"object","additionalProperties":{"$ref":"#"}})", nestedUnder("a")},
    {"properties", R"({"type":"object","properties":{"next":{"$ref":"#"}}})", nestedUnder("next")},
    {"JSON value",
     R"({"$defs":{"v":{"anyOf":[{"type":["string","number","boolean","null"]},{"type":"array","items":{"$ref":"#/$defs/v"}},{"type":"object","additionalProperties":{"$ref":"#/$defs/v"}}]}},"$ref":"#/$defs/v"})",
     test_detail::alternatingNesting},
    {"pydantic node",
     R"({"$defs":{"Node":{"type":"object","properties":{"children":{"type":"array","items":{"$ref":"#/$defs/Node"}}},"required":["children"]}},"$ref":"#/$defs/Node"})",
     children},
    {"$dynamicRef", R"({"$id":"http://e.x/t","$dynamicAnchor":"node","type":"object","properties":{"next":{"$dynamicRef":"#node"}}})", nestedUnder("next")},
    {"oneOf", R"({"type":"object","oneOf":[{"properties":{"next":{"$ref":"#"}}}]})", nestedUnder("next")},
    {"allOf and unevaluatedProperties", R"({"type":"object","allOf":[{"properties":{"next":{"$ref":"#"}}}],"unevaluatedProperties":false})", nestedUnder("next")},
    {"$recursiveRef",
     R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$recursiveAnchor":true,"type":"object","properties":{"next":{"$recursiveRef":"#"}}})",
     nestedUnder("next")},
    {"draft-04 definitions",
     R"({"$schema":"http://json-schema.org/draft-04/schema#","definitions":{"n":{"type":"object","properties":{"next":{"$ref":"#/definitions/n"}}}},"$ref":"#/definitions/n"})",
     nestedUnder("next")},
  };

  const auto refusedForDepth = [](const mcp::schema::JsonValue &schema, const mcp::schema::JsonValue &instance) -> bool
  { return test_detail::containsText(test_detail::firstMessage(mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance)), "deeper than the maximum depth"); };

  for (const RecursiveShape &shape : shapes)
  {
    DYNAMIC_SECTION(shape.name)
    {
      const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(std::string(shape.schema));
      std::size_t admitted = 0;
      std::size_t refusedLevels = mcp::schema::kDefaultMaxSchemaDepth;
      while (admitted + 1 < refusedLevels)
      {
        const std::size_t middle = (admitted + refusedLevels) / 2;
        (refusedForDepth(schema, shape.instance(middle)) ? refusedLevels : admitted) = middle;
      }
      const mcp::schema::JsonValue deepest = shape.instance(admitted);
      INFO(admitted << " levels");
      REQUIRE(admitted > 0);
      bool evaluated = false;
      REQUIRE(test_detail::runOnStack(test_detail::kWorkerStackBytes, [&]() -> void { evaluated = !refusedForDepth(schema, deepest); }));
      REQUIRE(evaluated);
    }
  }
}

TEST_CASE("Boolean subschemas count against the subschema budget", "[schema][validation][budget]")
{
  std::string flood = R"({"type":"object","allOf":[true)";
  for (std::size_t index = 0; index < mcp::schema::kDefaultMaxSubschemas; ++index)
  {
    flood += ",true";
  }
  flood += "]}";
  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(flood), mcp::schema::JsonValue::object());
  REQUIRE_FALSE(result.valid);
  REQUIRE(test_detail::containsText(test_detail::firstMessage(result), "maximum subschema count"));
}

TEST_CASE("A refused schema is refused again without repeating its analysis", "[schema][validation][budget]")
{
  // References that each name every member of "dependentSchemas" through the keyword: the
  // analysis takes every step the budgets allow before it refuses the schema.
  std::string members;
  for (std::size_t member = 0; member < 100; ++member)
  {
    members += (member == 0 ? "\"k" : ",\"k") + std::to_string(member) + R"(":{"type":"object"})";
  }
  std::string references;
  for (std::size_t reference = 0; reference < 1000; ++reference)
  {
    references += std::string(reference == 0 ? "" : ",") + R"({"$ref":"#/dependentSchemas"})";
  }
  const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"object","dependentSchemas":{)" + members + R"(},"anyOf":[)" + references + "]}");

  const auto timed = [&schema](std::string &message) -> std::chrono::steady_clock::duration
  {
    const auto start = std::chrono::steady_clock::now();
    const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, mcp::schema::JsonValue::object());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    message = test_detail::firstMessage(result);
    return elapsed;
  };
  std::string first;
  const std::chrono::steady_clock::duration analysed = timed(first);
  REQUIRE(test_detail::containsText(first, "steps"));
  std::chrono::steady_clock::duration repeated = analysed;
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    std::string again;
    repeated = std::min(repeated, timed(again));
    REQUIRE(again == first);
  }
  CHECK(repeated * 2 < analysed);
}

TEST_CASE("Regular expressions beyond the pattern bounds are refused before they are compiled", "[schema][validation][malformed]")
{
  // The standard library compiles each nested group with a recursive call and destroys a long
  // expression with one recursive call per character: 5000 nested groups (10 KB) overflow a
  // worker thread's stack.
  const auto nested = [](std::string_view open, std::size_t depth) -> std::string
  {
    std::string pattern;
    for (std::size_t level = 0; level < depth; ++level)
    {
      pattern += open;
    }
    return pattern + "a" + std::string(depth, ')');
  };
  const auto withPattern = [](const std::string &pattern) -> std::string
  {
    mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"a":{"type":"string"}}})");
    schema["properties"]["a"]["pattern"] = pattern;
    std::string text;
    schema.dump(text);
    return text;
  };
  const auto withPatternProperty = [](const std::string &pattern) -> std::string
  {
    mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(R"({"type":"object","patternProperties":{}})");
    schema["patternProperties"][pattern] = mcp::schema::JsonValue::object();
    std::string text;
    schema.dump(text);
    return text;
  };

  for (const std::string &schema : {withPattern(nested("(", 5000)),
                                    withPattern(nested("(?:", 5000)),
                                    withPattern(nested("(?=", 2000)),
                                    withPatternProperty(nested("(", 5000)),
                                    withPattern(std::string(100000, 'a')),
                                    withPattern(nested("(", mcp::schema::kMaxPatternGroupDepth + 1)),
                                    withPattern(std::string(mcp::schema::kMaxPatternLength + 1, 'a'))})
  {
    INFO(schema.substr(0, 120));
    REQUIRE(test_detail::endingInChildProcess([&schema]() -> bool { return test_detail::refusedEverywhere(schema, R"({"a":"a"})"); }) == std::string {});
  }

  // Within the bounds the expressions compile and match.
  const std::array<std::pair<std::string, std::string>, 3> withinBounds {
    {
      {nested("(", mcp::schema::kMaxPatternGroupDepth), "a"},
      {std::string(mcp::schema::kMaxPatternLength, 'a'), std::string(mcp::schema::kMaxPatternLength, 'a')},
      {R"(^[(]\(*[)]+$)", "(()"},
    },
  };
  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  for (const auto &[pattern, matching] : withinBounds)
  {
    INFO(pattern.substr(0, 120));
    const std::string schema = withPattern(pattern);
    CHECK(validator.validateToolSchema(mcp::schema::JsonValue::parse(schema), mcp::schema::ToolSchemaKind::kInput, test_detail::modernOptions()).valid);
    mcp::schema::JsonValue instance = mcp::schema::JsonValue::object();
    instance["a"] = matching;
    CHECK(mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(schema), instance).valid);
    CHECK(test_detail::refused(schema, R"({"a":"b"})"));
  }
}

TEST_CASE("Instances whose comparison takes time exponential in their depth are refused", "[schema][validation][malformed]")
{
  // jsoncons compares two arrays or objects that differ only at the bottom in time that more
  // than doubles per level: nested 26 deep, a comparison takes seconds.
  // An empty `member` nests arrays, any other objects with that member.
  const auto chain = [](std::size_t depth, int leaf, std::string_view member) -> mcp::schema::JsonValue
  {
    mcp::schema::JsonValue value(leaf);
    for (std::size_t level = 0; level < depth; ++level)
    {
      mcp::schema::JsonValue outer;
      if (member.empty())
      {
        outer = mcp::schema::JsonValue::array();
        outer.push_back(std::move(value));
      }
      else
      {
        outer = mcp::schema::JsonValue::object();
        outer[std::string(member)] = std::move(value);
      }
      value = std::move(outer);
    }
    return value;
  };
  constexpr std::size_t kDeep = 26;

  const mcp::schema::JsonValue uniqueSchema =
    mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"tags":{"type":"array","items":{"type":"string"},"uniqueItems":true}}})");
  mcp::schema::JsonValue uniqueInstance = mcp::schema::JsonValue::object();
  uniqueInstance["tags"] = mcp::schema::JsonValue::array();
  uniqueInstance["tags"].push_back(chain(kDeep, 2, ""));
  uniqueInstance["tags"].push_back(chain(kDeep, 1, ""));
  mcp::schema::JsonValue constSchema = mcp::schema::JsonValue::object();
  constSchema["const"] = chain(kDeep, 2, "");
  mcp::schema::JsonValue constObjectSchema = mcp::schema::JsonValue::object();
  constObjectSchema["const"] = chain(kDeep, 2, "a");
  mcp::schema::JsonValue enumSchema = mcp::schema::JsonValue::parse(R"({"type":"array","enum":[]})");
  enumSchema["enum"].push_back(chain(kDeep, 2, ""));

  const std::array<std::pair<mcp::schema::JsonValue, mcp::schema::JsonValue>, 4> cases {
    {
      {uniqueSchema, uniqueInstance},
      {constSchema, chain(kDeep, 1, "")},
      {constObjectSchema, chain(kDeep, 1, "a")},
      {enumSchema, chain(kDeep, 1, "")},
    },
  };
  for (const auto &[schema, instance] : cases)
  {
    std::string text;
    schema.dump(text);
    INFO(text.substr(0, 120));
    const auto start = std::chrono::steady_clock::now();
    const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    CHECK_FALSE(result.valid);
    CHECK(test_detail::containsText(test_detail::firstMessage(result), "nested deeper than " + std::to_string(mcp::schema::kMaxComparedNestingDepth)));
  }

  // Values nested no deeper than the limit are compared, and a deep instance is evaluated
  // against values that are not deep.
  mcp::schema::JsonValue pair = mcp::schema::JsonValue::object();
  pair["tags"] = mcp::schema::JsonValue::array();
  pair["tags"].push_back(chain(mcp::schema::kMaxComparedNestingDepth, 1, ""));
  pair["tags"].push_back(chain(mcp::schema::kMaxComparedNestingDepth, 1, ""));
  const mcp::schema::ValidationResult duplicates =
    mcp::schema::Validator::validateInstanceAgainstSchema(mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"tags":{"uniqueItems":true}}})"), pair);
  CHECK_FALSE(duplicates.valid);
  CHECK(test_detail::containsText(test_detail::firstMessage(duplicates), "not unique"));

  const mcp::schema::JsonValue tool =
    mcp::schema::JsonValue::parse(R"({"type":"object","properties":{"mode":{"enum":["a","b"]},"tags":{"uniqueItems":true},"version":{"const":[[1]]},"payload":{}}})");
  mcp::schema::JsonValue arguments = mcp::schema::JsonValue::parse(R"({"mode":"a","tags":["x","y"],"version":[[1]]})");
  arguments["payload"] = test_detail::nestedArrays(40);
  CHECK(mcp::schema::Validator::validateInstanceAgainstSchema(tool, arguments).valid);
  arguments["version"] = test_detail::nestedArrays(40);
  const mcp::schema::ValidationResult notConst = mcp::schema::Validator::validateInstanceAgainstSchema(tool, arguments);
  CHECK_FALSE(notConst.valid);
  CHECK(test_detail::containsText(test_detail::firstMessage(notConst), "not const"));
}

TEST_CASE("Real-world schema shapes stay valid", "[schema][validation][refs]")
{
  struct Shape
  {
    std::string_view name;
    std::string_view schema;
    std::string instance;
  };

  mcp::schema::JsonValue tree = mcp::schema::JsonValue::parse(R"({"value":1})");
  for (std::size_t level = 1; level < 40; ++level)
  {
    mcp::schema::JsonValue outer = mcp::schema::JsonValue::parse(R"({"value":1,"children":[]})");
    outer["children"].push_back(std::move(tree));
    tree = std::move(outer);
  }
  mcp::schema::JsonValue deepTree = mcp::schema::JsonValue::object();
  deepTree["tree"] = std::move(tree);
  mcp::schema::JsonValue deepValue = mcp::schema::JsonValue::object();
  deepValue["meta"] = test_detail::alternatingNesting(40);
  std::string deepTreeText;
  deepTree.dump(deepTreeText);
  std::string deepValueText;
  deepValue.dump(deepValueText);

  const std::vector<Shape> shapes {
    {"$anchor target", R"({"type":"object","properties":{"a":{"$ref":"#addr"}},"$defs":{"addr":{"$anchor":"addr","type":"string"}}})", R"({"a":"x"})"},
    {"draft-07 definitions",
     R"({"$schema":"http://json-schema.org/draft-07/schema#","type":"object","definitions":{"pos":{"type":"integer","minimum":0}},"properties":{"n":{"$ref":"#/definitions/pos"}}})",
     R"({"n":3})"},
    {"draft-07 $id with a plain-name fragment",
     R"({"$schema":"http://json-schema.org/draft-07/schema#","$id":"http://example.com/root.json","type":"object","definitions":{"A":{"$id":"#foo","type":"integer"}},"properties":{"a":{"$ref":"#foo"}}})",
     R"({"a":1})"},
    {"draft-07 tree",
     R"({"$schema":"http://json-schema.org/draft-07/schema#","definitions":{"Tree":{"type":"object","properties":{"left":{"$ref":"#/definitions/Tree"},"right":{"$ref":"#/definitions/Tree"}}}},"type":"object","properties":{"root":{"$ref":"#/definitions/Tree"}}})",
     R"({"root":{"left":{"right":{}}}})"},
    {"2019-09 $recursiveRef tree",
     R"({"$schema":"https://json-schema.org/draft/2019-09/schema","$recursiveAnchor":true,"type":"object","properties":{"c":{"$recursiveRef":"#"}}})",
     R"({"c":{"c":{}}})"},
    {"$dynamicRef tree", R"({"$dynamicAnchor":"node","type":"object","properties":{"c":{"type":"array","items":{"$dynamicRef":"#node"}}}})", R"({"c":[{"c":[]}]})"},
    {"JSON value 40 levels deep",
     R"({"type":"object","properties":{"meta":{"$ref":"#/$defs/JSONValue"}},"$defs":{"JSONValue":{"anyOf":[{"$ref":"#/$defs/JSONObject"},{"items":{"$ref":"#/$defs/JSONValue"},"type":"array"},{"type":["string","number","boolean","null"]}]},"JSONObject":{"additionalProperties":{"$ref":"#/$defs/JSONValue"},"type":"object"}}})",
     deepValueText},
    {"the 2020-12 meta-schema", R"({"type":"object","properties":{"s":{"$ref":"https://json-schema.org/draft/2020-12/schema"}}})", R"({"s":{"type":"string"}})"},
    {"OpenAPI oneOf",
     R"({"type":"object","properties":{"v":{"oneOf":[{"$ref":"#/$defs/A"},{"$ref":"#/$defs/B"}]}},"$defs":{"A":{"type":"object","properties":{"kind":{"const":"a"}}},"B":{"type":"object","properties":{"kind":{"const":"b"}}}}})",
     R"({"v":{"kind":"a"}})"},
    {"pydantic $defs",
     R"({"$defs":{"Address":{"properties":{"street":{"title":"Street","type":"string"}},"required":["street"],"title":"Address","type":"object"}},"properties":{"home":{"$ref":"#/$defs/Address"},"work":{"anyOf":[{"$ref":"#/$defs/Address"},{"type":"null"}],"default":null}},"required":["home"],"title":"Person","type":"object"})",
     R"({"home":{"street":"a"},"work":null})"},
    {"pydantic recursive",
     R"({"$defs":{"Node":{"properties":{"children":{"items":{"$ref":"#/$defs/Node"},"title":"Children","type":"array"},"value":{"title":"Value","type":"integer"}},"required":["value"],"title":"Node","type":"object"}},"properties":{"tree":{"$ref":"#/$defs/Node"}},"required":["tree"],"title":"Args","type":"object"})",
     R"({"tree":{"value":1,"children":[{"value":2,"children":[{"value":3}]}]}})"},
    {"pydantic recursive 40 nodes deep",
     R"({"$defs":{"Node":{"properties":{"children":{"items":{"$ref":"#/$defs/Node"},"type":"array"},"value":{"type":"integer"}},"type":"object"}},"properties":{"tree":{"$ref":"#/$defs/Node"}},"type":"object"})",
     deepTreeText},
    {"pointer to a member with a space", R"({"type":"object","properties":{"first name":{"type":"string"},"alias":{"$ref":"#/properties/first%20name"}}})", R"({"alias":"x"})"},
    {"root $id with relative references",
     R"({"$id":"https://example.com/schemas/order.json","type":"object","properties":{"item":{"$ref":"item.json"},"item2":{"$ref":"https://example.com/schemas/item.json#/properties/sku"}},"$defs":{"item":{"$id":"item.json","type":"object","properties":{"sku":{"type":"string"}}}}})",
     R"({"item":{"sku":"x"},"item2":"y"})"},
    {"pointer to a member with a Unicode name",
     R"({"type":"object","properties":{"\u540d\u524d":{"type":"string"},"alias":{"$ref":"#/properties/%E5%90%8D%E5%89%8D"}}})",
     R"({"alias":"x"})"},
    {"zod definitions",
     R"({"type":"object","properties":{"f":{"$ref":"#/definitions/Foo"}},"definitions":{"Foo":{"type":"object","properties":{"y":{"type":"number"}}}},"$schema":"http://json-schema.org/draft-07/schema#"})",
     R"({"f":{"y":1}})"},
    {"zod lazy root",
     R"({"type":"object","properties":{"name":{"type":"string"},"children":{"type":"array","items":{"$ref":"#"}}},"$schema":"http://json-schema.org/draft-07/schema#"})",
     R"({"name":"a","children":[{"name":"b","children":[]}]})"},
    {"zod root-pointer references",
     R"({"type":"object","properties":{"a":{"type":"object","properties":{"x":{"type":"string"}},"required":["x"],"additionalProperties":false},"b":{"$ref":"#/properties/a"},"c":{"type":"array","items":{"$ref":"#/properties/a"}}},"required":["a","b"],"additionalProperties":false,"$schema":"http://json-schema.org/draft-07/schema#"})",
     R"({"a":{"x":"1"},"b":{"x":"2"},"c":[{"x":"3"}]})"},
  };

  const mcp::schema::Validator validator = mcp::schema::Validator::loadPinnedMcpSchema();
  for (const Shape &shape : shapes)
  {
    DYNAMIC_SECTION(shape.name)
    {
      const mcp::schema::JsonValue schema = mcp::schema::JsonValue::parse(std::string(shape.schema));
      const mcp::schema::JsonValue instance = mcp::schema::JsonValue::parse(shape.instance);
      const mcp::schema::ValidationResult legacy = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance);
      INFO(test_detail::firstMessage(legacy));
      CHECK(legacy.valid);
      const mcp::schema::ValidationResult modern = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance, test_detail::modernOptions());
      INFO(test_detail::firstMessage(modern));
      CHECK(modern.valid);
      const mcp::schema::ValidationResult registration = validator.validateToolSchema(schema, mcp::schema::ToolSchemaKind::kInput, test_detail::modernOptions());
      INFO(test_detail::firstMessage(registration));
      CHECK(registration.valid);
    }
  }
}

// NOLINTEND(readability-function-cognitive-complexity)

// Reference-graph fuzzer for mcp::schema::Validator::validateInstanceAgainstSchema
// (tests/perf/README.md). It generates schemas that mix the constructs whose URIs
// jsoncons resolves in its own way (identifiers, anchors, dynamic and recursive
// references, unknown-keyword content, dialect changes and their other spellings,
// external documents, member names with percent-encoded octets, references and anchors
// of other JSON types), the inputs whose cost grows with nesting (regular expressions
// with nested groups or many characters, deep `const`, `enum` and `uniqueItems`
// comparisons), and evaluates each on a thread with a 512 KiB stack, the stack of an SDK
// worker thread on macOS. A validation must return: a stack overflow, another crash, a
// hang or an escaped exception is a finding.
//
//   mcp_sdk_schema_fuzz run <dir> <first-seed> <seconds>
//   mcp_sdk_schema_fuzz replay <case.json>
//
// `run` evaluates cases from <first-seed> on in worker processes for <seconds>, writes
// each case to <dir>/current.json before evaluating it, and restarts a worker that
// crashed with the next seed. Findings land in <dir> as crash_<seed>_<status>.json,
// hang_<seed>.json (a case that took longer than MCP_SCHEMA_FUZZ_HANG_MS, 10 s by
// default) and exception_<seed>.json. The resolver serves the external documents, and, in
// a third of the cases, documents for URIs on json-schema.org, some naming their own URI
// as their dialect. MCP_SCHEMA_FUZZ_2020=1 restricts the root dialect to 2020-12 and
// draws more dynamic references and deep instances.
// `replay` evaluates one case file the way `run` did: exit 0 when the validation
// returned, 3 when an exception escaped, a signal when it crashed.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/schema_validation_options.hpp>
#include <mcp/schema/validator.hpp>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-no-recursion, readability-function-cognitive-complexity)

namespace
{

using mcp::schema::JsonValue;
using Random = std::mt19937_64;

constexpr std::size_t kWorkerStackBytes = static_cast<std::size_t>(512U * 1024U);
constexpr std::int64_t kDefaultHangMilliseconds = 10000;
constexpr int kExitHang = 42;
constexpr int kExitEscaped = 3;

const char *const kDialects[] = {nullptr,
                                 "https://json-schema.org/draft/2020-12/schema",
                                 "https://json-schema.org/draft/2019-09/schema",
                                 "http://json-schema.org/draft-07/schema#",
                                 "http://json-schema.org/draft-06/schema#",
                                 "http://json-schema.org/draft-04/schema#"};
/// Spellings of each dialect that the validator accepts but jsoncons does not compare equal to it.
const char *const kDialectSpellings[][2] = {{nullptr, nullptr},
                                            {"https://json-schema.org/draft/2020-12/schema#", "https://json-schema.org/draft/2020-12/schema#"},
                                            {"https://json-schema.org/draft/2019-09/schema#", "https://json-schema.org/draft/2019-09/schema#"},
                                            {"http://json-schema.org/draft-07/schema", "https://json-schema.org/draft-07/schema"},
                                            {"http://json-schema.org/draft-06/schema", "http://json-schema.org/draft-06/schema"},
                                            {"http://json-schema.org/draft-04/schema", "http://json-schema.org/draft-04/schema"}};
const char *const kNames[] = {"a", "b", "c", "x/y", "t~n", "p%q", "0", "1", "sp ace", "a%41", "%7E0", "x%2Fy"};
const char *const kProperties[] = {"p", "q", "a", "b", "x/y", "0", "a%41"};
const char *const kIdentifiers[] = {
  "http://e.x/A", "http://e.x/d/B", "B", "d/C", "C", "#frag", "urn:x:y", "http://e.x/d/", "../E", "http://ext.x/doc0", "#/x", "http://e.x/A#frag", "A", "http://ext.x/doc1"};
const char *const kAnchors[] = {"an", "meta", "node", "items"};
const char *const kContainers[] = {"$defs", "definitions", "x-defs", "properties", "dependentSchemas", "dependencies", "patternProperties"};
const char *const kMetaSchemas[] = {"https://json-schema.org/draft/2020-12/schema",
                                    "https://json-schema.org/draft/2020-12/meta/applicator",
                                    "http://json-schema.org/draft-07/schema#",
                                    "http://json-schema.org/draft-04/schema#",
                                    "https://json-schema.org/draft/2019-09/schema",
                                    "http://json-schema.org/draft-06/schema#",
                                    "https://json-schema.org/draft/2020-12/schema#/$defs/nonNegativeInteger",
                                    "https://json-schema.org/draft-07/schema",
                                    "http://json-schema.org/draft-07/schema",
                                    "HTTP://JSON-SCHEMA.ORG/draft-07/schema#",
                                    "https://json-schema.org/draft/2019-09/meta/core"};

/// MCP_SCHEMA_FUZZ_HANG_MS sets how long one case may take before it counts as a hang.
auto hangMilliseconds() -> std::int64_t
{
  static const std::int64_t milliseconds = []() -> std::int64_t
  {
    const char *const configured = std::getenv("MCP_SCHEMA_FUZZ_HANG_MS");
    return configured == nullptr ? kDefaultHangMilliseconds : std::stoll(configured);
  }();
  return milliseconds;
}

auto only2020() -> bool
{
  static const bool restricted = std::getenv("MCP_SCHEMA_FUZZ_2020") != nullptr;
  return restricted;
}

/// MCP_SCHEMA_FUZZ_VERBOSE=1 prints the seed and first diagnostic of every case, to see
/// which refusals the generated schemas meet.
auto verbose() -> bool
{
  static const bool enabled = std::getenv("MCP_SCHEMA_FUZZ_VERBOSE") != nullptr;
  return enabled;
}

/// Draws one case from a seed: a root schema, three external documents and an instance.
class Generator
{
public:
  explicit Generator(std::uint64_t seed)
    : random_(seed)
  {
    // A share of the cases carries the inputs the validator refuses or bounds, so the others
    // keep exercising the schemas it compiles.
    perturbs_ = chance(35);
  }

  auto pick(int count) -> int { return static_cast<int>(random_() % static_cast<std::uint64_t>(count)); }
  auto chance(int percent) -> bool { return pick(100) < percent; }

  template<typename T, std::size_t N>
  auto any(const T (&values)[N]) -> const T &
  {
    return values[pick(static_cast<int>(N))];
  }

  auto document(int dialect, bool root) -> JsonValue
  {
    plannedDefinitions_.clear();
    const int definitions = 2 + pick(5);
    for (int index = 0; index < definitions; ++index)
    {
      const char *container = chance(50) ? (dialect >= 3 ? "definitions" : "$defs") : (chance(50) ? "x-defs" : any(kContainers));
      plannedDefinitions_.emplace_back(container, name());
    }
    JsonValue result = schema(0, dialect);
    if (!result.is_object())
    {
      result = JsonValue::object();
    }
    if (kDialects[dialect] != nullptr && (root || chance(70)))
    {
      result["$schema"] = spelled(dialect);
    }
    else if (!root && chance(20))
    {
      result["$schema"] = spelled(1 + pick(5));
    }
    if (root && chance(40))
    {
      result[dialect == 5 && chance(50) ? "id" : "$id"] = any(kIdentifiers);
    }
    for (const auto &[container, name] : plannedDefinitions_)
    {
      if (!result.contains(container) || !result[container].is_object())
      {
        result[container] = JsonValue::object();
      }
      result[container][name] = schema(1, dialect);
    }
    if (chance(50))
    {
      result["type"] = "object";
    }
    return result;
  }

  /// The identifier of `dialect`, or, now and then, another spelling the validator accepts.
  auto spelled(int dialect) -> const char * { return perturbs_ && chance(30) ? kDialectSpellings[dialect][pick(2)] : kDialects[dialect]; }

  /// A member name; with percent-encoded octets only in the cases that perturb.
  auto name() -> const char * { return perturbs_ ? any(kNames) : kNames[pick(9)]; }

  /// A property name; with a percent-encoded octet only in the cases that perturb.
  auto property() -> const char * { return perturbs_ ? any(kProperties) : kProperties[pick(6)]; }

  /// Two arrays or objects nested `depth` deep that differ only at the bottom, which
  /// jsoncons compares in time exponential in `depth`, under "tags".
  auto nearlyEqualPair(int depth) -> JsonValue
  {
    JsonValue pair = JsonValue::array();
    pair.push_back(chain(depth, 2));
    pair.push_back(chain(depth, 1));
    JsonValue result = JsonValue::object();
    result["tags"] = std::move(pair);
    return result;
  }

  /// `depth` nested arrays, or objects with member "a", around `leaf`.
  auto chain(int depth, int leaf) -> JsonValue
  {
    const bool objects = chance(30);
    JsonValue value(leaf);
    for (int level = 0; level < depth; ++level)
    {
      JsonValue outer = objects ? JsonValue(JsonValue::object()) : JsonValue(JsonValue::array());
      if (objects)
      {
        outer["a"] = std::move(value);
      }
      else
      {
        outer.push_back(std::move(value));
      }
      value = std::move(outer);
    }
    return value;
  }

  auto instance(int depth, int maxDepth) -> JsonValue
  {
    if (depth >= maxDepth)
    {
      return chance(50) ? JsonValue(1) : JsonValue("s");
    }
    switch (pick(depth == 0 ? 2 : 5))
    {
      case 0:
      {
        JsonValue object = JsonValue::object();
        const int members = 1 + pick(3);
        for (int index = 0; index < members; ++index)
        {
          object[property()] = instance(depth + 1, maxDepth);
        }
        return object;
      }
      case 1:
      {
        JsonValue array = JsonValue::array();
        const int elements = 1 + pick(3);
        for (int index = 0; index < elements; ++index)
        {
          array.push_back(instance(depth + 1, maxDepth));
        }
        return array;
      }
      case 2:
        return JsonValue(1);
      case 3:
        return JsonValue("p");
      default:
        return JsonValue::null();
    }
  }

  auto deepInstance(int levels) -> JsonValue
  {
    JsonValue value(1);
    for (int level = 0; level < levels; ++level)
    {
      if (chance(50))
      {
        JsonValue object = JsonValue::object();
        object[property()] = std::move(value);
        value = std::move(object);
      }
      else
      {
        JsonValue array = JsonValue::array();
        array.push_back(std::move(value));
        value = std::move(array);
      }
    }
    return value;
  }

private:
  /// Escapes `token` as a JSON pointer token in a URI fragment. A `%` stays as it is while
  /// rawPercent_ is set, which spells a member name's own percent-encoded octet byte for byte.
  [[nodiscard]] auto escapeToken(const std::string &token, bool percentEncodeDollar) const -> std::string
  {
    std::string escaped;
    for (const char character : token)
    {
      switch (character)
      {
        case '~':
          escaped += "~0";
          break;
        case '/':
          escaped += "~1";
          break;
        case '%':
          escaped += rawPercent_ ? "%" : "%25";
          break;
        case ' ':
          escaped += "%20";
          break;
        case '$':
          escaped += percentEncodeDollar ? "%24" : "$";
          break;
        default:
          escaped += character;
          break;
      }
    }
    return escaped;
  }

  auto plainIdentifier() -> std::string
  {
    std::string identifier = any(kIdentifiers);
    identifier = identifier.substr(0, identifier.find('#'));
    return identifier.empty() ? std::string("http://e.x/A") : identifier;
  }

  /// A reference value: mostly a URI reference, now and then a value of another JSON type,
  /// which jsoncons converts to a string.
  auto referenceValue() -> JsonValue
  {
    if (!perturbs_ || !chance(6))
    {
      return JsonValue(reference());
    }
    switch (pick(5))
    {
      case 0:
        return JsonValue(pick(3));
      case 1:
        return JsonValue(chance(50));
      case 2:
        return JsonValue::null();
      case 3:
        return JsonValue(JsonValue::array());
      default:
        return JsonValue(JsonValue::object());
    }
  }

  auto reference() -> std::string
  {
    rawPercent_ = perturbs_ && chance(50);
    if (!plannedDefinitions_.empty() && chance(55))
    {
      const auto &[container, name] = plannedDefinitions_[static_cast<std::size_t>(pick(static_cast<int>(plannedDefinitions_.size())))];
      std::string pointer = "#/" + escapeToken(container, chance(20)) + "/" + escapeToken(name, false);
      if (chance(15))
      {
        pointer += chance(50) ? "/properties/p" : "/items";
      }
      return chance(15) ? plainIdentifier() + pointer : pointer;
    }
    switch (pick(16))
    {
      case 0:
        return "#";
      case 1:
      case 2:
        return "#/" + escapeToken(any(kContainers), chance(30)) + "/" + escapeToken(name(), chance(50));
      case 3:
        return "#/" + std::string(any(kContainers)) + "/" + escapeToken(name(), false) + "/properties/" + escapeToken(property(), false);
      case 4:
        return std::string("#") + any(kAnchors);
      case 5:
      case 6:
        return any(kIdentifiers);
      case 7:
        return plainIdentifier() + "#/properties/" + escapeToken(property(), false);
      case 8:
        return plainIdentifier() + "#" + any(kAnchors);
      case 9:
        return any(kMetaSchemas);
      case 10:
        return "http://ext.x/doc" + std::to_string(pick(3)) + (chance(50) ? "" : "#/$defs/" + escapeToken(name(), false));
      case 11:
        return "#/" + std::string(any(kContainers)) + "/" + escapeToken(name(), false) + "/items";
      case 12:
        return "#/allOf/" + std::to_string(pick(3));
      case 13:
        return "#/x-defs/" + escapeToken(name(), false) + "/x-defs/" + escapeToken(name(), false);
      case 14:
        return plainIdentifier() + "#/x-defs/" + escapeToken(name(), false);
      default:
        return "#/properties/" + escapeToken(property(), chance(30));
    }
  }

  auto schemaList(int depth, int dialect) -> JsonValue
  {
    JsonValue list = JsonValue::array();
    const int count = 1 + pick(3);
    for (int index = 0; index < count; ++index)
    {
      list.push_back(schema(depth + 1, dialect));
    }
    return list;
  }

  auto schema(int depth, int dialect) -> JsonValue
  {
    if (chance(8))
    {
      return JsonValue(chance(50));
    }
    JsonValue result = JsonValue::object();
    const int keywords = 1 + pick(depth > 1 ? 2 : 3);
    for (int keyword = 0; keyword < keywords; ++keyword)
    {
      int choice = depth > 2 ? pick(10) : pick(42);
      if (only2020() && chance(25))
      {
        constexpr int kDynamic[] = {5, 6, 7, 7, 14, 16, 17, 18, 19, 22, 23, 24, 13};
        choice = kDynamic[pick(13)];
      }
      addKeyword(result, choice, depth, dialect);
    }
    return result;
  }

  auto addKeyword(JsonValue &result, int choice, int depth, int dialect) -> void
  {
    switch (choice)
    {
      case 4:
        result[dialect == 5 && chance(70) ? "id" : "$id"] = any(kIdentifiers);
        break;
      case 5:
        result["$anchor"] = any(kAnchors);
        break;
      case 6:
        result["$dynamicAnchor"] = any(kAnchors);
        break;
      case 7:
        result["$dynamicRef"] = chance(70) ? JsonValue(std::string("#") + any(kAnchors)) : referenceValue();
        break;
      case 8:
        result["$recursiveAnchor"] = perturbs_ && chance(15) ? JsonValue(pick(3)) : JsonValue(true);
        result["$recursiveRef"] = chance(90) ? JsonValue("#") : referenceValue();
        break;
      case 9:
        result["type"] = chance(50) ? "object" : "array";
        break;
      case 10:
      case 11:
        result[chance(50) ? "anyOf" : (chance(50) ? "allOf" : "oneOf")] = schemaList(depth, dialect);
        break;
      case 12:
        result["not"] = schema(depth + 1, dialect);
        break;
      case 13:
        result["if"] = schema(depth + 1, dialect);
        result["then"] = schema(depth + 1, dialect);
        if (chance(50))
        {
          result["else"] = schema(depth + 1, dialect);
        }
        break;
      case 14:
      case 15:
      {
        JsonValue properties = JsonValue::object();
        const int count = 1 + pick(3);
        for (int index = 0; index < count; ++index)
        {
          properties[property()] = schema(depth + 1, dialect);
        }
        result["properties"] = std::move(properties);
        break;
      }
      case 16:
        result["additionalProperties"] = schema(depth + 1, dialect);
        break;
      case 17:
        result["unevaluatedProperties"] = schema(depth + 1, dialect);
        break;
      case 18:
        result["items"] = schema(depth + 1, dialect);
        break;
      case 19:
        result[chance(50) ? "prefixItems" : "items"] = schemaList(depth, dialect);
        break;
      case 20:
        result["additionalItems"] = schema(depth + 1, dialect);
        break;
      case 21:
        result["contains"] = schema(depth + 1, dialect);
        break;
      case 22:
        result["unevaluatedItems"] = schema(depth + 1, dialect);
        break;
      case 23:
        result["propertyNames"] = schema(depth + 1, dialect);
        break;
      case 24:
      {
        JsonValue dependents = JsonValue::object();
        dependents[property()] = schema(depth + 1, dialect);
        result[chance(50) ? "dependentSchemas" : "dependencies"] = std::move(dependents);
        break;
      }
      case 25:
      {
        JsonValue patterns = JsonValue::object();
        patterns[perturbs_ && chance(20) ? pattern() : std::string(chance(50) ? "^p" : ".")] = schema(depth + 1, dialect);
        result["patternProperties"] = std::move(patterns);
        break;
      }
      case 26:
      case 27:
      {
        JsonValue members = JsonValue::object();
        const int count = 1 + pick(3);
        for (int index = 0; index < count; ++index)
        {
          members[name()] = schema(depth + 1, dialect);
        }
        result[any(kContainers)] = std::move(members);
        break;
      }
      case 28:
      {
        JsonValue members = JsonValue::object();
        members[name()] = schema(depth + 1, dialect);
        result["x-defs"] = std::move(members);
        break;
      }
      case 29:
        result["x-unknown"] = schema(depth + 1, dialect);
        break;
      case 30:
        result["$schema"] = chance(70) && kDialects[dialect] != nullptr ? spelled(dialect) : spelled(1 + pick(5));
        break;
      case 31:
        result["contentSchema"] = schema(depth + 1, dialect);
        break;
      case 32:
        result["enum"] = chance(99) ? JsonValue::parse(R"([1,"a",{"p":1}])") : JsonValue(1);
        if (perturbs_ && result["enum"].is_array() && chance(20))
        {
          result["enum"].push_back(chain(5 + pick(40), 2));
        }
        break;
      case 33:
        result["const"] = perturbs_ && chance(30) ? chain(5 + pick(40), 2) : JsonValue::parse(R"({"p":[1]})");
        break;
      case 34:
        result["minProperties"] = 1;
        result["required"] = JsonValue::parse(R"(["p"])");
        break;
      case 35:
        result["uniqueItems"] = perturbs_ && chance(5) ? JsonValue(pick(3)) : JsonValue(true);
        break;
      case 36:
        result["format"] = "uri";
        result["pattern"] = perturbs_ && chance(40) ? pattern() : std::string("^[a-z]*$");
        break;
      case 37:
        result["x-defs"] = JsonValue::object();
        result["x-defs"]["$ref"] = referenceValue();
        break;
      case 38:
      {
        // Comparisons of values nested deep inside "tags" and the whole instance.
        JsonValue tags = JsonValue::object();
        tags["uniqueItems"] = true;
        result["properties"] = JsonValue::object();
        result["properties"]["tags"] = std::move(tags);
        result[chance(50) ? "const" : "uniqueItems"] = perturbs_ && chance(50) ? chain(5 + pick(40), 2) : JsonValue(true);
        break;
      }
      default:
        result["$ref"] = referenceValue();
        break;
    }
  }

  /// A regular expression: nested groups, lookaheads, a long run of characters, or a mix of
  /// the characters that open and close groups and classes.
  auto pattern() -> std::string
  {
    std::string text;
    switch (pick(4))
    {
      case 0:
      {
        const int depth = 1 + pick(chance(50) ? 64 : 8000);
        const char *const open = chance(70) ? "(" : (chance(50) ? "(?:" : "(?=");
        for (int level = 0; level < depth; ++level)
        {
          text += open;
        }
        return text + "a" + std::string(static_cast<std::size_t>(depth), ')');
      }
      case 1:
        return std::string(static_cast<std::size_t>(1 + pick(chance(50) ? 4096 : 120000)), chance(50) ? 'a' : '.');
      case 2:
      {
        const char *const pieces[] = {"(", ")", "[", "]", "\\", "[:", ":]", "[.", ".]", "[^", "a", "(?=", "|", "*", "{2}"};
        const int length = 1 + pick(400);
        for (int piece = 0; piece < length; ++piece)
        {
          text += any(pieces);
        }
        return text;
      }
      default:
        return "^(a|aa)+$";
    }
  }

  Random random_;
  std::vector<std::pair<std::string, std::string>> plannedDefinitions_;
  bool rawPercent_ = false;
  bool perturbs_ = false;
};

/// One case: what `run` writes to current.json and `replay` reads.
auto drawCase(std::uint64_t seed) -> JsonValue
{
  Generator generator(seed);
  const int dialect = only2020() ? generator.pick(2) : generator.pick(6);
  JsonValue caseJson = JsonValue::object();
  caseJson["seed"] = seed;
  caseJson["modern"] = generator.chance(85);
  caseJson["schema"] = generator.document(dialect, true);
  JsonValue external = JsonValue::array();
  for (int document = 0; document < 3; ++document)
  {
    external.push_back(generator.document(generator.chance(80) ? dialect : generator.pick(6), false));
  }
  caseJson["external"] = std::move(external);
  const char *const rootUris[] = {"", "http://e.x/root", "http://e.x/A", "http://e.x/d/"};
  caseJson["rootUri"] = rootUris[generator.pick(4)];
  if (generator.chance(8))
  {
    caseJson["instance"] = generator.nearlyEqualPair(5 + generator.pick(40));
  }
  else
  {
    caseJson["instance"] = generator.chance(only2020() ? 35 : 10) ? generator.deepInstance(20 + generator.pick(300)) : generator.instance(0, 1 + generator.pick(6));
  }
  const std::size_t budgets[] = {192, 128, 64, 16};
  caseJson["budget"] = budgets[generator.pick(4)];
  caseJson["serveMeta"] = generator.chance(30);
  return caseJson;
}

/// Validates a case; the resolver serves the external documents for their own URIs and for
/// any other URI that is not on json-schema.org, and, when the case says so, for a URI on
/// json-schema.org either an external document or one whose `$schema` names that URI.
auto validateCase(const JsonValue &caseJson) -> mcp::schema::ValidationResult
{
  std::vector<JsonValue> external;
  if (caseJson.contains("external"))
  {
    for (const JsonValue &document : caseJson.at("external").array_range())
    {
      external.push_back(document);
    }
  }
  while (external.size() < 3)
  {
    external.push_back(JsonValue::object());
  }
  mcp::schema::SchemaValidationOptions options;
  options.mode = caseJson.get_value_or<bool>("modern", true) ? mcp::schema::ToolSchemaMode::kModern : mcp::schema::ToolSchemaMode::kLegacy;
  options.rootDocumentUri = caseJson.get_value_or<std::string>("rootUri", "");
  options.budget.maxSchemaDepth = caseJson.get_value_or<std::size_t>("budget", 128);
  const bool serveMeta = caseJson.get_value_or<bool>("serveMeta", false);
  options.resolver = [external, serveMeta](const std::string &uri) -> JsonValue
  {
    for (std::size_t document = 0; document < 3; ++document)
    {
      if (uri == "http://ext.x/doc" + std::to_string(document))
      {
        return external[document];
      }
    }
    const std::size_t hash = std::hash<std::string> {}(uri);
    if (uri.find("json-schema.org") == std::string::npos)
    {
      return external[hash % 3];
    }
    if (!serveMeta)
    {
      return JsonValue::null();
    }
    if (hash % 2 == 0)
    {
      return external[hash / 2 % 3];
    }
    JsonValue selfNamed = JsonValue::object();
    selfNamed["$schema"] = uri;
    selfNamed["allOf"] = JsonValue::array();
    selfNamed["allOf"].push_back(JsonValue::parse(R"({"$ref":"#/definitions/missing"})"));
    return selfNamed;
  };
  return mcp::schema::Validator::validateInstanceAgainstSchema(caseJson.at("schema"), caseJson.at("instance"), options);
}

auto writeFile(const std::string &path, const std::string &text) -> void
{
  std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

auto readFile(const std::string &path) -> std::string
{
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// Runs `work` on a thread with a kWorkerStackBytes stack and waits for it.
auto runOnWorkerStack(const std::function<void()> &work) -> void
{
  pthread_attr_t attributes {};
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, kWorkerStackBytes);
  std::function<void()> task = work;
  pthread_t thread {};
  pthread_create(
    &thread,
    &attributes,
    [](void *argument) -> void *
    {
      (*static_cast<std::function<void()> *>(argument))();
      return nullptr;
    },
    &task);
  pthread_join(thread, nullptr);
  pthread_attr_destroy(&attributes);
}

auto nowMilliseconds() -> std::int64_t
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct WorkerCounts
{
  std::uint64_t tried = 0;
  std::uint64_t valid = 0;
  std::uint64_t refused = 0;
  std::uint64_t escaped = 0;
};

/// A worker process: evaluates cases from `firstSeed` until `deadline`, then writes its
/// counts and the next seed to <dir>/worker_done and exits 0. A crash ends the process.
[[noreturn]] auto runWorker(const std::string &directory, std::uint64_t firstSeed, std::chrono::steady_clock::time_point deadline) -> void
{
  static std::atomic<std::int64_t> caseStarted {0};
  static std::atomic<bool> finished {false};
  std::thread(
    []() -> void
    {
      while (!finished.load())
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const std::int64_t started = caseStarted.load();
        if (started != 0 && nowMilliseconds() - started > hangMilliseconds())
        {
          std::_Exit(kExitHang);
        }
      }
    })
    .detach();

  WorkerCounts counts;
  std::uint64_t seed = firstSeed;
  runOnWorkerStack(
    [&]() -> void
    {
      for (; std::chrono::steady_clock::now() < deadline; ++seed)
      {
        const JsonValue caseJson = drawCase(seed);
        std::string text;
        caseJson.dump(text);
        writeFile(directory + "/current.json", text);
        caseStarted = nowMilliseconds();
        ++counts.tried;
        try
        {
          const mcp::schema::ValidationResult result = validateCase(caseJson);
          ++(result.valid ? counts.valid : counts.refused);
          if (verbose())
          {
            std::cerr << "seed " << seed << ": " << (result.diagnostics.empty() ? std::string("valid") : result.diagnostics.front().message.substr(0, 160)) << '\n';
          }
        }
        catch (const std::exception &error)
        {
          ++counts.escaped;
          writeFile(directory + "/exception_" + std::to_string(seed) + ".json", text);
          std::cerr << "escaped exception, seed " << seed << ": " << error.what() << '\n';
        }
        caseStarted = 0;
      }
    });
  finished = true;
  writeFile(
    directory + "/worker_done",
    std::to_string(counts.tried) + " " + std::to_string(counts.valid) + " " + std::to_string(counts.refused) + " " + std::to_string(counts.escaped) + " " + std::to_string(seed));
  std::_Exit(0);
}

auto run(const std::string &directory, std::uint64_t firstSeed, double seconds) -> int
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
  WorkerCounts total;
  std::uint64_t crashes = 0;
  std::uint64_t hangs = 0;
  std::uint64_t seed = firstSeed;
  while (std::chrono::steady_clock::now() < deadline)
  {
    std::remove((directory + "/worker_done").c_str());
    std::remove((directory + "/current.json").c_str());
    std::cout.flush();
    std::cerr.flush();
    const pid_t worker = ::fork();
    if (worker < 0)
    {
      std::cerr << "fork failed\n";
      return 1;
    }
    if (worker == 0)
    {
      runWorker(directory, seed, deadline);
    }
    int status = 0;
    ::waitpid(worker, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
    {
      std::istringstream done(readFile(directory + "/worker_done"));
      WorkerCounts counts;
      done >> counts.tried >> counts.valid >> counts.refused >> counts.escaped >> seed;
      total.tried += counts.tried;
      total.valid += counts.valid;
      total.refused += counts.refused;
      total.escaped += counts.escaped;
      break;
    }
    const std::string current = readFile(directory + "/current.json");
    if (current.empty())
    {
      std::cerr << "a worker ended before it drew a case\n";
      return 1;
    }
    const std::uint64_t failed = JsonValue::parse(current).at("seed").as<std::uint64_t>();
    const bool hang = WIFEXITED(status) && WEXITSTATUS(status) == kExitHang;
    const std::string ending = WIFSIGNALED(status) ? "signal" + std::to_string(WTERMSIG(status)) : "exit" + std::to_string(WEXITSTATUS(status));
    writeFile(directory + (hang ? "/hang_" + std::to_string(failed) : "/crash_" + std::to_string(failed) + "_" + ending) + ".json", current);
    ++(hang ? hangs : crashes);
    std::cerr << (hang ? "hang" : "crash") << ", seed " << failed << " (" << ending << ")\n";
    total.tried += failed - seed + 1;
    seed = failed + 1;
  }
  std::cout << "schemas tried " << total.tried << ", crashes " << crashes << ", hangs " << hangs << ", escaped exceptions " << total.escaped << " (last worker: " << total.valid
            << " valid, " << total.refused << " refused), next seed " << seed << '\n';
  return crashes == 0 && hangs == 0 && total.escaped == 0 ? 0 : 1;
}

auto replay(const std::string &path) -> int
{
  const JsonValue caseJson = JsonValue::parse(readFile(path));
  int status = 0;
  runOnWorkerStack(
    [&]() -> void
    {
      try
      {
        const mcp::schema::ValidationResult result = validateCase(caseJson);
        std::cout << "valid=" << result.valid << ' ' << mcp::schema::formatDiagnostics(result).substr(0, 300) << '\n';
      }
      catch (const std::exception &error)
      {
        std::cout << "escaped exception: " << error.what() << '\n';
        status = kExitEscaped;
      }
    });
  return status;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  const std::vector<std::string> arguments(argv, argv + argc);
  if (arguments.size() == 5 && arguments[1] == "run")
  {
    return run(arguments[2], std::stoull(arguments[3]), std::stod(arguments[4]));
  }
  if (arguments.size() == 3 && arguments[1] == "replay")
  {
    return replay(arguments[2]);
  }
  std::cerr << "usage: mcp_sdk_schema_fuzz run <dir> <first-seed> <seconds>\n"
               "       mcp_sdk_schema_fuzz replay <case.json>\n";
  return 2;
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers, cppcoreguidelines-avoid-c-arrays, modernize-avoid-c-arrays,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-no-recursion, readability-function-cognitive-complexity)

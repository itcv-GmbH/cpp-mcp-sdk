#pragma once

#include <string>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/schema/pinned_schema_metadata.hpp>
#include <mcp/schema/schema_validation_options.hpp>
#include <mcp/schema/tool_schema_kind.hpp>
#include <mcp/schema/validation_result.hpp>

namespace mcp::schema
{

using JsonValue = jsoncons::json;

class MCP_SDK_EXPORT Validator
{
public:
  static auto loadPinnedMcpSchema() -> Validator;

  /**
   * @brief Loads the pinned MCP schema matching a protocol revision.
   *
   * Revisions at or after 2026-07-28 load the modern (stateless) schema
   * document; everything earlier loads the legacy document. Same wire
   * semantics as loadPinnedMcpSchema() for the legacy era.
   */
  static auto loadPinnedMcpSchemaForRevision(std::string_view protocolVersion) -> Validator;

  /**
   * @brief Loads the vendored io.modelcontextprotocol/tasks extension schema
   * (ext-tasks `schema/2026-07-28/schema.json`).
   *
   * Use validateInstance() with its definitions (`GetTaskResult`,
   * `CreateTaskResult`, `TaskStatusNotification`, ...). Message parsing
   * already validates task messages against this document.
   */
  static auto loadTasksExtensionSchema() -> Validator;

  /**
   * @brief Validates an instance against a definition of this schema document.
   *
   * An instance nested deeper than kMaxJsonNestingDepth, or one whose
   * evaluation would apply subschemas deeper than kDefaultMaxSchemaDepth or
   * compare values nested deeper than kMaxComparedNestingDepth, fails with a
   * diagnostic instead of being evaluated.
   */
  auto validateInstance(const JsonValue &instance, std::string_view definitionName = "JSONRPCMessage") const -> ValidationResult;
  auto validateMcpMethodMessage(const JsonValue &messageJson) const -> ValidationResult;

  /**
   * @brief Validates a tool schema against the legacy (2025-11-25) object-root
   * restrictions. Equivalent to validateToolSchema(schemaObject, kind, {}).
   */
  auto validateToolSchema(const JsonValue &schemaObject, ToolSchemaKind kind = ToolSchemaKind::kInput) const -> ValidationResult;

  /**
   * @brief Validates a tool schema with explicit mode, budgets, and external
   * `$ref` resolution.
   *
   * Legacy mode keeps the strict 2025-11-25 object-root shape. Modern mode
   * accepts any JSON Schema 2020-12 keyword combination (root `type:
   * "object"` still required for input schemas) and resolves external
   * `$ref`s through `options.resolver`, failing with diagnostics when a
   * target is missing, cyclic beyond budget, or resource limits are hit.
   *
   * Both modes refuse, with a diagnostic, a schema the evaluator cannot
   * apply within bounded recursion: a reference cycle that applies
   * subschemas to the same instance location (reference cycles that
   * descend into the instance, such as a tree node referring to itself
   * through `properties` or `items`, remain valid), references nesting
   * subschema applications deeper than `options.budget.maxSchemaDepth`,
   * a `$schema` below a document root that is not the exact identifier of
   * the document's dialect (another dialect, or another spelling of the
   * same one), a referenced document of another dialect than the root
   * (except the dialect meta-schemas), and, in drafts 4, 6 and 7,
   * references that cycle through the content of unknown keywords.
   *
   * They also refuse the identifiers whose resolution the JSON Schema
   * drafts leave undefined or open: a URI that identifies more than one
   * schema (`$id`, `$anchor`, `$dynamicAnchor`, or a draft 4, 6 or 7
   * identifier with a plain-name fragment), and, in drafts 4, 6 and 7, an
   * identifier with a JSON pointer fragment, an identifier with a fragment
   * of another document than its base URI, and an identifier in the content
   * of an unknown keyword. A reference resolves to a schema the compile
   * reaches or to a document `options.resolver` supplied: a reference to an
   * embedded `$id` at a position the dialect never compiles (an unknown
   * keyword in 2019-09 and later, `contentSchema`, a draft 4 `$id`) fails,
   * and so does an external reference whose URI has a query component.
   * `options.resolver` is never asked for a meta-schema of a supported
   * dialect, however its URI is spelled.
   *
   * Both modes refuse, too, the constructs whose compile the validator does
   * not reproduce: a member name with a percent-encoded octet (`%` and two
   * hexadecimal digits) in a map of subschemas (`properties`, `$defs`,
   * `definitions`, `patternProperties`, `dependentSchemas`, `dependencies`)
   * or, in drafts 4, 6 and 7, in unknown-keyword content, when a reference
   * of the schema has a JSON pointer fragment; a keyword the evaluator reads
   * as another JSON type than its value has (a reference, identifier, anchor
   * or `$schema` that is not a string, a `$recursiveAnchor` or `uniqueItems`
   * that is not a boolean, a `pattern` or `format` that is not a string, a
   * `required`, `dependentRequired` or `dependencies` list with an element
   * that is not a string, a `minContains` or `maxContains` that is not a
   * number, a draft 4 `exclusiveMinimum` or `exclusiveMaximum` that is not a
   * boolean); and a `pattern` or `patternProperties` regular expression
   * longer than kMaxPatternLength or with groups nested deeper than
   * kMaxPatternGroupDepth (isPatternWithinBounds()). A `$schema` that names a
   * supported dialect in another spelling than jsoncons expects (without or
   * with a trailing `#`, or `https` for draft 7) is compiled as that
   * dialect's exact identifier.
   */
  auto validateToolSchema(const JsonValue &schemaObject, ToolSchemaKind kind, const SchemaValidationOptions &options) const -> ValidationResult;

  /**
   * @brief Validates an instance against a compiled tool schema with budget
   * and `$ref`-resolution behavior as for validateToolSchema.
   *
   * Every failure, including a schema refused as described for
   * validateToolSchema and a malformed keyword value that only evaluation
   * detects, is reported as a diagnostic; malformed input never throws.
   * An instance nested deeper than kMaxJsonNestingDepth, one whose
   * evaluation would apply subschemas deeper than
   * `options.budget.maxSchemaDepth` (or whose nesting along the schema's
   * recursion is too large to check within a bounded number of steps), and
   * one whose evaluation could compare values nested deeper than
   * kMaxComparedNestingDepth fail with a diagnostic instead of being
   * evaluated.
   */
  static auto validateInstanceAgainstSchema(const JsonValue &schemaObject, const JsonValue &instance, const SchemaValidationOptions &options = {}) -> ValidationResult;

  auto metadata() const noexcept -> const PinnedSchemaMetadata &;

private:
  JsonValue schemaDocument_;
  PinnedSchemaMetadata metadata_;
};

/**
 * @brief Whether the validator compiles `pattern` as a `pattern` or
 * `patternProperties` regular expression: at most kMaxPatternLength bytes, with
 * groups (`(`, `(?:`, `(?=`, `(?!`) nested at most kMaxPatternGroupDepth deep.
 *
 * The standard library compiles and matches a regular expression with
 * recursion that grows with its length and group nesting; within these bounds
 * it fits a worker thread's stack. An escaped parenthesis opens no group; one
 * within a character class counts as opening a group, which over-estimates the
 * nesting the same way for every standard library.
 */
MCP_SDK_EXPORT auto isPatternWithinBounds(std::string_view pattern) noexcept -> bool;

}  // namespace mcp::schema

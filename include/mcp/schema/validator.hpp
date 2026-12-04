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
   */
  auto validateToolSchema(const JsonValue &schemaObject, ToolSchemaKind kind, const SchemaValidationOptions &options) const -> ValidationResult;

  /**
   * @brief Validates an instance against a compiled tool schema with budget
   * and `$ref`-resolution behavior as for validateToolSchema.
   */
  static auto validateInstanceAgainstSchema(const JsonValue &schemaObject, const JsonValue &instance, const SchemaValidationOptions &options = {}) -> ValidationResult;

  auto metadata() const noexcept -> const PinnedSchemaMetadata &;

private:
  JsonValue schemaDocument_;
  PinnedSchemaMetadata metadata_;
};

}  // namespace mcp::schema

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/schema/schema_validation_budget.hpp>

namespace mcp::schema
{

/**
 * @brief Schema validation era, mirroring the protocol revision split.
 *
 * Revisions up to 2025-11-25 restricted tool input/output schemas to a
 * strict object-root shape; starting with 2026-07-28 any JSON Schema
 * 2020-12 keyword combination is permitted (with `type: "object"` still
 * required at the root of input schemas).
 */
enum class ToolSchemaMode : std::uint8_t
{
  /// Revisions 2025-11-25 and earlier: strict object-root tool schemas.
  kLegacy,

  /// Revisions 2026-07-28 and later: arbitrary JSON Schema 2020-12 keywords.
  kModern,
};

/// The first protocol revision using the loosened modern schema rules.
inline constexpr std::string_view kModernProtocolRevision = "2026-07-28";

/**
 * @brief Deterministic resolver for external `$ref` targets.
 *
 * Maps a canonical absolute document URI (fragment stripped) to the schema
 * document it names. Implementations MUST be deterministic and MUST NOT
 * perform network I/O; the SDK itself never fetches remote schemas and
 * rejects external `$ref`s when no resolver is supplied.
 */
using SchemaDocumentResolver = std::function<jsoncons::json(const std::string &documentUri)>;

/**
 * @brief Options controlling tool-schema and instance validation.
 */
struct SchemaValidationOptions
{
  /// Validation era determining which schema shapes are accepted.
  ToolSchemaMode mode = ToolSchemaMode::kLegacy;

  /// Resource limits applied while compiling the schema.
  SchemaValidationBudget budget;

  /// Resolver for external `$ref` documents. External refs fail validation
  /// with a diagnostic when this is empty.
  SchemaDocumentResolver resolver;

  /// Base URI used to resolve relative `$ref`s in the root schema.
  /// Empty uses the root schema's `$id` (or rejects unresolvable relatives).
  std::string rootDocumentUri;
};

/**
 * @brief Selects the tool-schema mode for a protocol revision.
 *
 * Revisions at or after 2026-07-28 use the modern (loosened) schema rules;
 * everything earlier keeps the legacy object-root restrictions.
 */
MCP_SDK_EXPORT auto toolSchemaModeForProtocolVersion(std::string_view protocolVersion) -> ToolSchemaMode;

}  // namespace mcp::schema

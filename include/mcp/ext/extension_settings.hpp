#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::ext
{

/// Settings member carrying an extension's revision (SEP-3392).
inline constexpr std::string_view kExtensionRevisionKey = "revision";

/**
 * @brief Validates a peer's `extensions` capability object on receipt:
 * entries whose identifier is not a valid extension identifier and entries
 * whose settings are not an object are dropped. A non-object input yields
 * an empty map.
 */
MCP_SDK_EXPORT auto sanitizeExtensions(const jsoncons::json &extensions) -> sdk::ExtensionsMap;

/// Map overload of sanitizeExtensions.
MCP_SDK_EXPORT auto sanitizeExtensions(const sdk::ExtensionsMap &extensions) -> sdk::ExtensionsMap;

/**
 * @brief SEP-3392 revision rule: settings without `revision` are the
 * initial revision and accepted; a string `revision` is accepted only when
 * listed in @p knownRevisions; any other `revision` value is refused.
 */
MCP_SDK_EXPORT auto isRevisionKnown(const jsoncons::json &settings, const std::vector<std::string> &knownRevisions) -> bool;

}  // namespace mcp::ext

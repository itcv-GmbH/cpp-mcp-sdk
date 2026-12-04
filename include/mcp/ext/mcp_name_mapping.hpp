#pragma once

#include <string>

namespace mcp::ext
{

/**
 * @brief Binds an extension request method to the `params` member whose
 * string value the Streamable HTTP `Mcp-Name` header mirrors (2026-07-28,
 * SEP-2243), for example `{"tasks/get", "taskId"}`.
 *
 * The core mappings (`tools/call` and `prompts/get` -> `name`,
 * `resources/read` -> `uri`) are built in and cannot be registered.
 */
struct McpNameMapping
{
  /// The extension method; must be one of the descriptor's `methods`.
  std::string method;
  /// Top-level `params` member whose string value feeds the header.
  std::string paramsField;
};

}  // namespace mcp::ext

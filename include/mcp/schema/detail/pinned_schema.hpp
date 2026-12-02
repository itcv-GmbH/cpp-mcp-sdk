#pragma once

#include <string_view>

#include <mcp/export.hpp>

namespace mcp::schema::detail
{

MCP_SDK_EXPORT auto pinnedSchemaJson() -> std::string_view;
MCP_SDK_EXPORT auto pinnedSchemaSourcePath() -> std::string_view;

/// 2026-07-28 (modern/stateless) revision of the pinned MCP schema.
MCP_SDK_EXPORT auto pinnedModernSchemaJson() -> std::string_view;
MCP_SDK_EXPORT auto pinnedModernSchemaSourcePath() -> std::string_view;

/// Vendored io.modelcontextprotocol/tasks extension schema (ext-tasks
/// `schema/2026-07-28/schema.json`).
MCP_SDK_EXPORT auto pinnedTasksExtensionSchemaJson() -> std::string_view;
MCP_SDK_EXPORT auto pinnedTasksExtensionSchemaSourcePath() -> std::string_view;

}  // namespace mcp::schema::detail

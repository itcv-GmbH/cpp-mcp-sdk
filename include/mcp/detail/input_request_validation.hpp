#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::detail
{

/// Validates a form-mode elicitation `requestedSchema` object against MCP's
/// restricted flat primitive property subset (strings, numbers/integers,
/// booleans, single-select enums, and untitled/titled multi-select enums),
/// rejecting `$ref`/`$defs`/unsupported keywords and compiling the schema to
/// catch malformed keywords or unknown dialects before any callback runs.
/// Returns `std::nullopt` when valid, or a diagnostic message otherwise.
[[nodiscard]] MCP_SDK_EXPORT auto validateFormRequestedSchemaObject(const jsonrpc::JsonValue &requestedSchema) -> std::optional<std::string>;

/// Validates `params.requestedSchema` for a form-mode `elicitation/create`
/// request. Returns `std::nullopt` when valid, or a diagnostic message.
[[nodiscard]] MCP_SDK_EXPORT auto validateFormRequestedSchema(const jsonrpc::JsonValue &params) -> std::optional<std::string>;

/// Returns `true` when `content` is a JSON object whose property values are
/// valid MCP form elicitation values (string, finite number/integer, boolean,
/// or array of strings for multi-select enums).
[[nodiscard]] MCP_SDK_EXPORT auto validateFormResultContent(const jsonrpc::JsonValue &content) -> bool;
/// Validates accepted form-mode elicitation `content` against `requestedSchema`
/// using the JSON Schema validator. Returns `std::nullopt` when valid, or
/// formatted diagnostics otherwise.
[[nodiscard]] MCP_SDK_EXPORT auto validateFormResultContentAgainstSchema(const jsonrpc::JsonValue &requestedSchema, const jsonrpc::JsonValue &content)
  -> std::optional<std::string>;

/// Validates a URL-mode elicitation target URL: must be a well-formed absolute
/// `http://` or `https://` URL without whitespace, control characters, or
/// userinfo (`@`). Rejects `javascript:`, `file:`, `data:`, `ftp:`, and
/// relative URLs.
[[nodiscard]] MCP_SDK_EXPORT auto isValidAbsoluteUrlForElicitation(std::string_view url) -> bool;

/// Validates `sampling/createMessage` request semantics (messages array, valid
/// roles, `sampling.tools` capability gating for `tools`/`toolChoice`,
/// tool_result-only user messages, and balanced tool_use/tool_result sequence).
[[nodiscard]] MCP_SDK_EXPORT auto validateSamplingRequestSemantics(bool samplingToolsEnabled, const jsonrpc::JsonValue &params) -> std::optional<std::string>;

/// Validates a serialized modern (2026-07-28) `ElicitResult` against the
/// pinned MCP schema. Returns `std::nullopt` when valid, or diagnostics.
[[nodiscard]] MCP_SDK_EXPORT auto validateModernElicitResultSchema(const jsonrpc::JsonValue &result) -> std::optional<std::string>;

/// Validates a serialized modern (2026-07-28) `CreateMessageResult` against the
/// pinned MCP schema. Returns `std::nullopt` when valid, or diagnostics.
[[nodiscard]] MCP_SDK_EXPORT auto validateModernCreateMessageResultSchema(const jsonrpc::JsonValue &result) -> std::optional<std::string>;

/// Validates a `sampling/createMessage` entry of `inputRequests` (`method`
/// plus `params`) against the pinned modern (2026-07-28)
/// `CreateMessageRequest`. Returns `std::nullopt` when valid, or diagnostics.
[[nodiscard]] MCP_SDK_EXPORT auto validateModernCreateMessageRequestSchema(const jsonrpc::JsonValue &request) -> std::optional<std::string>;

/// Returns `true` when `uri` starts with `file://`.
[[nodiscard]] MCP_SDK_EXPORT auto isFileUri(std::string_view uri) noexcept -> bool;

}  // namespace mcp::detail

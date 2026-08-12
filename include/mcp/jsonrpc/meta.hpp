#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/meta/trace_context.hpp>
#include <mcp/jsonrpc/notification.hpp>
#include <mcp/jsonrpc/request.hpp>
#include <mcp/jsonrpc/success_response.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::jsonrpc::meta
{

/**
 * @brief OpenTelemetry trace context `_meta` keys.
 *
 * Reserved by the 2026-07-28 revision (spec basic/index.md, "_meta" section)
 * for W3C Trace Context / W3C Baggage propagation. As the exception to the
 * prefixed-key rule, these keys are unprefixed.
 */
inline constexpr std::string_view kTraceParentKey = "traceparent";
inline constexpr std::string_view kTraceStateKey = "tracestate";
inline constexpr std::string_view kBaggageKey = "baggage";

/**
 * @brief Checks a `_meta` key against the spec key-name grammar.
 *
 * A valid key is an optional prefix (dot-separated labels followed by a
 * slash, each label starting with a letter and ending with a letter or
 * digit) followed by a name (alphanumeric at both ends; interior characters
 * may be alphanumerics, hyphens, underscores, or dots). An empty name after
 * a valid prefix is permitted; a wholly empty key is not.
 */
[[nodiscard]] MCP_SDK_EXPORT auto isValidMetaKey(std::string_view key) noexcept -> bool;

/**
 * @brief Merges `additions` into `target` without dropping existing keys.
 *
 * Decorators use this so protocol-level metadata added to a request or
 * result never deletes caller/application metadata (trace context, vendor
 * extension keys, definition metadata).
 *
 * Semantics:
 * - Keys absent from `target` are inserted (in `additions` order).
 * - Keys present in both as JSON objects are merged recursively.
 * - Keys present in both where at least one value is not an object keep the
 *   existing `target` value.
 *
 * @throws std::invalid_argument if `target` or `additions` is not a JSON object.
 */
MCP_SDK_EXPORT auto mergeMeta(JsonValue &target, const JsonValue &additions) -> void;

/**
 * @brief Move variant of mergeMeta, avoiding a copy of `additions`.
 */
MCP_SDK_EXPORT auto mergeMeta(JsonValue &target, JsonValue &&additions) -> void;

/**
 * @brief Sets a single key on `meta` without dropping other metadata.
 *
 * Equivalent to mergeMeta(meta, JsonValue::parse("{\"<key>\":...}")) but
 * without re-parsing: inserts `value` at `key` when absent, deep-merges when
 * both are objects, and otherwise keeps the existing value.
 *
 * @throws std::invalid_argument if `meta` is not a JSON object.
 */
MCP_SDK_EXPORT auto setMetaKey(JsonValue &meta, std::string_view key, JsonValue value) -> void;

/**
 * @brief Returns the `_meta` object of a request, or nullptr when absent or
 * not an object. Never validates or modifies the parsed message (transparent
 * passthrough).
 */
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(const Request &request) -> const JsonValue *;

/// @copydoc metaOf(const Request &)
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(Request &request) -> JsonValue *;

/// @copydoc metaOf(const Request &)
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(const Notification &notification) -> const JsonValue *;

/// @copydoc metaOf(const Request &)
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(Notification &notification) -> JsonValue *;

/// @copydoc metaOf(const Request &)
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(const SuccessResponse &response) -> const JsonValue *;

/// @copydoc metaOf(const Request &)
[[nodiscard]] MCP_SDK_EXPORT auto metaOf(SuccessResponse &response) -> JsonValue *;

/**
 * @brief Returns a mutable `_meta` object, attaching one to the request when
 * absent.
 *
 * Creates `params` (as an object) and `params["_meta"]` (as an object) when
 * missing. Replaces a non-object `_meta` with an object — a message whose
 * `_meta` is not an object is malformed and holds no metadata to preserve.
 *
 * @throws std::invalid_argument when `params` exists but is not an object or
 * `_meta` exists but is not an object.
 */
MCP_SDK_EXPORT auto obtainMeta(Request &request) -> JsonValue &;

/// @copydoc obtainMeta(Request &)
MCP_SDK_EXPORT auto obtainMeta(Notification &notification) -> JsonValue &;

/// @copydoc obtainMeta(Request &)
MCP_SDK_EXPORT auto obtainMeta(SuccessResponse &response) -> JsonValue &;

/**
 * @brief W3C Trace Context syntax check for `traceparent`.
 *
 * Grammar: `version "-" trace-id "-" parent-id "-" trace-flags` with
 * lowercase hexadecimal (HEXDIGLC); trace-id and parent-id must not be all
 * zeros and `version` must not be `ff`.
 */
[[nodiscard]] MCP_SDK_EXPORT auto isValidTraceParent(std::string_view value) noexcept -> bool;

/**
 * @brief W3C Trace Context syntax check for `tracestate`.
 *
 * Per the REC ABNF: comma-separated list-members (at most 32), with
 * optional whitespace tolerated around separators and wholly-whitespace
 * members accepted; `key` is a `simple-key` starting with a lowercase
 * letter (up to 256 characters of `[a-z0-9_\\-*\\/]`) or a multi-tenant key
 * `tenant-id "@" system-id` (tenant up to 241 characters starting with a
 * lowercase letter or digit; system up to 14 characters starting with a
 * lowercase letter); `value` is 0-256 characters of printable ASCII
 * excluding comma and equals (space allowed). No total-length rejection.
 */
[[nodiscard]] MCP_SDK_EXPORT auto isValidTraceState(std::string_view value) noexcept -> bool;

/**
 * @brief W3C Baggage syntax check for `baggage`.
 *
 * Per the CR ABNF: one required `key=value` list-member followed by up to
 * 179 more, separated by optional whitespace and commas; members may carry
 * `;`-separated properties, each a key or a `key=value` pair; keys are
 * RFC 7230 tokens; values are US-ASCII excluding CTLs, whitespace, `"`, `,`,
 * `;`, and backslash (equals is allowed). Empty or whitespace-only input
 * and trailing separators are invalid.
 */
[[nodiscard]] MCP_SDK_EXPORT auto isValidBaggage(std::string_view value) noexcept -> bool;

/**
 * @brief Typed trace context carried in `_meta` (defined in
 * mcp/jsonrpc/meta/trace_context.hpp).
 */

/**
 * @brief Reads trace context from a `_meta` object without validation.
 *
 * Transparent passthrough: values are returned exactly as received (when
 * present and strings); malformed or non-string values are handled as
 * absent and are never modified. The caller asserts `meta` is an object.
 */
[[nodiscard]] MCP_SDK_EXPORT auto extractTraceContext(const JsonValue &meta) -> TraceContext;

/**
 * @brief Writes trace context into a `_meta` object.
 *
 * Only the fields present in `context` are written; other `_meta` keys are
 * untouched. Values are syntax-checked with @ref isValidTraceParent,
 * @ref isValidTraceState, and @ref isValidBaggage before being written —
 * malformed values throw rather than being emitted.
 *
 * @throws std::invalid_argument when `meta` is not an object or any present
 * trace field fails its W3C syntax check.
 */
MCP_SDK_EXPORT auto setTraceContext(JsonValue &meta, const TraceContext &context) -> void;

/// @brief Syntax-checked single-field setter; @see setTraceContext.
MCP_SDK_EXPORT auto setTraceParent(JsonValue &meta, std::string_view value) -> void;

/// @brief Syntax-checked single-field setter; @see setTraceContext.
MCP_SDK_EXPORT auto setTraceState(JsonValue &meta, std::string_view value) -> void;

/// @brief Syntax-checked single-field setter; @see setTraceContext.
MCP_SDK_EXPORT auto setBaggage(JsonValue &meta, std::string_view value) -> void;

/**
 * @brief Removes the three trace context keys from `meta`.
 */
MCP_SDK_EXPORT auto clearTraceContext(JsonValue &meta) -> void;

}  // namespace mcp::jsonrpc::meta

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/client_capability_kinds.hpp>
#include <mcp/mrtr/create_message_request.hpp>
#include <mcp/mrtr/elicit_request.hpp>
#include <mcp/mrtr/elicit_result.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/mrtr/list_roots_request.hpp>
#include <mcp/mrtr/types.hpp>

namespace mcp::mrtr
{

/**
 * @brief Classifies the `resultType` of a result object.
 *
 * A missing `resultType` is treated as `"complete"` for backward
 * compatibility with servers implementing earlier protocol revisions.
 * Returns `false` and sets `error` when `result` is not an object or
 * `resultType` is present but not a string.
 */
MCP_SDK_EXPORT auto classifyResultType(const jsonrpc::JsonValue &result, ResultKind *kind, std::string *error = nullptr) -> bool;

/**
 * @brief Converts a result kind back to its wire value. `kOther` yields the
 * empty string (extension values are preserved by the caller).
 */
MCP_SDK_EXPORT auto resultKindToString(ResultKind kind) -> std::string_view;

/**
 * @brief Parses an `InputRequiredResult` from a result object.
 *
 * Validates the schema of the modern multi round-trip result: `resultType`
 * must be `"input_required"` when present, `inputRequests` must be an object
 * of well-formed request objects, `requestState` must be a string, and at
 * least one of `inputRequests`/`requestState` must be present. Returns
 * `false` and sets `error` for malformed input.
 */
MCP_SDK_EXPORT auto parseInputRequiredResult(const jsonrpc::JsonValue &result, InputRequiredResult &out, std::string *error = nullptr) -> bool;

/**
 * @brief Serializes an `InputRequiredResult` into its wire object, including
 * `resultType: "input_required"`.
 *
 * Throws `std::invalid_argument` when neither `inputRequests` nor
 * `requestState` is present (schema violation).
 */
MCP_SDK_EXPORT auto serializeInputRequiredResult(const InputRequiredResult &inputRequired, jsonrpc::JsonValue &out) -> void;

/**
 * @brief The kinds of server input requests (`inputRequests` values).
 */
enum class InputRequestKind : std::uint8_t
{
  kElicit,
  kSampling,
  kRoots,
  kOther,
};

/**
 * @brief Classifies an `inputRequests` value: an object with a string
 * `method` that is one of `elicitation/create`, `sampling/createMessage`,
 * `roots/list` (`kOther` for anything else). `params` must be an object when
 * present. Returns `false` for structurally malformed values.
 */
MCP_SDK_EXPORT auto classifyInputRequest(const jsonrpc::JsonValue &requestValue, InputRequestKind *kind, std::string *error = nullptr) -> bool;

/**
 * @brief Parses a modern `elicitation/create` request value. `mode` defaults
 * to form; `elicitationId` is optional in the 2026-07-28 revision (it is not
 * required for URL mode anymore).
 */
MCP_SDK_EXPORT auto parseElicitRequest(const jsonrpc::JsonValue &requestValue, ElicitRequest &out, std::string *error = nullptr) -> bool;

/**
 * @brief Serializes an `ElicitResult` response value (`action` + optional
 * `content` for accepted form-mode submissions).
 */
MCP_SDK_EXPORT auto serializeElicitResult(const ElicitResult &result, jsonrpc::JsonValue &out) -> void;

/**
 * @brief Parses a deprecated `roots/list` request value.
 */
MCP_SDK_EXPORT auto parseListRootsRequest(const jsonrpc::JsonValue &requestValue, ListRootsRequest &out, std::string *error = nullptr) -> bool;

/**
 * @brief Parses a deprecated `sampling/createMessage` request value
 * (params preserved verbatim).
 */
MCP_SDK_EXPORT auto parseCreateMessageRequest(const jsonrpc::JsonValue &requestValue, CreateMessageRequest &out, std::string *error = nullptr) -> bool;

/**
 * @brief Validates every value of an `InputRequests` map (well-formed request
 * objects with a known method). Returns `false` and sets `error` for
 * malformed or unknown entries.
 */
MCP_SDK_EXPORT auto validateInputRequests(const InputRequests &requests, std::string *error = nullptr) -> bool;

/**
 * @brief Adds `inputResponses` and/or `requestState` to the params of a
 * retried request (schema-correct multi round-trip retry).
 *
 * The original params are preserved. `inputResponses` is only written when
 * non-empty; `requestState` only when present (a retry MUST NOT include
 * `requestState` the server never sent). Returns `false` when `params` is
 * not an object.
 */
MCP_SDK_EXPORT auto addRetryInputs(jsonrpc::JsonValue &params, const InputResponses &responses, std::optional<std::string_view> requestState, std::string *error = nullptr) -> bool;

/**
 * @brief Extracts and validates `inputResponses`/`requestState` from params
 * of a retried request: `inputResponses` must be an object whose values are
 * objects, `requestState` must be a string. Returns `false` and sets `error`
 * for malformed input.
 */
MCP_SDK_EXPORT auto extractRetryInputs(const jsonrpc::JsonValue &params, InputResponses &responses, std::optional<RequestState> &requestState, std::string *error = nullptr)
  -> bool;

/**
 * @brief Cross-checks a client's `inputResponses` against the server's
 * `inputRequests` of the same round. Unknown response keys are a protocol
 * error (reported via `*unknown`); missing keys are reported via `*missing`
 * (the server SHOULD re-request missing input rather than fail). Returns
 * `false` and sets `error` when unknown keys exist.
 */
MCP_SDK_EXPORT auto checkInputResponseKeys(const InputResponses &responses,
                                           const InputRequests &expectedRequests,
                                           std::vector<std::string> &missing,
                                           std::vector<std::string> &unknown,
                                           std::string *error = nullptr) -> bool;

/**
 * @brief Detects duplicate object member keys in raw JSON text.
 *
 * jsoncons silently keeps the first occurrence of a duplicate key when
 * parsing, so duplicate keys are only observable at the wire level. Returns
 * `true` and sets `duplicateKey` when a duplicate member name is found at
 * any object nesting level; `false` otherwise or for unparseable input
 * (callers should fall back to rejecting the payload on parse failure).
 */
MCP_SDK_EXPORT auto hasDuplicateObjectKeys(std::string_view jsonText, std::string *duplicateKey = nullptr) -> bool;

/**
 * @brief Extracts the client capability kinds declared in
 * `io.modelcontextprotocol/clientCapabilities` (`_meta`). The shape is
 * `{ "elicitation": { "form": {...}, "url": {...} }, "sampling": {...},
 * "roots": {...} }`; an empty `elicitation` object declares form mode only.
 */
MCP_SDK_EXPORT auto parseClientCapabilityKinds(const jsonrpc::JsonValue &clientCapabilities, ClientCapabilityKinds &kinds) -> void;

/**
 * @brief Whether the client declared support for an input request kind.
 */
MCP_SDK_EXPORT auto supportsInputRequest(InputRequestKind kind, const ClientCapabilityKinds &kinds) -> bool;

/**
 * @brief Whether the client declared support for a specific elicitation mode.
 */
MCP_SDK_EXPORT auto supportsElicitationMode(ElicitationMode mode, const ClientCapabilityKinds &kinds) -> bool;

/**
 * @brief Whether a client request method may legally carry an
 * `input_required` result (2026-07-28 spec: `prompts/get`,
 * `resources/read`, `tools/call`). Servers MUST NOT send `input_required`
 * results on any other client request.
 */
[[nodiscard]] MCP_SDK_EXPORT auto isInputRequiredSupportedMethod(std::string_view method) noexcept -> bool;

}  // namespace mcp::mrtr

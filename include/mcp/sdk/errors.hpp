#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <jsoncons/json.hpp>

namespace mcp
{
namespace sdk
{
/**
 * @brief MCP SDK error codes and structures.
 *
 * @section Exceptions
 *
 * @subsection JSON-RPC Error Codes
 * These error codes map between MCP protocol errors and JSON-RPC responses:
 * - kParseError (-32700): Invalid JSON received
 * - kInvalidRequest (-32600): Request object is malformed
 * - kMethodNotFound (-32601): Method does not exist
 * - kInvalidParams (-32602): Invalid method parameters
 * - kInternalError (-32603): Internal JSON-RPC error
 * - kResourceNotFound (-32002): Resource not found (legacy revisions up to 2025-11-25)
 * - kUrlElicitationRequired (-32042): URL elicitation required (legacy; grandfathered
 *   in the implementation-defined range under the 2026-07-28 error-code allocation policy)
 * - kResourceNotFoundModern (-32602): Resource not found for the 2026-07-28 revision,
 *   mapped to Invalid Params per the spec
 * - kHeaderMismatch (-32020): HTTP header/body mismatch or missing required headers
 *   (2026-07-28 revision; pre-revision allocation -32001 under kLegacyHeaderMismatch)
 * - kMissingRequiredClientCapability (-32021): Server requires a capability the client
 *   did not declare (2026-07-28 revision; pre-revision allocation -32003 under
 *   kLegacyMissingRequiredClientCapability)
 * - kUnsupportedProtocolVersion (-32022): Requested protocol version unsupported
 *   (2026-07-28 revision; pre-revision allocation -32004 under
 *   kLegacyUnsupportedProtocolVersion)
 *
 * Under the 2026-07-28 error-code allocation policy the -32020..-32099 band is
 * reserved for the MCP specification, while -32000..-32019 remains
 * implementation-defined (existing SDK usage is grandfathered). The kLegacy*
 * constants preserve the pre-2026-07-28 numeric behavior under explicit names
 * for legacy-mode code paths.
 *
 * @subsection Error Code vs C++ Exception
 * - Protocol errors (kMethodNotFound, kInvalidParams) are returned as ErrorResponse objects
 * - Parse errors (kParseError) are thrown as MessageValidationError
 * - System errors (transport failures) are thrown as std::runtime_error
 *
 * @subsection JsonRpcError Structure
 * The JsonRpcError struct is used for JSON-RPC error responses:
 * - code: One of the JsonRpcErrorCode values or application-defined
 * - message: Human-readable error description
 * - data: Optional additional error data (jsoncons::json)
 *
 * This structure is noexcept-copyable and noexcept-movable.
 */
enum class JsonRpcErrorCode : std::int16_t
{
  kParseError = -32700,
  kInvalidRequest = -32600,
  kMethodNotFound = -32601,
  kInvalidParams = -32602,
  kInternalError = -32603,
  kResourceNotFound = -32002,
  kUrlElicitationRequired = -32042,
  // 2026-07-28 revision: -32020..-32099 is spec-reserved.
  // kResourceNotFound (-32002) is replaced by kInvalidParams (-32602) for
  // modern peers but stays reserved and is retained for legacy peers.
  kHeaderMismatch = -32020,
  kMissingRequiredClientCapability = -32021,
  kUnsupportedProtocolVersion = -32022,

  // Pre-2026-07-28 allocations, preserved under explicit legacy names for
  // legacy-mode code paths.
  kLegacyHeaderMismatch = -32001,
  kLegacyMissingRequiredClientCapability = -32003,
  kLegacyUnsupportedProtocolVersion = -32004,

  // 2026-07-28 revision: resource-not-found maps to Invalid Params (-32602).
  kResourceNotFoundModern = -32602,
};

struct JsonRpcError
{
  std::int32_t code = static_cast<std::int32_t>(JsonRpcErrorCode::kInternalError);
  std::string message;
  std::optional<jsoncons::json> data;
};

}  // namespace sdk

// Deprecated: Backwards compatibility aliases
using sdk::JsonRpcError;
using sdk::JsonRpcErrorCode;

}  // namespace mcp

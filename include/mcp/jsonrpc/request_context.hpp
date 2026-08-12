#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/sdk/version.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief Context for processing a JSON-RPC request.
 *
 * @note For stateless ("modern", 2026-07-28+) requests the transport populates
 * the per-request metadata fields (clientCapabilities, clientInfo, logLevel)
 * from the request body `_meta`; `sessionId` is unset for such requests.
 */
struct RequestContext
{
  /**
   * @brief The effective MCP protocol version for this request.
   * @default kProtocolVersion20251125, the latest session-based revision;
   * modern transports overwrite it from each request's `_meta`.
   */
  std::string protocolVersion = std::string(sdk::kProtocolVersion20251125);

  /**
   * @brief Optional session ID for the request.
   *
   * Set only for legacy (session-based) requests. Stateless requests never
   * carry or create a session.
   */
  std::optional<std::string> sessionId;

  /**
   * @brief Optional authentication context for the request.
   */
  std::optional<std::string> authContext;

  /**
   * @brief Client capabilities declared in the modern request `_meta`
   * (`io.modelcontextprotocol/clientCapabilities`). Absent for legacy requests.
   */
  std::optional<jsoncons::json> clientCapabilities;

  /**
   * @brief Client info declared in the modern request `_meta`
   * (`io.modelcontextprotocol/clientInfo`). Absent for legacy requests.
   */
  std::optional<jsoncons::json> clientInfo;

  /**
   * @brief Per-request log level declared in the modern request `_meta`
   * (`io.modelcontextprotocol/logLevel`). Absent when not supplied.
   */
  std::optional<std::string> logLevel;

  /**
   * @brief HTTP request headers for transport-aware validation.
   *
   * Populated by the Streamable HTTP transport. Other transports leave this
   * empty. Header names retain their wire spelling; consumers must compare
   * them case-insensitively.
   */
  std::vector<std::pair<std::string, std::string>> transportHeaders;

  /**
   * @brief Address of the request-scoped SSE response stream.
   *
   * Set by the transport for long-lived modern streams (e.g.
   * `subscriptions/listen`) so server-side publishers can target change
   * notifications at the exact stream; consumed by the runner's outbound
   * message sender.
   */
  std::optional<std::string> streamId;
};

}  // namespace mcp::jsonrpc

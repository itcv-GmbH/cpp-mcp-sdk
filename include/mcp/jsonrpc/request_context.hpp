#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/sdk/meta.hpp>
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
   * The Streamable HTTP transport assigns it to every stateless (2026-07-28+)
   * POST request before the request is handled, and `subscriptions/listen`
   * streams are addressed the same way. Server-initiated messages sent with
   * this context (progress, log messages, custom notifications) are
   * delivered on that request's response stream, ahead of its response, by
   * the runner's outbound message sender. The router also uses it to scope
   * request ids per stateless HTTP request.
   */
  std::optional<std::string> streamId;

  /**
   * @brief Extensions the calling client declared, set by `server::Server`
   * for every request and notification it dispatches.
   *
   * Modern (2026-07-28+) requests: read from this request's
   * `_meta.io.modelcontextprotocol/clientCapabilities.extensions` only.
   * Legacy requests: the client capabilities negotiated at `initialize`.
   * Entries are validated on receipt: invalid identifiers, non-object
   * settings and settings carrying a `revision` the server does not know
   * are dropped. Read it through `mcp::ext::clientExtensionSettings`.
   */
  sdk::ExtensionsMap clientExtensions;

  /**
   * @brief The raw `params._meta` object of the request being handled, set
   * by `server::Server`; absent when the request carried no `_meta` object.
   * Peer data: treat as untrusted.
   */
  std::optional<jsoncons::json> requestMeta;
};

}  // namespace mcp::jsonrpc

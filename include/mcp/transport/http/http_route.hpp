#pragma once

#include <functional>
#include <string>

#include <mcp/transport/http/header.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

namespace mcp::transport::http
{

/**
 * @brief An additional `GET` route served next to the MCP endpoint (for
 * example a server card at `/mcp/server-card`).
 *
 * Register routes through `StreamableHttpServer::addRoute` or
 * `server::StreamableHttpServerRunnerOptions::routes`. Unregistered paths
 * keep answering 404.
 *
 * - `GET` invokes `handler`.
 * - `OPTIONS` is answered by the SDK with `204 No Content`,
 *   `Allow: GET, OPTIONS` and `optionsResponseHeaders` (for example CORS
 *   preflight headers). Preflight requests carry no credentials, so
 *   `OPTIONS` is never subject to authorization.
 * - Any other method answers `405 Method Not Allowed` with the same `Allow`.
 */
struct HttpRoute
{
  /// Absolute request path, e.g. "/mcp/server-card". Matched exactly against
  /// the request target with its query string removed. Must start with '/',
  /// must not contain '?' or '#', and must not collide with the MCP endpoint,
  /// the legacy HTTP+SSE paths or the protected resource metadata paths.
  std::string path;

  /// Produces the `GET` response. Invoked without the transport lock held.
  std::function<ServerResponse(const ServerRequest &)> handler;

  /// When true, `GET` is served before origin validation and authorization
  /// (like protected resource metadata): use it for public documents. When
  /// false, `GET` first passes the same origin policy and bearer-token
  /// authorization as the MCP endpoint.
  bool servedBeforeAuthorization = false;

  /// Headers added to the automatic `OPTIONS` response.
  HeaderList optionsResponseHeaders;
};

}  // namespace mcp::transport::http

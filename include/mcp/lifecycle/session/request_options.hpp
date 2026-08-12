#pragma once

#include <chrono>
#include <optional>
#include <string>

#include <jsoncons/json.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Options for sending a request.
 */
struct RequestOptions
{
  std::chrono::milliseconds timeout {0};
  bool cancelOnTimeout = true;

  /**
   * @brief Authorization context of the request, if any.
   *
   * Used to scope client-side caching of cacheable results: private results
   * are never shared across authorization contexts, while public results may
   * be. Leave unset when the transport does not carry an authorization
   * identity or when results are known to be shared.
   */
  std::optional<std::string> authContext;

  /**
   * @brief Per-request log level emitted in _meta (stateless protocol mode
   * only, revision 2026-07-28 and later).
   *
   * When set it overrides ClientInitializeConfiguration::logLevel. Servers
   * MUST NOT emit notifications/message for requests without a level.
   */
  std::optional<std::string> logLevel;

  /**
   * @brief Schema for mirroring annotated primitive params into
   * `Mcp-Param-{name}` HTTP headers in stateless mode.
   *
   * Client convenience methods populate this automatically from their
   * negotiated definitions. Generic sendRequest() callers may provide the
   * exact request parameter schema when they need `x-mcp-header` support.
   */
  std::optional<jsoncons::json> inputSchema;
};

}  // namespace mcp::lifecycle::session

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>

namespace mcp::client
{

/**
 * @brief Typed result of the modern server/discover request.
 *
 * Carries the server's supported protocol versions, capabilities, identity,
 * and optional instructions. ``metadata`` holds the raw result _meta object
 * (including io.modelcontextprotocol/serverInfo) and ``resultType`` is the
 * parsed modern result type (absent resultType on legacy servers parses as
 * "complete").
 */
struct DiscoverResult
{
  std::vector<std::string> supportedVersions;
  lifecycle::session::ServerCapabilities capabilities;
  std::optional<lifecycle::session::Implementation> serverInfo;
  std::optional<std::string> instructions;
  std::string resultType {"complete"};
  jsoncons::json metadata = jsoncons::json::object();
};

/**
 * @brief Selects the highest protocol version both parties support.
 *
 * Comparison is chronological-by-date-string, matching the SDK convention of
 * lexicographic ordering over ISO date revision identifiers. Returns
 * std::nullopt when no mutually supported version exists.
 */
auto selectMutualProtocolVersion(const std::vector<std::string> &serverSupported, const std::vector<std::string> &clientSupported) -> std::optional<std::string>;

}  // namespace mcp::client

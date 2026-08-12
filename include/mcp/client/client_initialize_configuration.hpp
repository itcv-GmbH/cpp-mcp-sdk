#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include <mcp/lifecycle/session.hpp>

namespace mcp::client
{

inline constexpr std::size_t kDefaultMaxPaginationPages = 1024U;

struct ClientInitializeConfiguration
{
  std::optional<std::string> protocolVersion;
  std::optional<lifecycle::session::ClientCapabilities> capabilities;
  std::optional<lifecycle::session::Implementation> clientInfo;
  // Per-request log level emitted in _meta for stateless (2026-07-28+) mode.
  // A per-request RequestOptions::logLevel overrides this value.
  std::optional<std::string> logLevel;
};

}  // namespace mcp::client

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <mcp/sdk/version.hpp>
#include <mcp/security/origin_policy.hpp>
#include <mcp/transport/http/request_kind.hpp>
#include <mcp/transport/http/session_resolution.hpp>

namespace mcp::transport::http
{

using SessionResolver = std::function<SessionResolution(std::string_view sessionId)>;

struct RequestValidationOptions
{
  RequestKind requestKind = RequestKind::kOther;
  bool sessionRequired = false;
  // All five revisions this SDK speaks, newest first (2026-07-28 stateless
  // core plus the four legacy handshake revisions).
  std::vector<std::string> supportedProtocolVersions = {
    std::string(sdk::kSupportedProtocolVersions[0]),
    std::string(sdk::kSupportedProtocolVersions[1]),
    std::string(sdk::kSupportedProtocolVersions[2]),
    std::string(sdk::kSupportedProtocolVersions[3]),
    std::string(sdk::kSupportedProtocolVersions[4]),
  };
  std::optional<std::string> inferredProtocolVersion;
  security::OriginPolicy originPolicy;
  SessionResolver sessionResolver;
};

}  // namespace mcp::transport::http
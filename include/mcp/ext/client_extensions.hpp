#pragma once

#include <optional>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/jsonrpc/request_context.hpp>

namespace mcp::ext
{

/**
 * @brief F1-01: the settings object the calling client declared for
 * @p extensionId, or std::nullopt when it did not declare the extension.
 *
 * Works in every server handler (tools, resources, prompts, custom request
 * and notification handlers) for both modes: modern (2026-07-28+) requests
 * answer from the current request's `_meta` only, legacy sessions from the
 * capabilities negotiated at `initialize`. Declarations were validated on
 * receipt (see `jsonrpc::RequestContext::clientExtensions`).
 */
[[nodiscard]] inline auto clientExtensionSettings(const jsonrpc::RequestContext &context, std::string_view extensionId) -> std::optional<jsoncons::json>
{
  const auto entry = context.clientExtensions.find(extensionId);
  if (entry == context.clientExtensions.end())
  {
    return std::nullopt;
  }

  return entry->second;
}

/// F1-01: whether the calling client declared @p extensionId.
[[nodiscard]] inline auto clientDeclaresExtension(const jsonrpc::RequestContext &context, std::string_view extensionId) -> bool
{
  return context.clientExtensions.find(extensionId) != context.clientExtensions.end();
}

}  // namespace mcp::ext

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/ext/server_card/remote.hpp>
#include <mcp/ext/server_card/remote_input_values.hpp>
#include <mcp/transport/http/header.hpp>

namespace mcp::ext::server_card
{

/**
 * @brief A remote of a Server Card with its URL template and header inputs
 * resolved; ready to configure a connection.
 *
 * Header values may be secrets: never log them.
 */
struct ResolvedRemote
{
  RemoteType type = RemoteType::kStreamableHttp;

  /// Absolute `http(s)` URL after variable substitution.
  std::string url;

  /// Headers to send, in card order; inputs without a value are omitted.
  std::vector<transport::http::Header> headers;

  /// Advisory only: `server/discover` reports the authoritative list.
  std::optional<std::vector<std::string>> supportedProtocolVersions;
};

/**
 * @brief Resolves @p remote from @p values.
 *
 * A variable takes the supplied value, else its `default`. A header takes its
 * pre-set `value` with `{name}` placeholders replaced from its own variables
 * (then the remote's), else the supplied header value, else its `default`.
 * Throws ServerCardError (kUnresolvedInput) when a required input or a
 * referenced variable has no value, a value is not one of `choices` or does
 * not match `format`, a value contains control characters, or the resulting
 * URL is not an absolute `http(s)` URL without user information.
 */
MCP_SDK_EXPORT auto resolveRemote(const Remote &remote, const RemoteInputValues &values) -> ResolvedRemote;

}  // namespace mcp::ext::server_card

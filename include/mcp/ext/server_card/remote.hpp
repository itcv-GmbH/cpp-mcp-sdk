#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/ext/server_card/input.hpp>
#include <mcp/ext/server_card/key_value_input.hpp>

namespace mcp::ext::server_card
{

/// Transport of a remote endpoint (`Remote.type`).
enum class RemoteType : std::uint8_t
{
  /// "streamable-http"
  kStreamableHttp,
  /// "sse" (legacy HTTP+SSE)
  kSse,
};

/**
 * @brief Connection metadata of one HTTP endpoint of the server (`Remote` in
 * the Server Card schema).
 */
struct Remote
{
  RemoteType type = RemoteType::kStreamableHttp;

  /// URL template: starts with `http://`, `https://` or a `{variable}`;
  /// `{name}` placeholders are replaced from `variables`.
  std::string url;

  /// Headers required or accepted by the endpoint.
  std::optional<std::vector<KeyValueInput>> headers;

  /// Variables referenced by `{name}` placeholders in `url`.
  std::optional<std::map<std::string, Input>> variables;

  /// Protocol versions the endpoint supports.
  std::optional<std::vector<std::string>> supportedProtocolVersions;

  /// Server-level extension information keyed by extension identifier. It
  /// never declares extension support. A client relies on it for a security
  /// decision only through RetrievedServerCard::trustedExtensionsInfo.
  std::optional<std::map<std::string, jsoncons::json>> extensionsInfo;
};

}  // namespace mcp::ext::server_card

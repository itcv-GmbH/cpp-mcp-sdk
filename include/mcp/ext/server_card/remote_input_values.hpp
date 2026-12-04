#pragma once

#include <map>
#include <string>

namespace mcp::ext::server_card
{

/// Values the host supplies (for example after prompting the user) when it
/// resolves a remote of a Server Card.
struct RemoteInputValues
{
  /// Values of `{name}` variables, used for the remote URL and for header
  /// values alike.
  std::map<std::string, std::string> variables;

  /// Values of headers that have no pre-set `value`, by header name
  /// (compared case-insensitively).
  std::map<std::string, std::string> headers;

  /// Permits a plain `http://` origin pointing at a loopback host
  /// (`localhost`, `127.0.0.0/8`, `[::1]`) when a leading template variable
  /// supplies the URL origin (for example `{baseUrl}/mcp`). Off by default,
  /// so a leading variable must use `https://`.
  bool allowLoopbackHttp = false;
};

}  // namespace mcp::ext::server_card

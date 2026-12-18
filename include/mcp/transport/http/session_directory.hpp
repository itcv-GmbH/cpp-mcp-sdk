#pragma once

#include <optional>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/transport/http/session_admission.hpp>

namespace mcp::transport::http
{

/// The interface the Streamable HTTP transport reaches a session registry
/// through (plan section 6.8, "HTTP server and runner (HSV)").
///
/// A StreamableHttpServerRunner attaches its registry with
/// StreamableHttpServer::setSessionDirectory(). Without one, the transport
/// serves session state from its own table and admits every request — the
/// built-in default behaviour (kActive-or-unknown, no eviction).
///
/// The transport calls admit() only outside its own lock, and an
/// implementation must not call back into the transport.
class MCP_SDK_EXPORT SessionDirectory
{
public:
  SessionDirectory() = default;
  virtual ~SessionDirectory() = default;

  SessionDirectory(const SessionDirectory &) = delete;
  SessionDirectory(SessionDirectory &&) = delete;
  auto operator=(const SessionDirectory &) -> SessionDirectory & = delete;
  auto operator=(SessionDirectory &&) -> SessionDirectory & = delete;

  /// Admits one request of session @p sessionId for dispatch. Returns
  /// std::nullopt when the session does not accept the request: it is gone,
  /// closing, or the registry is stopped. The caller holds the returned
  /// admission across the dispatch of the request and drops it when the
  /// request completes.
  [[nodiscard]] virtual auto admit(std::string_view sessionId) -> std::optional<SessionAdmission> = 0;
};

}  // namespace mcp::transport::http
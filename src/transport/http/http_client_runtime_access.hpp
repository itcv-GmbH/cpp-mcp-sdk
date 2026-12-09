#pragma once

#include <chrono>
#include <optional>

#include "mcp/transport/http/http_client_runtime.hpp"

// Private to the SDK sources: what the SDK's own HTTP client transport needs from an
// HttpClientRuntime beyond its public interface.

namespace mcp::transport::http::detail
{

struct HttpClientRuntimeAccess
{
  /// Returns once no call of the application's `dnsResolver` or `addressFilter` is being made
  /// for an exchange of @p runtime, or at @p deadline when that is set and comes first: false
  /// then. An exchange that was cancelled before makes no further call of them, so whoever has
  /// cancelled the exchanges and waited here knows that none of that code runs for them. A
  /// call that the calling thread is itself inside of is not waited for.
  [[nodiscard]] static auto waitForUserCode(const HttpClientRuntime &runtime, const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool;

  /// True when the calling thread is inside such a call.
  [[nodiscard]] static auto isInUserCode(const HttpClientRuntime &runtime) noexcept -> bool;
};

}  // namespace mcp::transport::http::detail

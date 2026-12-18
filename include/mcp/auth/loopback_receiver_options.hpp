#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <mcp/runtime/runtime.hpp>

namespace mcp::auth
{

// NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
inline constexpr std::chrono::milliseconds kDefaultLoopbackAuthorizationTimeout = std::chrono::minutes(5);

struct LoopbackReceiverOptions
{
  std::string callbackPath = "/callback";
  std::chrono::milliseconds authorizationTimeout = kDefaultLoopbackAuthorizationTimeout;
  std::optional<std::string> successHtml;
  /// The runtime the callback server runs on: its connections on `ioExecutor()`, the handling of
  /// a callback on `handlerExecutor()`. Empty means `runtime::Runtime::shared()`, resolved by
  /// `LoopbackRedirectReceiver::start()`.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::auth

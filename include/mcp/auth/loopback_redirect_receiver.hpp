#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/loopback_authorization_code.hpp>
#include <mcp/auth/loopback_receiver_options.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

class MCP_SDK_EXPORT LoopbackRedirectReceiver
{
public:
  explicit LoopbackRedirectReceiver(LoopbackReceiverOptions options = {});
  ~LoopbackRedirectReceiver();

  LoopbackRedirectReceiver(const LoopbackRedirectReceiver &) = delete;
  auto operator=(const LoopbackRedirectReceiver &) -> LoopbackRedirectReceiver & = delete;
  LoopbackRedirectReceiver(LoopbackRedirectReceiver &&other) noexcept;
  auto operator=(LoopbackRedirectReceiver &&other) noexcept -> LoopbackRedirectReceiver &;

  auto start() -> void;
  auto stop() noexcept -> void;

  [[nodiscard]] auto isRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;
  [[nodiscard]] auto callbackPath() const noexcept -> const std::string &;
  [[nodiscard]] auto redirectUri() const -> std::string;

  // Waits for the OAuth authorization callback. When `expectedIssuer` is set, an `iss`
  // query parameter present in the callback (whether success or error response) is
  // validated against it using exact string comparison (RFC 9207 section 2.4) and the
  // callback is rejected on mismatch.
  auto waitForAuthorizationCode(std::string expectedState,
                                std::optional<std::chrono::milliseconds> timeoutOverride = std::nullopt,
                                std::optional<std::string> expectedIssuer = std::nullopt) -> LoopbackAuthorizationCode;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::auth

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

/// Receives the OAuth authorization callback on a loopback HTTP server (RFC 8252 section 7.3).
///
/// start() binds 127.0.0.1 on a free port of LoopbackReceiverOptions::runtime. stop() closes the
/// server, ends a waitForAuthorizationCode() call that is waiting with a LoopbackReceiverError
/// (kNetworkFailure) and returns once no callback of the server it closed is running any more.
/// Of two concurrent stop() calls only one closes the server: the other returns without waiting
/// for that server's callbacks, which keep the receiver's state alive until they end. Destroying
/// a receiver, or assigning another one to it, stops it first.
///
/// A moved-from receiver is a stopped receiver without a server: stop() does nothing,
/// isRunning() is false, localPort() is 0, callbackPath() is empty, redirectUri() and
/// waitForAuthorizationCode() throw the LoopbackReceiverError of a stopped receiver, and start()
/// throws std::logic_error. Assigning a receiver to it makes it usable again.
class MCP_SDK_EXPORT LoopbackRedirectReceiver
{
public:
  explicit LoopbackRedirectReceiver(LoopbackReceiverOptions options = {});
  ~LoopbackRedirectReceiver();

  LoopbackRedirectReceiver(const LoopbackRedirectReceiver &) = delete;
  auto operator=(const LoopbackRedirectReceiver &) -> LoopbackRedirectReceiver & = delete;
  LoopbackRedirectReceiver(LoopbackRedirectReceiver &&other) noexcept;
  auto operator=(LoopbackRedirectReceiver &&other) noexcept -> LoopbackRedirectReceiver &;

  /// Starts the server; does nothing when it is running. Each start begins a new authorization:
  /// the result of an earlier start is gone, and a callback the server of an earlier start
  /// still answers does not reach this one. Throws LoopbackReceiverError (kNetworkFailure) when
  /// the server cannot start or a concurrent stop() ended the start.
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
  //
  // Blocks the calling thread until the callback of the current start is decided, stop() is
  // called (kNetworkFailure) or the timeout passes (kTimeout; `timeoutOverride`, else
  // LoopbackReceiverOptions::authorizationTimeout). A start has one result and one waiter: a
  // call while another call waits, or after the result was returned, throws kInvalidInput; a
  // call that timed out may be repeated. Do not call it on the thread that drives a manual
  // runtime: the callback could not run.
  auto waitForAuthorizationCode(std::string expectedState,
                                std::optional<std::chrono::milliseconds> timeoutOverride = std::nullopt,
                                std::optional<std::string> expectedIssuer = std::nullopt) -> LoopbackAuthorizationCode;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::auth

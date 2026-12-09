#pragma once

#include <exception>
#include <memory>
#include <utility>

#include <mcp/detail/completion.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/session.hpp>

// Session is now defined in <mcp/session.hpp> as an alias for lifecycle::Session

namespace mcp::transport
{

/**
 * @brief Thread Safety and Lifecycle Contract
 *
 * @par Thread-Safety Classification: Thread-compatible
 *
 * The Transport base class defines the interface. Concrete implementations determine
 * their own thread-safety classification.
 *
 * @par Interface Methods:
 * - attach() - Called during setup phase, before start()
 * - start() - Idempotent; called to start transport operations
 * - stop() - Idempotent and noexcept; called during teardown
 * - isRunning() - Query method, noexcept
 * - send() - Called during operation
 * - asyncSend() - Called during operation; what the SDK itself sends with
 *
 * @par Concurrency Rules:
 * 1. attach() must complete before start() is called.
 * 2. start() must complete before send() is called.
 * 3. isRunning() may be called at any time.
 * 4. stop() may be called multiple times safely (idempotent).
 *
 * @par Exception Guarantees:
 * - start() may throw on failure (e.g., cannot spawn subprocess, cannot connect)
 * - stop() must be noexcept; implementations must suppress all exceptions internally
 * - ~Transport() must be noexcept; destructors must not throw
 * - isRunning() is noexcept
 * - send() may throw on I/O errors
 *
 * @par Implementation Note:
 * Concrete implementations may provide stronger thread-safety guarantees.
 * Refer to the specific implementation's documentation for details.
 *
 * @par Thread Entrypoint Requirements:
 * All background threads created by transport implementations must:
 * 1. Have noexcept entrypoints
 * 2. Catch all exceptions and report them via the error reporter
 * 3. Never allow exceptions to escape to std::terminate
 */

class MCP_SDK_EXPORT Transport
{
public:
  Transport() = default;
  virtual ~Transport() = default;
  Transport(const Transport &) = delete;
  Transport(Transport &&) = delete;
  auto operator=(const Transport &) -> Transport & = delete;
  auto operator=(Transport &&) -> Transport & = delete;

  virtual auto attach(std::weak_ptr<Session> session) -> void = 0;
  virtual auto start() -> void = 0;
  virtual auto stop() -> void = 0;
  virtual auto isRunning() const noexcept -> bool = 0;
  virtual auto send(jsonrpc::Message message) -> void = 0;

  /// Sends @p message and reports through @p completion, exactly once, whether that worked. A
  /// transport whose send() waits for an exchange with the peer overrides this to return at
  /// once and to complete later, from any thread. The default calls send() on the calling
  /// thread and completes before it returns, so a transport that only implements send() works
  /// unchanged. An override reports either through @p completion or by throwing, not both. The
  /// SDK calls this on the thread of the caller that sends and on the runtime's handler or
  /// blocking executor. Two messages follow from a response the transport handed over and are
  /// sent on the thread on which it did that: `notifications/initialized` and a late
  /// `tasks/cancel`. The SDK does not call it on an I/O thread of the runtime, unless that is
  /// where the transport itself hands over its messages. (The `notifications/cancelled` of a
  /// listen that was cancelled while its request was being sent goes through send(), on the
  /// thread that completed that send.)
  virtual auto asyncSend(jsonrpc::Message message, ::mcp::detail::Completion<void> completion) -> void
  {
    try
    {
      send(std::move(message));
    }
    catch (const std::exception &error)
    {
      completion.fail(::mcp::detail::Completion<void>::Error::failed(error.what(), std::current_exception()));
      return;
    }
    catch (...)
    {
      completion.fail(::mcp::detail::Completion<void>::Error::failed("unknown exception", std::current_exception()));
      return;
    }
    completion.complete();
  }

  /// Ends every open long-lived response stream, so blocked send() calls on
  /// them return; default no-op.
  virtual auto closeStreams() noexcept -> void {}

  /// Cancels request @p requestId the Streamable HTTP way (2026-07-28
  /// cancellation.md: "Closing the SSE response stream is the cancellation
  /// signal"): closes that request's response stream, also one whose response
  /// has not arrived yet, so a send() reading it returns. Returns true when
  /// this transport cancels requests that way, whether or not the stream was
  /// still open; false (the default) when the caller must send
  /// `notifications/cancelled` instead.
  virtual auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool
  {
    static_cast<void>(requestId);
    return false;
  }
};

}  // namespace mcp::transport

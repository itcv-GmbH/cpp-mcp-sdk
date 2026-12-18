#pragma once

#include <functional>
#include <thread>

#include "mcp/sdk/error_reporter.hpp"

// Private to the SDK sources.

namespace mcp::runtime::detail
{

/// A thread for code that has to wait in a read for which the platform offers no asynchronous
/// form on every system: a pipe to a child process. It is the one kind of thread the SDK
/// starts outside the worker pools of a Runtime.
///
/// The body must not call the application: what it reads it hands to an executor. Then nothing
/// it runs can stop or destroy this object from its own thread.
class ReaderThread final
{
public:
  /// Starts @p body on a new thread. @p interrupt makes a running @p body return; stop() calls
  /// it, on the thread that calls stop(). What @p body throws goes to @p errorReporter.
  /// Throws std::system_error when the thread cannot be started.
  ReaderThread(std::function<void()> body, std::function<void()> interrupt, ErrorReporter errorReporter);

  /// stop().
  ~ReaderThread() noexcept;

  ReaderThread(const ReaderThread &) = delete;
  auto operator=(const ReaderThread &) -> ReaderThread & = delete;
  ReaderThread(ReaderThread &&) = delete;
  auto operator=(ReaderThread &&) -> ReaderThread & = delete;

  /// Calls `interrupt` and waits until `body` has returned. A second call does nothing. For one
  /// thread at a time, and not for the thread `body` runs on.
  auto stop() noexcept -> void;

private:
  std::function<void()> interrupt_;
  std::thread thread_;
};

}  // namespace mcp::runtime::detail

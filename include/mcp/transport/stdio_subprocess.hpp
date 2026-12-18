#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/transport/stdio_subprocess_shutdown_options.hpp>

namespace mcp::transport
{

namespace detail
{
struct StdioSubprocessAccess;
}  // namespace detail

/**
 * @brief STDIO subprocess handle for managing external MCP servers.
 *
 * @section Thread Safety
 *
 * @par StdioSubprocess - Thread-compatible
 * - One thread at a time reads (readLine()) and one thread at a time writes (writeLine());
 *   the two may be different threads and run at the same time.
 * - closeStdin(), waitForExit(), shutdown(), isRunning() and exitCode() are for one thread at
 *   a time, the owner. They may run while another thread is in readLine(). closeStdin() and
 *   shutdown() must not run while another thread is in writeLine().
 * - valid() and capturedStderr() may be called from any thread.
 * - Moving, move-assigning and destroying need the object to themselves.
 *
 * @section Standard error
 *
 * With StdioClientStderrMode::kCapture, capturedStderr() returns the end of what the child
 * wrote to stderr, at most 64 KiB. On POSIX systems the output is taken in by the thread that
 * waits for the child, inside readLine(), waitForExit() and shutdown(): a child that writes
 * more than a pipe holds while nobody is in one of them waits until somebody is.
 *
 * @section Exceptions
 *
 * - Constructor: Does not throw
 * - Destructor: noexcept (guaranteed not to throw); ends the child like shutdown()
 * - Move operations: noexcept; move-assignment ends the child the object held like shutdown()
 * - valid() noexcept
 * - writeLine(): Throws std::runtime_error on write failure or broken pipe. On POSIX systems a
 *   write to a child that no longer reads its stdin raises no SIGPIPE
 * - readLine(): Returns bool success, may throw std::runtime_error on I/O error
 * - closeStdin() noexcept
 * - waitForExit(): Returns bool
 * - shutdown() noexcept: Returns bool success/failure
 * - isRunning(): Returns bool
 * - exitCode() const: Returns std::optional<int>
 * - capturedStderr() const: Returns std::string
 */
class MCP_SDK_EXPORT StdioSubprocess final
{
public:
  StdioSubprocess();
  ~StdioSubprocess();

  StdioSubprocess(const StdioSubprocess &) = delete;
  auto operator=(const StdioSubprocess &) -> StdioSubprocess & = delete;
  StdioSubprocess(StdioSubprocess &&other) noexcept;
  auto operator=(StdioSubprocess &&other) noexcept -> StdioSubprocess &;

  [[nodiscard]] auto valid() const noexcept -> bool;
  auto writeLine(std::string_view line) -> void;
  auto readLine(std::string &line) -> bool;
  auto closeStdin() noexcept -> void;
  [[nodiscard]] auto waitForExit(std::chrono::milliseconds timeout) -> bool;
  [[nodiscard]] auto shutdown(StdioSubprocessShutdownOptions options = {}) noexcept -> bool;
  [[nodiscard]] auto isRunning() -> bool;
  [[nodiscard]] auto exitCode() const -> std::optional<int>;
  [[nodiscard]] auto capturedStderr() const -> std::string;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  explicit StdioSubprocess(std::unique_ptr<Impl> impl);
  friend class StdioTransport;
  friend struct detail::StdioSubprocessAccess;
};

}  // namespace mcp::transport

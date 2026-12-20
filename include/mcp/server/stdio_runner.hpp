#pragma once

#include <atomic>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/server/server_factory.hpp>
#include <mcp/server/stdio_server_runner_options.hpp>

namespace mcp::server
{

/**
 * @brief Serves the servers a ServerFactory builds over stdin and stdout.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * run() blocks the calling thread: it builds a server, reads on that thread until the end of
 * the input or stop(), then stops the server and returns. Notifications and responses of the
 * peer are handled on that thread, in order. Request handlers run on the server's runtime
 * (ServerConfiguration::runtime), side by side unless the server's
 * lifecycle::session::SessionOptions::handlerConcurrency is jsonrpc::HandlerConcurrency::kSerial,
 * and each answer is written when it is ready, so answers may leave in another order than the
 * requests came.
 *
 * stop() may be called from any thread, also from a handler. It cancels the server's tasks,
 * ends its outbound requests and waits for the handlers that run, except the one it is called
 * from; it does not wait for run() to return. On POSIX systems it interrupts the read of run()
 * without arguments at once; run() over streams of the application notices it at the next line
 * or the end of the input. On Windows a read of stdin cannot be interrupted, so run() returns
 * when the next line or the end of the input arrives. A stopped runner does not read again.
 * The destructor stops the runner and waits at most one second for a run() on another thread;
 * dropping the last handle on the thread inside run() returns at once, and run() then ends.
 */
class MCP_SDK_EXPORT StdioServerRunner final
{
public:
  explicit StdioServerRunner(ServerFactory serverFactory);
  StdioServerRunner(ServerFactory serverFactory, StdioServerRunnerOptions options);

  ~StdioServerRunner();

  StdioServerRunner(const StdioServerRunner &) = delete;
  auto operator=(const StdioServerRunner &) -> StdioServerRunner & = delete;
  /// The moved-to runner carries on with the other runner's state. The moved-from runner is
  /// left empty: stop() and its destructor do nothing, run() and options() throw
  /// std::logic_error. Move assignment first shuts down the assigned-to runner as its destructor
  /// would: it is stopped, and a run() of it on another thread is waited for (at most one second).
  StdioServerRunner(StdioServerRunner &&other) noexcept;
  auto operator=(StdioServerRunner &&other) noexcept -> StdioServerRunner &;

  auto run() -> void;
  auto run(std::istream &input, std::ostream &output, std::ostream &errorStream) -> void;
  auto stop() noexcept -> void;
  [[nodiscard]] auto options() const -> const StdioServerRunnerOptions &;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace mcp::server

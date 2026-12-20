#pragma once

#include <cstdint>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/server/combined_server_runner_options.hpp>
#include <mcp/server/server_factory.hpp>

namespace mcp::server
{

class StdioServerRunner;
class StreamableHttpServerRunner;

/**
 * @brief Serves the servers of one ServerFactory over stdio, Streamable HTTP or both.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * start() starts the enabled halves: the HTTP half in the background, then the stdio half in
 * the foreground, and returns when the stdio half ends (at once when only HTTP is enabled).
 * runStdio() runs the stdio half alone. When the stdio half ends, the HTTP half is stopped.
 * stop() may be called from any thread: it stops the stdio half as StdioServerRunner::stop()
 * does and then the HTTP half; it does not wait for start() or runStdio() to return. The
 * destructor stops both halves and waits at most one and a half seconds for a start() that
 * runs on another thread; the destructors of the halves then wait as theirs describe.
 */
class MCP_SDK_EXPORT CombinedServerRunner final
{
public:
  /// Builds both halves over ONE @p serverFactory: the two halves never build servers
  /// concurrently (the factory invocation is serialized under a lock of the runner). A user
  /// factory must not call back into the CombinedServerRunner API - the serialization lock is
  /// not recursive. A blocking factory delays the other half's start for its duration -
  /// inherent to serializing the two halves' builds.
  CombinedServerRunner(ServerFactory serverFactory, CombinedServerRunnerOptions options);

  ~CombinedServerRunner();

  CombinedServerRunner(const CombinedServerRunner &) = delete;
  auto operator=(const CombinedServerRunner &) -> CombinedServerRunner & = delete;
  CombinedServerRunner(CombinedServerRunner &&other) noexcept;
  auto operator=(CombinedServerRunner &&other) noexcept -> CombinedServerRunner &;

  auto start() -> void;
  auto stop() -> void;
  auto runStdio() -> void;
  auto startHttp() -> void;
  auto stopHttp() -> void;
  [[nodiscard]] auto isHttpRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;
  [[nodiscard]] auto options() const -> const CombinedServerRunnerOptions &;
  [[nodiscard]] auto stdioRunner() -> StdioServerRunner *;
  [[nodiscard]] auto httpRunner() -> StreamableHttpServerRunner *;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::server

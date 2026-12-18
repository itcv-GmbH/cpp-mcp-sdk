#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/server/server_factory.hpp>
#include <mcp/server/streamable_http_server_runner_options.hpp>

namespace mcp::server
{

class MCP_SDK_EXPORT StreamableHttpServerRunner final
{
public:
  explicit StreamableHttpServerRunner(ServerFactory serverFactory);
  StreamableHttpServerRunner(ServerFactory serverFactory, StreamableHttpServerRunnerOptions options);

  ~StreamableHttpServerRunner();

  StreamableHttpServerRunner(const StreamableHttpServerRunner &) = delete;
  auto operator=(const StreamableHttpServerRunner &) -> StreamableHttpServerRunner & = delete;
  /// The moved-to runner carries on with the other runner's state, running
  /// or not. The moved-from runner is left empty: isRunning() is false,
  /// localPort(), streamCount() and pendingSessionCount() return 0, stop()
  /// and its destructor do nothing, start() and options() throw
  /// std::logic_error. Move assignment first shuts down the assigned-to
  /// runner as its destructor would.
  StreamableHttpServerRunner(StreamableHttpServerRunner &&other) noexcept;
  auto operator=(StreamableHttpServerRunner &&other) noexcept -> StreamableHttpServerRunner &;

  /// Builds one server from the factory and runs its start validators
  /// (Server::validateStart) before accepting connections: a refusal is
  /// reported to `transportOptions.http.errorReporter` and rethrown, and the
  /// runner stays stopped. The validated server serves the first session or
  /// the stateless requests.
  auto start() -> void;
  auto stop() noexcept -> void;
  [[nodiscard]] auto isRunning() const noexcept -> bool;
  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t;
  [[nodiscard]] auto options() const -> const StreamableHttpServerRunnerOptions &;

  /// Number of stream records the runner's transport holds
  /// (transport::http::StreamableHttpServer::streamCount()).
  [[nodiscard]] auto streamCount() const -> std::size_t;

  /// Number of sessions for which the runner's transport has queued server
  /// messages without a stream (transport::http::StreamableHttpServer::pendingSessionCount()).
  [[nodiscard]] auto pendingSessionCount() const -> std::size_t;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::server

#pragma once

#include "mcp/transport/http/http_server_runtime.hpp"

// Private to the SDK sources: what the owner of an HttpServerRuntime needs to know about it
// beyond its public interface.

namespace mcp::transport::http
{

struct HttpServerRuntimeAccess
{
  /// True when the calling thread holds a frame of @p runtime's handler scope: it runs a request
  /// handler or a deferred continuation of the current run, or the report of what one of them
  /// threw. Takes the runtime's lifecycle lock, under which no user code runs.
  [[nodiscard]] static auto holdsHandlerFrame(const HttpServerRuntime &runtime) noexcept -> bool;

  /// True when the calling thread runs a handler of the I/O executor of the runtime @p runtime's
  /// last start() resolved: an accept, a read, a write, a deferred request's timeout, or a
  /// continuation run on a connection's strand. False before the first start(). Takes the
  /// runtime's lifecycle lock, under which no user code runs.
  [[nodiscard]] static auto runsOnIoThread(const HttpServerRuntime &runtime) noexcept -> bool;

  /// True when the runtime @p runtime's last start() resolved is shut down and the calling
  /// thread is one of that runtime's own threads (runtime::RuntimeIoAccess::runningInOwnThread()).
  /// A stop() under way on such a runtime waits until its threads are joined: a call on one of
  /// them that waits for that stop() never returns. False before the first start(). Takes the
  /// runtime's lifecycle lock, under which no user code runs.
  [[nodiscard]] static auto runsOnThreadOfShutDownRuntime(const HttpServerRuntime &runtime) noexcept -> bool;
};

}  // namespace mcp::transport::http

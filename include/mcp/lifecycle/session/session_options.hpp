#pragma once

#include <memory>
#include <string>
#include <vector>

#include <mcp/jsonrpc/handler_concurrency.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/version.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Configuration options for a Session.
 */
struct SessionOptions
{
  // Legacy handshake path advertises the legacy revisions only; the modern
  // 2026-07-28 revision is negotiated per request once dispatch lands.
  std::vector<std::string> supportedProtocolVersions = {
    std::string(sdk::kProtocolVersion20251125),
    std::string(sdk::kProtocolVersion20250618),
    std::string(sdk::kProtocolVersion20250326),
    std::string(sdk::kProtocolVersion20241105),
  };
  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;
  /// The runtime a client::Client or server::Server built with these options runs on: its
  /// handlers, callbacks, task work and timers. When empty, `runtime::Runtime::shared()` is
  /// used.
  std::shared_ptr<runtime::Runtime> runtime;
  /// How the handlers of the requests the peer sends to a client::Client run (the handlers it
  /// registers, its built-in ones, and the work of a task-augmented request): at the same
  /// time, or with jsonrpc::HandlerConcurrency::kSerial one at a time, in the order the
  /// requests arrived, in one queue with the notification handlers and response callbacks. A
  /// serial handler that blocks holds back everything behind it, also the callback of a
  /// request it sent with sendRequestAsync(); the future of sendRequest() is not held back.
  /// Client::handleRequest() runs its handler on the calling thread in either case; on
  /// runtime::Runtime::manual() the handler runs when the runtime is polled, with kSerial in
  /// that queue. For a server::Server (ServerConfiguration::sessionOptions, or
  /// Server::create(SessionOptions)) it governs the request handlers its runners dispatch, on
  /// every transport, the same way; Server::handleRequest() runs its handler on the calling
  /// thread in either case.
  jsonrpc::HandlerConcurrency handlerConcurrency = jsonrpc::HandlerConcurrency::kConcurrent;
};

}  // namespace mcp::lifecycle::session

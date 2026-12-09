#pragma once

#include <functional>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>
#include <mcp/transport/transport.hpp>

namespace mcp::transport
{

/**
 * @brief Creates a Streamable HTTP client transport.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * The transport owns no thread. Its work runs on `runtime::Runtime::shared()`:
 * - send() waits for the exchange on the calling thread. @p requestExecutor, the access token
 *   provider and `waitBeforeReconnect` are called on that thread, and so is
 *   @p inboundMessageHandler for the messages the exchange delivered.
 * - asyncSend() returns once the request is built and completes later. The executor and the
 *   two hooks are then called on the runtime's blocking executor.
 * - The GET listen stream is opened once `notifications/initialized` has been sent, and read
 *   the same way. After a failure it is tried again `limits.maxRetryAttempts` times in a row,
 *   `defaultRetryMilliseconds` apart, or as far apart as `reconnectDelay` says; each failure is
 *   reported through the ErrorReporter of the options. A server that answers 405 is not asked
 *   again.
 * - For asyncSend() and the listen stream @p inboundMessageHandler is called on the runtime's
 *   handler executor, one message at a time, in the order of arrival.
 * - On 2026-07-28 a `notifications/cancelled` for a `subscriptions/listen` request that is in
 *   flight ends the response stream of that request instead of being posted
 *   (http::StreamableHttpClient::send()).
 *
 * Client::connectHttp() writes the protocol revision the client uses into the header state of
 * its transport. A Client that gets this transport through attachTransport() does not: for a
 * 2026-07-28 server, set the revision in `options.headerState` before.
 *
 * @section Exceptions
 *
 * - attach(): Does not throw
 * - start(): Idempotent; does not throw
 * - stop(): Idempotent and noexcept. It ends what is in flight, a call that waits for the turn
 *   of @p requestExecutor included, returns only when no call of @p inboundMessageHandler, of
 *   a hook of the options or of their ErrorReporter is in progress or will start, and gives
 *   the server `sessionTerminationTimeout` to answer the DELETE that ends the session; a
 *   @p requestExecutor call or a token provider call for that DELETE which has not returned
 *   by then is left behind. Made from inside one of those calls, stop() does not wait for that
 *   call, and a stop() made after it has returned does not wait for it either. When the
 *   transport has been stopped already (by a stop() that is still waiting, or by a stop of
 *   client::Client that gave up at its timeout), a stop() made from inside one of those
 *   calls returns at once and sends no DELETE; the next stop() or destructor call made from
 *   outside them sends it. A session that a new `initialize` replaced before that is not
 *   ended.
 * - isRunning() noexcept: Safe to call from any thread
 * - send() and asyncSend(): throw std::runtime_error if the transport is not running; send()
 *   also throws what the exchange failed with. A response that arrives once stop() has begun
 *   is not handed to @p inboundMessageHandler; send() then returns without an error. A send()
 *   made from inside the @p requestExecutor call it would have to wait for
 *   (`serializeExecutorCalls`) throws instead of waiting.
 *
 * @param options Configuration options for the HTTP client
 * @param requestExecutor Function to execute HTTP requests
 * @param inboundMessageHandler Callback for received messages
 * @return std::shared_ptr<Transport> A Transport implementation
 */
MCP_SDK_EXPORT auto makeStreamableHttpClientTransport(http::StreamableHttpClientOptions options,
                                                      http::StreamableHttpClient::RequestExecutor requestExecutor,
                                                      std::function<void(const jsonrpc::Message &)> inboundMessageHandler) -> std::shared_ptr<Transport>;

}  // namespace mcp::transport

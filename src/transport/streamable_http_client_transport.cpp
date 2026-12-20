#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/transport/streamable_http_client_transport.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/system/error_code.hpp>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/session.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/request_cancellation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/http/streamable_http_listen_result.hpp"
#include "mcp/transport/http/streamable_http_send_result.hpp"
#include "transport/http/streamable_http_client_access.hpp"
#include "transport/http_client_transport.hpp"

namespace mcp::transport
{

static constexpr std::string_view kInitializedNotificationMethod = "notifications/initialized";
static constexpr std::string_view kErrorComponent = "StreamableHttpClientTransport";
static constexpr std::string_view kStoppedError = "HTTP transport stopped before request completed.";

static auto isInitializedNotification(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Notification>(message) && std::get<jsonrpc::Notification>(message).method == kInitializedNotificationMethod;
}

using ClientAccess = http::detail::StreamableHttpClientAccess;
using InboundHandler = std::function<void(const jsonrpc::Message &)>;
using SendCompletion = ::mcp::detail::Completion<http::StreamableHttpSendResult>;
using ListenCompletion = ::mcp::detail::Completion<http::StreamableHttpListenResult>;
using Running = std::shared_ptr<std::atomic<bool>>;
using HandlerStrand = boost::asio::strand<boost::asio::any_io_executor>;

static auto toMessage(const jsonrpc::Response &response) -> jsonrpc::Message
{
  return std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, response);
}

/// While the transport does not run, only the DELETE that ends its session reaches the executor.
static auto guardExecutor(http::StreamableHttpClient::RequestExecutor executor, Running running) -> http::StreamableHttpClient::RequestExecutor
{
  return [executor = std::move(executor), running = std::move(running)](const http::ServerRequest &request) -> http::ServerResponse
  {
    if (request.method != http::ServerRequestMethod::kDelete && !running->load(std::memory_order_acquire))
    {
      throw std::runtime_error(std::string(kStoppedError));
    }

    return executor(request);
  };
}

using ExchangeCompletion = ::mcp::detail::Completion<http::ServerResponse>;

namespace
{

/// A completion that the executor of the exchanges has not called yet. An exchange that the
/// shutdown of its runtime leaves in the stopped I/O context is destroyed only with that runtime,
/// and with it what the exchange holds. The completion refers to the operation of the client, and
/// through it to the client and the runtime: held by the exchange, it would keep the runtime, and
/// so itself, alive for good. The exchange holds a forwarder of this instead, and the transport
/// drops the completion when no thread will run the exchange any more (see guardExecutor()).
struct PendingExchange
{
  /// Set by whoever takes the completion: the forwarder, or the drop.
  std::atomic<bool> taken {false};
  ExchangeCompletion completion;
  ::mcp::detail::CancelRegistration onDrop;

  /// The completion for whoever comes first; an empty one for the other.
  auto take() noexcept -> ExchangeCompletion
  {
    if (taken.exchange(true, std::memory_order_acq_rel))
    {
      return ExchangeCompletion {};
    }
    return std::move(completion);
  }
};

}  // namespace

/// Hands each exchange a forwarder of its completion (see PendingExchange). Once @p dropped is
/// cancelled, the completions still pending are dropped on the cancelling thread: their
/// operations end, and let go of what they hold.
static auto guardExecutor(ClientAccess::AsyncRequestExecutor executor, Running running, ::mcp::detail::CancelToken dropped) -> ClientAccess::AsyncRequestExecutor
{
  return [executor = std::move(executor), running = std::move(running), dropped = std::move(dropped)](http::ServerRequest request, ExchangeCompletion completion) -> void
  {
    if (request.method != http::ServerRequestMethod::kDelete && !running->load(std::memory_order_acquire))
    {
      completion.fail(ExchangeCompletion::Error::failed(std::string(kStoppedError), std::make_exception_ptr(std::runtime_error(std::string(kStoppedError)))));
      return;
    }

    const auto pending = std::make_shared<PendingExchange>();
    pending->completion = std::move(completion);
    pending->onDrop = dropped.subscribeInline(
      [weakPending = std::weak_ptr<PendingExchange>(pending)]() -> void
      {
        if (const std::shared_ptr<PendingExchange> held = weakPending.lock())
        {
          static_cast<void>(held->take());
        }
      });
    executor(std::move(request),
             ExchangeCompletion(boost::asio::any_io_executor {},
                                [pending](ExchangeCompletion::Result result) -> void
                                {
                                  pending->onDrop.release();
                                  if (ExchangeCompletion kept = pending->take(); kept)
                                  {
                                    kept(std::move(result));
                                  }
                                }));
  };
}

namespace
{

class StreamableHttpClientTransport final : public detail::HttpClientTransport
{
public:
  /// The transport refers to itself weakly from the work it starts, so it is made here.
  static auto create(detail::HttpClientTransportConfig config) -> std::shared_ptr<StreamableHttpClientTransport>
  {
    auto transport = std::make_shared<StreamableHttpClientTransport>(std::move(config));
    transport->weakSelf_ = transport;
    return transport;
  }

  explicit StreamableHttpClientTransport(detail::HttpClientTransportConfig config)
    : errorReporter_(config.options.errorReporter)
    , enableGetListen_(config.options.enableGetListen)
    , listenRetryDelay_(listenRetryDelayOf(config.options))
    , longestListenRetryDelay_(longestListenRetryDelayOf(config.options))
    , reconnectDelay_(config.options.reconnectDelay)
    , listenRetryAttempts_(config.options.limits.maxRetryAttempts)
    , sessionTerminationTimeout_(config.options.sessionTerminationTimeout)
    , waitForExecutorCalls_(config.waitForExecutorCalls)
    , isInExecutorCall_(config.isInExecutorCall)
    , runtime_(config.runtime != nullptr ? config.runtime : runtime::Runtime::shared())
    , inboundMessageHandler_(config.inboundMessageHandler)
    , handlerStrand_(config.inboundMessageHandlerMayBlock ? std::optional<HandlerStrand>(boost::asio::make_strand(runtime_->handlerExecutor())) : std::nullopt)
    , client_(makeClient(std::move(config), runtime_, running_, dropExchanges_.token()))
  {
  }

  StreamableHttpClientTransport(const StreamableHttpClientTransport &) = delete;
  auto operator=(const StreamableHttpClientTransport &) -> StreamableHttpClientTransport & = delete;
  StreamableHttpClientTransport(StreamableHttpClientTransport &&) = delete;
  auto operator=(StreamableHttpClientTransport &&) -> StreamableHttpClientTransport & = delete;

  /// The exchanges still in flight hold forwarders only: what their completions hold goes with
  /// the transport, also when no thread runs those exchanges any more (see PendingExchange).
  ~StreamableHttpClientTransport() noexcept override
  {
    stop();
    dropExchanges_.cancel();
  }

  auto attach(std::weak_ptr<Session> session) -> void override { static_cast<void>(session); }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (run_ != nullptr)
    {
      return;  // idempotent: already running
    }

    run_ = std::make_shared<Run>();
    // Calls of an earlier run that a stop gave up waiting for are waited for with this run.
    run_->before = std::move(unfinished_);
    unfinished_ = nullptr;
    sessionEndOwed_ = false;
    lastRun_ = run_;
    running_->store(true, std::memory_order_release);
  }

  auto stop() noexcept -> void override { static_cast<void>(stopUntil(std::nullopt)); }

  [[nodiscard]] auto stopUntil(const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool override
  {
    // The run this call ends, and the run whose calls into the application it waits for:
    // the same one, or one that an earlier call has not seen end (it is still waiting for
    // them, or gave up at its deadline).
    std::shared_ptr<Run> run;
    std::shared_ptr<Run> ending;
    std::shared_ptr<boost::asio::steady_timer> pause;
    try
    {
      const std::scoped_lock lock(mutex_);
      run = std::move(run_);
      run_ = nullptr;
      running_->store(false, std::memory_order_release);
      if (run != nullptr)
      {
        // Before closeLiveStreams() below: an operation of this run that registers after that
        // call is ended by this.
        run->over.store(true, std::memory_order_release);
        pause = run->pause.lock();
        unfinished_ = run;
        sessionEndOwed_ = true;
      }
      ending = unfinished_;
    }
    catch (...)
    {
      // The lock could not be taken: the streams are still ended below.
    }

    // The listen loop of this run pauses for nothing any more.
    if (pause != nullptr)
    {
      try
      {
        pause->cancel();
      }
      catch (...)  // NOLINT(bugprone-empty-catch)
      {
        // The pause then ends by itself; the run is over by then.
      }
    }

    // Ends every operation in flight, before or after its response headers, and forgets the
    // request ids that were cancelled early; also when the transport did not run.
    client_.closeLiveStreams();
    // No thread runs an exchange of a runtime that has shut down: the operations of those still
    // in flight end here, and let go of what they hold (see PendingExchange).
    if (runtime_->isShutdown())
    {
      dropExchanges_.cancel();
    }
    if (ending == nullptr)
    {
      return true;
    }

    // A call that did not end the run and is made from inside a call of the transport leaves
    // the waiting to the stop that did, or to the next one from outside. Two calls of
    // different kinds (a hook and the inbound handler, say) that each waited here for the
    // other kind would wait for each other.
    if (run == nullptr && isInsideCallOf(*ending))
    {
      return true;
    }

    // From here on no message of the run reaches the inbound handler from a runtime thread;
    // a call that is in progress returns first. The same goes for the application's hooks:
    // every operation is cancelled, and a hook that is being called for one returns first.
    bool ended = true;
    for (Run *waited = ending.get(); waited != nullptr; waited = waited->before.get())
    {
      waited->deliveries.close();
      ended = ended && waited->deliveries.joinUntil(deadline);
    }
    ended = ended && ClientAccess::waitForHookCalls(client_, deadline);
    // The same for what the executor of the exchanges calls itself: the operations are
    // cancelled, so their exchanges are, and a call that is in progress for one returns first.
    ended = ended && waitForExecutorCalls(deadline);
    if (!ended)
    {
      return false;  // unfinished_ leaves the calls to the next stop
    }

    bool endsSession = false;
    try
    {
      const std::scoped_lock lock(mutex_);
      if (unfinished_ == ending)
      {
        unfinished_ = nullptr;
      }
      // The DELETE is sent once, by the stop that sees the calls end: this one, or the one
      // after a stop that gave up waiting.
      endsSession = std::exchange(sessionEndOwed_, false);
    }
    catch (...)  // NOLINT(bugprone-empty-catch)
    {
      // The next stop then finds the calls ended, and ends the session.
    }

    if (endsSession)
    {
      terminateSession(deadline);
    }
    return true;
  }

  auto isRunning() const noexcept -> bool override { return running_->load(std::memory_order_acquire); }

  [[nodiscard]] auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool override { return client_.closeRequestStream(requestId); }

  [[nodiscard]] auto isCallingThreadInside() const noexcept -> bool override
  {
    if (ClientAccess::isInHookCall(client_) || isInExecutorCall())
    {
      return true;
    }
    std::shared_ptr<Run> run;
    try
    {
      const std::scoped_lock lock(mutex_);
      run = lastRun_.lock();
    }
    catch (...)
    {
      return false;
    }
    return run != nullptr && run->deliveries.isCurrentThreadActive();
  }

  /// Waits for the exchange on the calling thread, which is also the thread the inbound handler
  /// and the application's hooks are called on.
  auto send(jsonrpc::Message message) -> void override
  {
    const std::shared_ptr<Run> run = currentRun();
    const bool startsListening = startsListenLoop(*run, message);

    // Every call of the inbound handler is inside a frame of the run, like the calls made from
    // the runtime's threads: stop() waits for a call that is in progress, and none starts
    // after it. What the handler throws leaves through send().
    const InboundHandler &handler = inboundMessageHandler_;
    const auto handOver = [&run, &handler](const jsonrpc::Message &inboundMessage) -> void
    {
      if (const auto delivery = run->deliveries.tryEnter(); delivery.has_value())
      {
        handler(inboundMessage);
      }
    };

    ClientAccess::LiveSink live;
    if (handler != nullptr)
    {
      // What the exchange reads live reaches the handler as it arrives, on this thread.
      live = [&handOver](const jsonrpc::Message &liveMessage) -> void { handOver(liveMessage); };
    }

    const http::StreamableHttpSendResult sendResult = ClientAccess::send(client_, message, std::move(live), originOf(run));
    if (handler == nullptr)
    {
      return;
    }

    for (const jsonrpc::Message &inboundMessage : sendResult.messages)
    {
      handOver(inboundMessage);
    }

    if (sendResult.response.has_value())
    {
      handOver(toMessage(*sendResult.response));
    }

    if (startsListening)
    {
      startListenLoop(run);
    }
  }

  auto asyncSend(jsonrpc::Message message, ::mcp::detail::Completion<void> completion) -> void override { asyncSend(std::move(message), nullptr, std::move(completion)); }

  auto asyncSend(jsonrpc::Message message, std::shared_ptr<auth::AccessTokenProvider> tokenProvider, ::mcp::detail::Completion<void> completion) -> void override
  {
    const std::shared_ptr<Run> run = currentRun();
    const bool startsListening = startsListenLoop(*run, message);
    const auto sent = std::make_shared<::mcp::detail::Completion<void>>(std::move(completion));

    ClientAccess::asyncSend(
      client_,
      std::move(message),
      std::move(tokenProvider),
      [weakSelf = weakSelf_, run](const jsonrpc::Message &liveMessage) -> void
      {
        if (const auto self = weakSelf.lock())
        {
          self->deliver(run, liveMessage);
        }
      },
      originOf(run),
      SendCompletion(boost::asio::any_io_executor {},
                     [weakSelf = weakSelf_, run, sent, startsListening](const SendCompletion::Result &result) -> void
                     {
                       if (const auto *error = std::get_if<SendCompletion::Error>(&result); error != nullptr)
                       {
                         sent->fail(::mcp::detail::Completion<void>::Error::failed(error->message, error->exception));
                         return;
                       }

                       // The server's messages, its response included, are handed over before the send counts as done.
                       if (const auto self = weakSelf.lock())
                       {
                         self->onSent(run, std::get<http::StreamableHttpSendResult>(result), startsListening);
                       }
                       sent->complete();
                     }));
  }

private:
  /// One start() to stop() of the transport.
  struct Run
  {
    /// Entered by whatever hands a message of the server to the inbound handler from a thread
    /// of the runtime. stop() closes it and waits for what is inside.
    ::mcp::detail::AsyncScope deliveries;
    /// True once a stop() has ended this run (ClientAccess::Origin of its operations).
    std::atomic<bool> over {false};
    /// True while the GET listen loop of this run is active.
    std::atomic<bool> listening {false};
    /// False until the loop of this run has opened a stream: a run never polls the stream of
    /// the run before it. Only the loop touches this and the next.
    bool listenOpened = false;
    /// Failures of the loop in a row.
    std::uint32_t listenFailures = 0;
    /// The pause the loop is in after a failure. Guarded by the transport's mutex_; stop()
    /// cancels it.
    std::weak_ptr<boost::asio::steady_timer> pause;
    /// A run before this one whose calls into the application a stop gave up waiting for.
    /// Set before the run is used and not changed afterwards.
    std::shared_ptr<Run> before;
  };

  [[nodiscard]] static auto originOf(const std::shared_ptr<Run> &run) -> ClientAccess::Origin { return {run, &run->over}; }

  /// True when the calling thread is inside a hook call, inside a call that the executor of
  /// the exchanges made into the application, or inside a call that @p run or a run before it
  /// made (the inbound handler, reconnectDelay, the error reporter).
  [[nodiscard]] auto isInsideCallOf(const Run &run) const noexcept -> bool
  {
    if (ClientAccess::isInHookCall(client_) || isInExecutorCall())
    {
      return true;
    }
    for (const Run *made = &run; made != nullptr; made = made->before.get())
    {
      if (made->deliveries.isCurrentThreadActive())
      {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] auto waitForExecutorCalls(const std::optional<std::chrono::steady_clock::time_point> &deadline) const noexcept -> bool
  {
    try
    {
      return !waitForExecutorCalls_ || waitForExecutorCalls_(deadline);
    }
    catch (...)
    {
      return true;
    }
  }

  [[nodiscard]] auto isInExecutorCall() const noexcept -> bool
  {
    try
    {
      return isInExecutorCall_ && isInExecutorCall_();
    }
    catch (...)
    {
      return false;
    }
  }

  /// What the catch block this is called in caught, as text.
  static auto caughtMessage() noexcept -> std::string
  {
    try
    {
      throw;
    }
    catch (const std::exception &error)
    {
      return error.what();
    }
    catch (...)
    {
      return "Unknown exception";
    }
  }

  /// Hands @p message to the application's error reporter on the handler executor: this
  /// transport's own code runs on I/O threads, where no code of the application runs. A report
  /// whose turn comes after stop() is dropped.
  static auto reportLater(const std::shared_ptr<runtime::Runtime> &runtime, const std::shared_ptr<Run> &run, const ErrorReporter &reporter, std::string message) noexcept -> void
  {
    if (!reporter)
    {
      return;
    }
    try
    {
      boost::asio::post(runtime->handlerExecutor(),
                        [run, reporter, message = std::move(message)]() -> void
                        {
                          if (const auto delivery = run->deliveries.tryEnter(); delivery.has_value())
                          {
                            reportError(reporter, kErrorComponent, message);
                          }
                        });
    }
    catch (...)  // NOLINT(bugprone-empty-catch)
    {
      // Not posted: there is nobody left to tell.
    }
  }

  static auto listenRetryDelayOf(const http::StreamableHttpClientOptions &options) -> std::chrono::milliseconds
  {
    std::uint32_t delay = options.defaultRetryMilliseconds == 0 ? http::detail::kDefaultRetryMilliseconds : options.defaultRetryMilliseconds;
    if (options.limits.maxRetryDelayMilliseconds > 0)
    {
      delay = std::min(delay, options.limits.maxRetryDelayMilliseconds);
    }
    return std::chrono::milliseconds(delay);
  }

  /// The longest pause `reconnectDelay` can choose: `limits.maxRetryDelayMilliseconds`, and
  /// without that limit what the `retry` field of a server could name.
  static auto longestListenRetryDelayOf(const http::StreamableHttpClientOptions &options) -> std::chrono::milliseconds
  {
    const std::uint32_t limit = options.limits.maxRetryDelayMilliseconds;
    return std::chrono::milliseconds(limit > 0 ? limit : std::numeric_limits<std::uint32_t>::max());
  }

  static auto makeClient(detail::HttpClientTransportConfig config,
                         const std::shared_ptr<runtime::Runtime> &runtime,
                         const Running &running,
                         const ::mcp::detail::CancelToken &dropExchanges) -> http::StreamableHttpClient
  {
    // The transport hands live messages over itself (send(), asyncSend()), inside a frame of its run.
    config.options.liveMessageHandler = nullptr;
    if (config.asyncRequestExecutor)
    {
      http::StreamableHttpClient::RequestExecutor onWaitingThread;
      if (config.requestExecutor)
      {
        onWaitingThread = guardExecutor(std::move(config.requestExecutor), running);
      }
      return ClientAccess::make(std::move(config.options), guardExecutor(std::move(config.asyncRequestExecutor), running, dropExchanges), std::move(onWaitingThread), runtime);
    }

    if (!config.requestExecutor)
    {
      throw std::invalid_argument("StreamableHttpClient requires a request executor.");
    }
    return ClientAccess::make(std::move(config.options), guardExecutor(std::move(config.requestExecutor), running), runtime);
  }

  /// Whether @p run is the run in progress: false once stop() has taken it over.
  [[nodiscard]] auto isCurrentRun(const std::shared_ptr<Run> &run) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return run_ == run;
  }

  auto currentRun() const -> std::shared_ptr<Run>
  {
    std::shared_ptr<Run> run;
    {
      const std::scoped_lock lock(mutex_);
      run = run_;
    }

    if (run == nullptr)
    {
      throw std::runtime_error("HTTP transport must be running before send().");
    }
    return run;
  }

  /// The GET listen loop starts once `notifications/initialized` has been sent: at the start of
  /// a session, and again after the server ended the previous one.
  [[nodiscard]] auto startsListenLoop(const Run &run, const jsonrpc::Message &message) const -> bool
  {
    return enableGetListen_.load(std::memory_order_acquire) && isInitializedNotification(message) && !run.listening.load(std::memory_order_acquire);
  }

  /// Hands @p message to the inbound handler, from a thread of the runtime.
  auto deliver(const std::shared_ptr<Run> &run, const jsonrpc::Message &message) noexcept -> void
  {
    try
    {
      if (inboundMessageHandler_ == nullptr)
      {
        return;
      }

      if (!handlerStrand_.has_value())
      {
        callInboundHandler(runtime_, run, inboundMessageHandler_, message, errorReporter_);
        return;
      }

      boost::asio::post(*handlerStrand_,
                        [runtime = runtime_, run, handler = inboundMessageHandler_, message, reporter = errorReporter_]() -> void
                        { callInboundHandler(runtime, run, handler, message, reporter); });
    }
    catch (...)
    {
      reportLater(runtime_, run, errorReporter_, caughtMessage());
    }
  }

  static auto callInboundHandler(const std::shared_ptr<runtime::Runtime> &runtime,
                                 const std::shared_ptr<Run> &run,
                                 const InboundHandler &handler,
                                 const jsonrpc::Message &message,
                                 const ErrorReporter &reporter) noexcept -> void
  {
    try
    {
      if (const auto delivery = run->deliveries.tryEnter(); delivery.has_value())
      {
        handler(message);
      }
    }
    catch (...)
    {
      reportLater(runtime, run, reporter, caughtMessage());
    }
  }

  auto onSent(const std::shared_ptr<Run> &run, const http::StreamableHttpSendResult &result, bool startsListening) noexcept -> void
  {
    try
    {
      const auto delivery = run->deliveries.tryEnter();
      if (!delivery.has_value())
      {
        return;  // the transport stopped meanwhile
      }

      for (const jsonrpc::Message &inboundMessage : result.messages)
      {
        deliver(run, inboundMessage);
      }

      if (result.response.has_value())
      {
        deliver(run, toMessage(*result.response));
      }

      if (startsListening && inboundMessageHandler_ != nullptr)
      {
        startListenLoop(run);
      }
    }
    catch (...)
    {
      reportLater(runtime_, run, errorReporter_, caughtMessage());
    }
  }

  auto startListenLoop(const std::shared_ptr<Run> &run) -> void
  {
    if (run->listening.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }

    run->listenFailures = 0;
    continueListenLoop(run);
  }

  static auto endListenLoop(Run &run) noexcept -> void { run.listening.store(false, std::memory_order_release); }

  /// The next GET of the listen stream: the first of a stream, or a poll of the open one.
  auto continueListenLoop(const std::shared_ptr<Run> &run) noexcept -> void
  {
    try
    {
      const bool opens = !std::exchange(run->listenOpened, true) || !client_.hasActiveListenStream();
      ListenCompletion completion(boost::asio::any_io_executor {},
                                  [weakSelf = weakSelf_, run, opens](const ListenCompletion::Result &result) -> void
                                  {
                                    if (const auto self = weakSelf.lock())
                                    {
                                      self->onListenResult(run, opens, result);
                                    }
                                  });
      if (opens)
      {
        ClientAccess::asyncOpenListenStream(client_, originOf(run), std::move(completion));
      }
      else
      {
        ClientAccess::asyncPollListenStream(client_, originOf(run), std::move(completion));
      }
    }
    catch (...)
    {
      endListenLoop(*run);
      reportLater(runtime_, run, errorReporter_, caughtMessage());
    }
  }

  auto onListenResult(const std::shared_ptr<Run> &run, bool opened, const ListenCompletion::Result &result) noexcept -> void
  {
    try
    {
      const auto delivery = run->deliveries.tryEnter();
      if (!delivery.has_value())
      {
        return;  // the transport stopped: the run is over
      }

      if (const auto *error = std::get_if<ListenCompletion::Error>(&result); error != nullptr)
      {
        // stop() ends the stream on purpose, and with it the run. Anything else is reported,
        // and the loop goes on where the stream was.
        if (!isCurrentRun(run))
        {
          return;
        }
        reportLater(runtime_, run, errorReporter_, error->message);
        retryListenLoopLater(run);
        return;
      }

      const auto &listenResult = std::get<http::StreamableHttpListenResult>(result);
      run->listenFailures = 0;

      // 405: the server offers no GET stream, and is not asked again. 404: it ended the session.
      if (opened && listenResult.statusCode == http::detail::kHttpStatusMethodNotAllowed)
      {
        enableGetListen_.store(false, std::memory_order_release);
        endListenLoop(*run);
        return;
      }

      if (listenResult.statusCode == http::detail::kHttpStatusNotFound)
      {
        endListenLoop(*run);
        return;
      }

      for (const jsonrpc::Message &inboundMessage : listenResult.messages)
      {
        deliver(run, inboundMessage);
      }

      if (!listenResult.streamOpen)
      {
        endListenLoop(*run);
        return;
      }

      continueListenLoop(run);
    }
    catch (...)
    {
      endListenLoop(*run);
      reportLater(runtime_, run, errorReporter_, caughtMessage());
    }
  }

  /// After a failure the loop goes on once the retry delay has passed, `limits.maxRetryAttempts`
  /// times in a row at most.
  auto retryListenLoopLater(const std::shared_ptr<Run> &run) -> void
  {
    ++run->listenFailures;
    if (run->listenFailures > listenRetryAttempts_)
    {
      endListenLoop(*run);
      return;
    }

    if (!reconnectDelay_)
    {
      continueListenLoopAfter(run, listenRetryDelay_);
      return;
    }

    // The application says how long. It is asked where its code runs: this thread may be an
    // I/O thread.
    boost::asio::post(runtime_->blockingExecutor(),
                      [weakSelf = weakSelf_, run, attempt = run->listenFailures]() -> void
                      {
                        if (const auto self = weakSelf.lock())
                        {
                          self->askReconnectDelay(run, attempt);
                        }
                      });
  }

  /// Asks the application for the pause after failure number @p attempt in a row, and goes on
  /// with the loop after that pause. stop() waits for the call, and may be made inside it.
  auto askReconnectDelay(const std::shared_ptr<Run> &run, std::uint32_t attempt) noexcept -> void
  {
    try
    {
      const auto delivery = run->deliveries.tryEnter();
      if (!delivery.has_value())
      {
        return;  // the transport stopped: the run is over
      }

      const std::chrono::milliseconds chosen = reconnectDelay_(attempt);
      continueListenLoopAfter(run, std::clamp(chosen, std::chrono::milliseconds::zero(), longestListenRetryDelay_));
    }
    catch (...)
    {
      endListenLoop(*run);
      reportLater(runtime_, run, errorReporter_, caughtMessage());
    }
  }

  /// Goes on with the loop once @p delay has passed, unless the transport has stopped by then.
  auto continueListenLoopAfter(const std::shared_ptr<Run> &run, std::chrono::milliseconds delay) -> void
  {
    const auto timer = std::make_shared<boost::asio::steady_timer>(runtime_->ioExecutor());
    const std::scoped_lock lock(mutex_);
    if (run_ != run)
    {
      return;  // stop() has taken the run over
    }

    run->pause = timer;
    timer->expires_after(delay);
    timer->async_wait(
      [weakSelf = weakSelf_, run, timer](const boost::system::error_code &error) -> void
      {
        const auto self = weakSelf.lock();
        if (error || self == nullptr)
        {
          return;  // stop() ended the pause, or the transport is gone
        }

        if (const auto delivery = run->deliveries.tryEnter(); delivery.has_value())
        {
          self->continueListenLoop(run);
        }
      });
  }

  /// Ends the MCP session with an HTTP DELETE, when one was captured during initialize, and
  /// gives the server `sessionTerminationTimeout` to answer, or the time left until
  /// @p deadline when that is less.
  auto terminateSession(const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> void
  {
    try
    {
      if (runtime_->isShutdown() || runtime_->isManual())
      {
        // Nothing runs the exchange while stop() waits: a runtime that is shut down runs nothing
        // any more, and a manual one runs what its owner polls. stop() does not poll it: that
        // would run other handlers of the runtime inside this call.
        return;
      }

      ::mcp::detail::AsyncScope pending;
      std::optional<::mcp::detail::AsyncScope::Lease> acquired = pending.tryAcquire();
      if (!acquired.has_value())
      {
        return;
      }

      const auto lease = std::make_shared<::mcp::detail::AsyncScope::Lease>(std::move(*acquired));
      const auto cancellation = std::make_shared<http::RequestCancellation>();
      ClientAccess::asyncTerminateSession(
        client_,
        cancellation,
        ::mcp::detail::Completion<bool>(boost::asio::any_io_executor {}, [lease](const ::mcp::detail::Completion<bool>::Result &) -> void { lease->release(); }));

      std::chrono::milliseconds bound = sessionTerminationTimeout_;
      if (deadline.has_value())
      {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
        bound = std::clamp(left, std::chrono::milliseconds::zero(), bound);
      }
      static_cast<void>(pending.join(bound));

      // Ends a DELETE the server has not answered. A token provider that is still being asked
      // for the token of that DELETE is not waited for: stop() is bounded.
      cancellation->cancel();
    }
    catch (...)
    {
      // stop() does not report: the session then ends when the server gives it up.
    }
  }

  // Read from the options before they are moved into client_, so they are declared before it.
  ErrorReporter errorReporter_;
  std::atomic<bool> enableGetListen_ {false};
  std::chrono::milliseconds listenRetryDelay_;
  std::chrono::milliseconds longestListenRetryDelay_;
  /// The application's choice of the pause after a failure of the listen loop; may be empty.
  std::function<std::chrono::milliseconds(std::uint32_t)> reconnectDelay_;
  std::uint32_t listenRetryAttempts_;
  std::chrono::milliseconds sessionTerminationTimeout_;
  /// For the calls into the application that the executor of the exchanges makes itself (see
  /// HttpClientTransportConfig). Empty when it makes none.
  std::function<bool(const std::optional<std::chrono::steady_clock::time_point> &)> waitForExecutorCalls_;
  std::function<bool()> isInExecutorCall_;
  std::shared_ptr<runtime::Runtime> runtime_;
  /// Shared with the executor of the client, which the operations in flight keep alive.
  Running running_ = std::make_shared<std::atomic<bool>>(false);
  /// Cancelled once the completions of the exchanges in flight are to be dropped (see
  /// guardExecutor()): when the transport stops after its runtime has shut down, or ends.
  ::mcp::detail::CancelSource dropExchanges_;
  mutable std::mutex mutex_;
  /// Null while the transport does not run. Guarded by mutex_.
  std::shared_ptr<Run> run_;
  /// The run that started last, also while stop() ends it. Guarded by mutex_.
  std::weak_ptr<Run> lastRun_;
  /// The run whose calls into the application a stop still has to wait for: the run that is
  /// being stopped, or one that a stop with a deadline left behind. Guarded by mutex_.
  std::shared_ptr<Run> unfinished_;
  /// True from the stop that ends a run until a stop has sent the session DELETE for it (or
  /// found none to send). Guarded by mutex_.
  bool sessionEndOwed_ = false;
  InboundHandler inboundMessageHandler_;
  /// Set when the inbound handler is the application's: it is then called here from the runtime's threads.
  std::optional<HandlerStrand> handlerStrand_;
  http::StreamableHttpClient client_;
  /// Set by create(), before anything else uses the transport.
  std::weak_ptr<StreamableHttpClientTransport> weakSelf_;
};

}  // namespace

auto detail::makeHttpClientTransport(HttpClientTransportConfig config) -> std::shared_ptr<HttpClientTransport>
{
  return StreamableHttpClientTransport::create(std::move(config));
}

auto makeStreamableHttpClientTransport(http::StreamableHttpClientOptions options,
                                       http::StreamableHttpClient::RequestExecutor requestExecutor,
                                       std::function<void(const jsonrpc::Message &)> inboundMessageHandler) -> std::shared_ptr<Transport>
{
  detail::HttpClientTransportConfig config;
  config.options = std::move(options);
  config.requestExecutor = std::move(requestExecutor);
  config.inboundMessageHandler = std::move(inboundMessageHandler);
  config.inboundMessageHandlerMayBlock = true;
  return StreamableHttpClientTransport::create(std::move(config));
}

}  // namespace mcp::transport

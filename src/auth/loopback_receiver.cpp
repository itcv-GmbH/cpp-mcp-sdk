#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "mcp/auth/loopback_authorization_code.hpp"
#include "mcp/auth/loopback_receiver_error.hpp"
#include "mcp/auth/loopback_receiver_options.hpp"
#include "mcp/auth/loopback_redirect_receiver.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/http_server_options.hpp"
#include "mcp/transport/http/http_server_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// hicpp-signed-bitwise, misc-const-correctness, misc-include-cleaner)

namespace mcp::auth
{
namespace
{

constexpr std::uint16_t kHttpStatusOk = 200;
constexpr std::uint16_t kHttpStatusBadRequest = 400;
constexpr std::uint16_t kHttpStatusNotFound = 404;
constexpr std::uint16_t kHttpStatusMethodNotAllowed = 405;
constexpr std::uint16_t kHttpStatusServiceUnavailable = 503;

constexpr std::string_view kNotStartedMessage = "Loopback redirect receiver must be started before waiting for an authorization code";
constexpr std::string_view kNotRunningMessage = "Loopback redirect receiver is not running";

auto normalizeCallbackPath(std::string_view path) -> std::string
{
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(path);
  if (trimmed.empty())
  {
    throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "Loopback callbackPath must not be empty");
  }

  if (trimmed.find('?') != std::string_view::npos || trimmed.find('#') != std::string_view::npos)
  {
    throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "Loopback callbackPath must not contain query or fragment components");
  }

  std::string normalized(trimmed);
  if (normalized.front() != '/')
  {
    normalized.insert(normalized.begin(), '/');
  }

  while (normalized.size() > 1 && normalized.back() == '/')
  {
    normalized.pop_back();
  }

  return normalized;
}

auto decodeQueryComponent(std::string_view encoded) -> std::string
{
  auto decodeNibble = [](char value) -> std::optional<std::uint8_t>
  {
    if (value >= '0' && value <= '9')
    {
      return static_cast<std::uint8_t>(value - '0');
    }

    if (value >= 'A' && value <= 'F')
    {
      return static_cast<std::uint8_t>(10 + (value - 'A'));
    }

    if (value >= 'a' && value <= 'f')
    {
      return static_cast<std::uint8_t>(10 + (value - 'a'));
    }

    return std::nullopt;
  };

  std::string decoded;
  decoded.reserve(encoded.size());

  for (std::size_t index = 0; index < encoded.size(); ++index)
  {
    const char character = encoded[index];
    if (character == '+')
    {
      decoded.push_back(' ');
      continue;
    }

    if (character != '%')
    {
      decoded.push_back(character);
      continue;
    }

    if (index + 2 >= encoded.size())
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kProtocolViolation, "Loopback callback query includes an invalid percent-encoding sequence");
    }

    const auto high = decodeNibble(encoded[index + 1]);
    const auto low = decodeNibble(encoded[index + 2]);
    if (!high.has_value() || !low.has_value())
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kProtocolViolation, "Loopback callback query includes a non-hex percent-encoding sequence");
    }

    decoded.push_back(static_cast<char>(((*high) << 4U) | *low));
    index += 2;
  }

  return decoded;
}

auto parseQueryParameterValue(std::string_view query, std::string_view key) -> std::optional<std::string>
{
  std::size_t begin = 0;
  while (begin <= query.size())
  {
    std::size_t end = query.find('&', begin);
    if (end == std::string_view::npos)
    {
      end = query.size();
    }

    const std::string_view pair = query.substr(begin, end - begin);
    if (!pair.empty())
    {
      const std::size_t separator = pair.find('=');
      const std::string_view encodedName = separator == std::string_view::npos ? pair : pair.substr(0, separator);
      const std::string_view encodedValue = separator == std::string_view::npos ? std::string_view {} : pair.substr(separator + 1);

      const std::string decodedName = decodeQueryComponent(encodedName);
      if (decodedName == key)
      {
        return decodeQueryComponent(encodedValue);
      }
    }

    if (end == query.size())
    {
      break;
    }

    begin = end + 1;
  }

  return std::nullopt;
}

auto splitRequestTarget(std::string_view target) -> std::pair<std::string, std::string>
{
  if (target.empty())
  {
    return {"/", ""};
  }

  const std::size_t querySeparator = target.find('?');
  if (querySeparator == std::string_view::npos)
  {
    return {normalizeCallbackPath(target), ""};
  }

  const std::string_view rawPath = target.substr(0, querySeparator);
  const std::string_view query = target.substr(querySeparator + 1);
  return {normalizeCallbackPath(rawPath.empty() ? "/" : rawPath), std::string(query)};
}

auto defaultSuccessHtml() -> std::string
{
  return "<!doctype html><html><head><meta charset=\"utf-8\"><title>Authorization complete</title></head><body><h1>Authorization complete</h1><p>You can return to the "
         "application.</p></body></html>";
}

auto htmlResponse(std::uint16_t statusCode, std::string body) -> transport::http::ServerResponse
{
  transport::http::ServerResponse response;
  response.statusCode = statusCode;
  response.body = std::move(body);
  transport::http::setHeader(response.headers, transport::http::kHeaderContentType, "text/html; charset=utf-8");
  return response;
}

/// The answer to a callback that reaches a receiver no longer serving the start it was sent to.
auto stoppedResponse() -> transport::http::ServerResponse
{
  return htmlResponse(kHttpStatusServiceUnavailable, "<html><body><h1>Authorization receiver stopped</h1></body></html>");
}

/// The answer of one parked waitForAuthorizationCode(): delivered exactly once, a code or an error.
using CodeCompletion = mcp::detail::Completion<LoopbackAuthorizationCode>;

/// What one start of the receiver decides: the authorization response of its callback, or the
/// reason the callback was refused.
using CallbackOutcome = std::variant<LoopbackAuthorizationCode, LoopbackReceiverError>;

/// How the receiver took an authorization callback.
enum class CallbackDisposition : std::uint8_t
{
  kAccepted,
  kRejected,
  kStale,
};

/// A completion that answers the future one waiter blocks on.
auto completionFor(const std::shared_ptr<std::promise<LoopbackAuthorizationCode>> &promise) -> CodeCompletion
{
  return CodeCompletion(
    [promise](CodeCompletion::Result result) -> void
    {
      if (LoopbackAuthorizationCode *code = std::get_if<0>(&result); code != nullptr)
      {
        promise->set_value(std::move(*code));
        return;
      }

      const CodeCompletion::Error &error = std::get<1>(result);
      promise->set_exception(error.exception != nullptr
                               ? error.exception
                               : std::make_exception_ptr(LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure,
                                                                               "Loopback redirect receiver ended the wait without an answer: " + error.message)));
    });
}

/// An outcome on its way to the wait it answers. It is taken under the receiver's lock and
/// delivered after the lock is released.
struct Delivery
{
  CodeCompletion waiter;
  std::optional<CallbackOutcome> outcome;

  auto deliver() -> void
  {
    if (!waiter || !outcome.has_value())
    {
      return;
    }

    if (LoopbackAuthorizationCode *code = std::get_if<LoopbackAuthorizationCode>(&*outcome); code != nullptr)
    {
      waiter.complete(std::move(*code));
      return;
    }

    // A new error rather than a copy of the outcome's: copies of a std::runtime_error share
    // one message buffer, and the waiter reads its exception on another thread while this
    // delivery destroys the outcome.
    const LoopbackReceiverError &error = std::get<LoopbackReceiverError>(*outcome);
    waiter.fail(CodeCompletion::Error::failed(error.what(), std::make_exception_ptr(LoopbackReceiverError(error.code(), std::string(error.what())))));
  }
};

/// Returns the code of @p outcome, or throws the error it carries.
auto settle(CallbackOutcome outcome) -> LoopbackAuthorizationCode
{
  if (LoopbackAuthorizationCode *code = std::get_if<LoopbackAuthorizationCode>(&outcome); code != nullptr)
  {
    return std::move(*code);
  }

  throw std::get<LoopbackReceiverError>(outcome);
}

/// The callback path a moved-from receiver reports.
auto movedFromCallbackPath() noexcept -> const std::string &
{
  static const std::string kEmpty;
  return kEmpty;
}

}  // namespace

/// The receiver's state, shared by the public handle, the request handler of the callback server
/// (which holds it weakly) and every parked wait (which holds it strongly while it blocks).
struct LoopbackRedirectReceiver::Impl : std::enable_shared_from_this<LoopbackRedirectReceiver::Impl>
{
  explicit Impl(LoopbackReceiverOptions options)
    : options_(std::move(options))
  {
    options_.callbackPath = normalizeCallbackPath(options_.callbackPath);
    if (options_.authorizationTimeout <= std::chrono::milliseconds::zero())
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "Loopback authorizationTimeout must be greater than zero");
    }

    if (!options_.successHtml.has_value())
    {
      options_.successHtml = defaultSuccessHtml();
    }
  }

  auto start() -> void
  {
    std::uint64_t stopEpoch = 0;
    std::uint64_t runId = 0;
    {
      const std::scoped_lock lock(mutex_);
      if (server_ != nullptr)
      {
        return;
      }

      stopEpoch = stopEpoch_;
      runId = ++nextRunId_;
    }

    transport::http::HttpServerOptions httpOptions;
    httpOptions.endpoint.path = options_.callbackPath;
    httpOptions.endpoint.bindAddress = "127.0.0.1";
    httpOptions.endpoint.port = 0;
    httpOptions.endpoint.bindLocalhostOnly = true;
    httpOptions.runtime = options_.runtime;

    auto server = std::make_unique<transport::http::HttpServerRuntime>(std::move(httpOptions));
    server->setRequestHandler(
      [weakCore = weak_from_this(), runId](const transport::http::ServerRequest &request) -> transport::http::ServerResponse
      {
        const std::shared_ptr<Impl> core = weakCore.lock();
        if (core == nullptr)
        {
          return stoppedResponse();
        }

        return core->handleRequest(request, runId);
      });

    try
    {
      server->start();
    }
    catch (const std::exception &error)
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, "Failed to start loopback redirect receiver: " + std::string(error.what()));
    }

    const std::uint16_t port = server->localPort();
    Run previous;
    bool stoppedWhileStarting = false;
    {
      const std::scoped_lock lock(mutex_);
      if (stopEpoch_ != stopEpoch)
      {
        stoppedWhileStarting = true;
      }
      else if (server_ == nullptr)
      {
        server_ = std::move(server);
        port_ = port;
        runId_ = runId;
        previous = std::exchange(run_, Run {});
      }
    }

    // A server that was not published (a concurrent start() published first, or a stop() came
    // in between) stops here, outside the lock.
    server.reset();
    if (stoppedWhileStarting)
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, "Loopback redirect receiver was stopped while it was starting");
    }
  }

  auto stop() noexcept -> void
  {
    std::unique_ptr<transport::http::HttpServerRuntime> server;
    Delivery delivery;
    {
      const std::scoped_lock lock(mutex_);
      ++stopEpoch_;
      runId_ = 0;
      port_ = 0;
      server = std::move(server_);
      delivery.waiter = std::move(run_.waiter);
    }

    if (delivery.waiter)
    {
      delivery.outcome =
        LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, "Loopback redirect receiver was stopped before the OAuth authorization callback arrived");
      delivery.deliver();
    }

    // Waits for the callbacks the server is running; none of them reaches this start's state
    // afterwards.
    if (server != nullptr)
    {
      server->stop();
    }
  }

  [[nodiscard]] auto isRunning() const noexcept -> bool
  {
    const std::scoped_lock lock(mutex_);
    return server_ != nullptr;
  }

  [[nodiscard]] auto localPort() const noexcept -> std::uint16_t
  {
    const std::scoped_lock lock(mutex_);
    return port_;
  }

  [[nodiscard]] auto callbackPath() const noexcept -> const std::string & { return options_.callbackPath; }

  [[nodiscard]] auto redirectUri() const -> std::string
  {
    const std::uint16_t port = localPort();
    if (port == 0)
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, std::string(kNotRunningMessage));
    }

    return "http://localhost:" + std::to_string(port) + options_.callbackPath;
  }

  auto waitForAuthorizationCode(std::string expectedState, std::optional<std::chrono::milliseconds> timeoutOverride, std::optional<std::string> expectedIssuer)
    -> LoopbackAuthorizationCode
  {
    const std::chrono::milliseconds timeout = timeoutOverride.value_or(options_.authorizationTimeout);
    std::optional<CallbackOutcome> outcome;
    std::future<LoopbackAuthorizationCode> future;
    std::uint64_t runId = 0;
    std::uint64_t waitId = 0;
    {
      const std::scoped_lock lock(mutex_);
      if (server_ == nullptr)
      {
        throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, std::string(kNotStartedMessage));
      }

      if (run_.consumed)
      {
        throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "waitForAuthorizationCode can only be called once per receiver start");
      }

      if (run_.waiter)
      {
        throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "waitForAuthorizationCode can only be called once per receiver start; another call is waiting");
      }

      const std::string_view trimmedState = mcp::detail::trimAsciiWhitespace(expectedState);
      if (trimmedState.empty())
      {
        throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "expectedState must not be empty");
      }

      if (timeout <= std::chrono::milliseconds::zero())
      {
        throw LoopbackReceiverError(LoopbackReceiverErrorCode::kInvalidInput, "timeoutOverride must be greater than zero");
      }

      run_.expectedState = std::string(trimmedState);

      if (expectedIssuer.has_value())
      {
        const std::string_view trimmedIssuer = mcp::detail::trimAsciiWhitespace(*expectedIssuer);
        run_.expectedIssuer = trimmedIssuer.empty() ? std::nullopt : std::optional<std::string>(std::string(trimmedIssuer));
      }

      if (run_.pendingCode.has_value() && !run_.decided)
      {
        run_.decided = true;
        run_.undeliveredOutcome = evaluateLocked(std::move(*run_.pendingCode));
        run_.pendingCode.reset();
      }

      if (run_.undeliveredOutcome.has_value())
      {
        run_.consumed = true;
        outcome = std::move(run_.undeliveredOutcome);
        run_.undeliveredOutcome.reset();
      }
      else
      {
        auto promise = std::make_shared<std::promise<LoopbackAuthorizationCode>>();
        future = promise->get_future();
        run_.waiter = completionFor(promise);
        waitId = ++nextWaitId_;
        run_.waitId = waitId;
        runId = runId_;
      }
    }

    if (outcome.has_value())
    {
      return settle(std::move(*outcome));
    }

    // The calling thread blocks here, and only here: a callback, stop() (also from the
    // destructor) or the timeout ends the wait. A wait whose time is up but whose answer was
    // already handed out takes that answer, which is set without blocking.
    if (future.wait_for(timeout) != std::future_status::ready && reclaimWait(runId, waitId))
    {
      throw LoopbackReceiverError(LoopbackReceiverErrorCode::kTimeout, "Timed out waiting for OAuth authorization callback");
    }

    return future.get();
  }

private:
  /// State of one start. A start replaces it when it publishes its server.
  struct Run
  {
    std::optional<std::string> expectedState;
    std::optional<std::string> expectedIssuer;
    /// A callback that arrived before a wait named the state to check it against.
    std::optional<LoopbackAuthorizationCode> pendingCode;
    /// The decided outcome that no wait has taken yet.
    std::optional<CallbackOutcome> undeliveredOutcome;
    /// The one wait parked for the outcome, and its number.
    CodeCompletion waiter;
    std::uint64_t waitId = 0;
    bool decided = false;
    bool consumed = false;
  };

  auto handleRequest(const transport::http::ServerRequest &request, std::uint64_t runId) -> transport::http::ServerResponse
  {
    if (request.method != transport::http::ServerRequestMethod::kGet)
    {
      return htmlResponse(kHttpStatusMethodNotAllowed, "<html><body><h1>Method not allowed</h1></body></html>");
    }

    std::string requestPath;
    std::string query;
    try
    {
      const auto [parsedPath, parsedQuery] = splitRequestTarget(request.path);
      requestPath = parsedPath;
      query = parsedQuery;
    }
    catch (const LoopbackReceiverError &error)
    {
      return htmlResponse(kHttpStatusBadRequest, std::string("<html><body><h1>Invalid callback URL</h1><p>") + error.what() + "</p></body></html>");
    }

    if (requestPath != options_.callbackPath)
    {
      return htmlResponse(kHttpStatusNotFound, "<html><body><h1>Not found</h1></body></html>");
    }

    std::optional<std::string> code;
    std::optional<std::string> error;
    std::optional<std::string> state;
    std::optional<std::string> iss;
    try
    {
      code = parseQueryParameterValue(query, "code");
      error = parseQueryParameterValue(query, "error");
      state = parseQueryParameterValue(query, "state");
      iss = parseQueryParameterValue(query, "iss");
    }
    catch (const LoopbackReceiverError &callbackError)
    {
      signalFailure(runId, LoopbackReceiverErrorCode::kProtocolViolation, std::string("Invalid callback query encoding: ") + callbackError.what());
      return htmlResponse(kHttpStatusBadRequest, "<html><body><h1>Invalid callback query encoding</h1></body></html>");
    }

    if (!state.has_value() || mcp::detail::trimAsciiWhitespace(*state).empty())
    {
      signalFailure(runId, LoopbackReceiverErrorCode::kProtocolViolation, "OAuth callback did not include the required state parameter");
      return htmlResponse(kHttpStatusBadRequest, "<html><body><h1>Missing state callback parameter</h1></body></html>");
    }

    const bool hasCode = code.has_value() && !mcp::detail::trimAsciiWhitespace(*code).empty();
    const bool hasError = error.has_value() && !mcp::detail::trimAsciiWhitespace(*error).empty();
    if (hasCode == hasError)
    {
      // RFC 6749 section 4.1.2: an authorization response carries exactly one of code or error.
      signalFailure(runId, LoopbackReceiverErrorCode::kProtocolViolation, "OAuth callback must include exactly one of code or error parameters");
      return htmlResponse(kHttpStatusBadRequest, "<html><body><h1>Invalid callback parameters</h1></body></html>");
    }

    LoopbackAuthorizationCode authorizationCode;
    authorizationCode.state = *state;
    authorizationCode.iss = std::move(iss);
    if (hasCode)
    {
      authorizationCode.code = *code;
    }
    else
    {
      authorizationCode.error = *error;
    }

    const CallbackDisposition disposition = processAuthorizationCode(runId, std::move(authorizationCode));
    if (disposition == CallbackDisposition::kStale)
    {
      return stoppedResponse();
    }

    if (disposition == CallbackDisposition::kRejected)
    {
      return htmlResponse(kHttpStatusBadRequest, "<html><body><h1>State mismatch</h1><p>Authorization aborted for security reasons.</p></body></html>");
    }

    return htmlResponse(kHttpStatusOk, options_.successHtml.value_or(defaultSuccessHtml()));
  }

  auto processAuthorizationCode(std::uint64_t runId, LoopbackAuthorizationCode authorizationCode) -> CallbackDisposition
  {
    Delivery delivery;
    CallbackDisposition disposition = CallbackDisposition::kAccepted;
    {
      const std::scoped_lock lock(mutex_);
      if (runId_ != runId)
      {
        return CallbackDisposition::kStale;
      }

      if (run_.decided)
      {
        return CallbackDisposition::kAccepted;
      }

      if (!run_.expectedState.has_value())
      {
        run_.pendingCode = std::move(authorizationCode);
        return CallbackDisposition::kAccepted;
      }

      CallbackOutcome outcome = evaluateLocked(std::move(authorizationCode));
      if (std::holds_alternative<LoopbackReceiverError>(outcome))
      {
        disposition = CallbackDisposition::kRejected;
      }
      delivery = decideLocked(std::move(outcome));
    }

    delivery.deliver();
    return disposition;
  }

  auto signalFailure(std::uint64_t runId, LoopbackReceiverErrorCode code, const std::string &message) -> void
  {
    Delivery delivery;
    {
      const std::scoped_lock lock(mutex_);
      if (runId_ != runId || run_.decided)
      {
        return;
      }

      delivery = decideLocked(LoopbackReceiverError(code, message));
    }

    delivery.deliver();
  }

  /// Checks a callback against the state and issuer the wait of this start recorded.
  [[nodiscard]] auto evaluateLocked(LoopbackAuthorizationCode authorizationCode) const -> CallbackOutcome
  {
    if (!run_.expectedState.has_value() || authorizationCode.state != *run_.expectedState)
    {
      return LoopbackReceiverError(LoopbackReceiverErrorCode::kStateMismatch, "OAuth callback state mismatch; possible CSRF attempt detected");
    }

    // RFC 9207 section 2.4: when an expected issuer was recorded, a present iss in the
    // callback (success or error response) must match it exactly, before the caller can act
    // on the code or on the error fields. No normalization of any kind is applied.
    if (run_.expectedIssuer.has_value() && authorizationCode.iss.has_value() && *authorizationCode.iss != *run_.expectedIssuer)
    {
      return LoopbackReceiverError(LoopbackReceiverErrorCode::kIssuerMismatch,
                                   "OAuth callback iss does not match the recorded authorization server "
                                   "issuer; possible mix-up attack detected");
    }

    return CallbackOutcome(std::move(authorizationCode));
  }

  /// Records the outcome of this start and takes the parked wait it answers, if there is one.
  auto decideLocked(CallbackOutcome outcome) -> Delivery
  {
    run_.decided = true;
    Delivery delivery;
    if (!run_.waiter)
    {
      run_.undeliveredOutcome = std::move(outcome);
      return delivery;
    }

    run_.consumed = true;
    delivery.waiter = std::move(run_.waiter);
    delivery.outcome = std::move(outcome);
    return delivery;
  }

  /// Takes back the parked wait @p waitId of run @p runId whose time is up. False when its
  /// answer was already handed out, by a callback or by stop().
  auto reclaimWait(std::uint64_t runId, std::uint64_t waitId) -> bool
  {
    CodeCompletion reclaimed;
    {
      const std::scoped_lock lock(mutex_);
      if (runId_ != runId || run_.waitId != waitId || !run_.waiter)
      {
        return false;
      }

      reclaimed = std::move(run_.waiter);
    }

    return true;
  }

  LoopbackReceiverOptions options_;

  // A leaf: never held across the server's start, stop or destruction, nor across the delivery
  // of an outcome to a wait.
  mutable std::mutex mutex_;
  std::unique_ptr<transport::http::HttpServerRuntime> server_;
  std::uint16_t port_ = 0;
  /// The start the published server serves; 0 while stopped. A callback of any other start is stale.
  std::uint64_t runId_ = 0;
  std::uint64_t nextRunId_ = 0;
  /// Counts stop() calls, so a start() that a stop() overtook discards its server.
  std::uint64_t stopEpoch_ = 0;
  std::uint64_t nextWaitId_ = 0;
  Run run_;
};

LoopbackReceiverError::LoopbackReceiverError(LoopbackReceiverErrorCode code, const std::string &message)
  : std::runtime_error(message)
  , code_(code)
{
}

auto LoopbackReceiverError::code() const noexcept -> LoopbackReceiverErrorCode
{
  return code_;
}

LoopbackRedirectReceiver::LoopbackRedirectReceiver(LoopbackReceiverOptions options)
  : impl_(std::make_shared<Impl>(std::move(options)))
{
}

LoopbackRedirectReceiver::~LoopbackRedirectReceiver()
{
  if (impl_ != nullptr)
  {
    impl_->stop();
  }
}

LoopbackRedirectReceiver::LoopbackRedirectReceiver(LoopbackRedirectReceiver &&other) noexcept = default;

auto LoopbackRedirectReceiver::operator=(LoopbackRedirectReceiver &&other) noexcept -> LoopbackRedirectReceiver &
{
  if (this != &other)
  {
    if (impl_ != nullptr)
    {
      impl_->stop();
    }

    impl_ = std::move(other.impl_);
  }

  return *this;
}

auto LoopbackRedirectReceiver::start() -> void
{
  if (impl_ == nullptr)
  {
    throw std::logic_error("LoopbackRedirectReceiver::start() called on a moved-from receiver");
  }

  impl_->start();
}

auto LoopbackRedirectReceiver::stop() noexcept -> void
{
  if (impl_ != nullptr)
  {
    impl_->stop();
  }
}

auto LoopbackRedirectReceiver::isRunning() const noexcept -> bool
{
  return impl_ != nullptr && impl_->isRunning();
}

auto LoopbackRedirectReceiver::localPort() const noexcept -> std::uint16_t
{
  return impl_ != nullptr ? impl_->localPort() : std::uint16_t {0};
}

auto LoopbackRedirectReceiver::callbackPath() const noexcept -> const std::string &
{
  return impl_ != nullptr ? impl_->callbackPath() : movedFromCallbackPath();
}

auto LoopbackRedirectReceiver::redirectUri() const -> std::string
{
  if (impl_ == nullptr)
  {
    throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, std::string(kNotRunningMessage));
  }

  return impl_->redirectUri();
}

auto LoopbackRedirectReceiver::waitForAuthorizationCode(std::string expectedState,
                                                        std::optional<std::chrono::milliseconds> timeoutOverride,
                                                        std::optional<std::string> expectedIssuer) -> LoopbackAuthorizationCode
{
  // The wait holds its own reference to the core, so a stop(), a move or the destruction of
  // this handle on another thread ends the wait instead of freeing the state under it.
  const std::shared_ptr<Impl> core = impl_;
  if (core == nullptr)
  {
    throw LoopbackReceiverError(LoopbackReceiverErrorCode::kNetworkFailure, std::string(kNotStartedMessage));
  }

  return core->waitForAuthorizationCode(std::move(expectedState), timeoutOverride, std::move(expectedIssuer));
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers,
// hicpp-signed-bitwise, misc-const-correctness, misc-include-cleaner)

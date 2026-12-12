#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <typeinfo>
#include <utility>
#include <variant>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/system/error_code.hpp>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_discovery_error.hpp"
#include "mcp/auth/client_registration_error.hpp"
#include "mcp/auth/enterprise_authorization_error.hpp"
#include "mcp/auth/loopback_receiver_error.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_token_endpoint_error.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/detail/parsed_absolute_url.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/http/sse/event_stream_parser.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/header_value_codec.hpp"
#include "mcp/transport/http/http_status_error.hpp"
#include "mcp/transport/http/request_cancellation.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/http/streamable_http_listen_result.hpp"
#include "mcp/transport/http/streamable_http_send_result.hpp"
#include "mcp/util/cancellation.hpp"
#include "transport/http/streamable_http_client_access.hpp"
#include "transport/http/waiting_caller.hpp"

#ifndef MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK
#  define MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK 0
#endif

namespace mcp::transport::http
{
constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusMultipleChoices = 300;
constexpr std::uint16_t kStatusAccepted = 202;
constexpr std::uint16_t kStatusBadRequest = 400;
constexpr std::uint16_t kStatusUnauthorized = 401;
constexpr std::uint16_t kStatusNotFound = 404;
constexpr std::uint16_t kStatusMethodNotAllowed = 405;
constexpr std::uint32_t kDefaultRetryMilliseconds = 1000;
constexpr std::string_view kAcceptJsonAndSse = "application/json, text/event-stream";
constexpr std::string_view kAcceptSseOnly = "text/event-stream";
constexpr std::string_view kJsonContentType = "application/json";
constexpr std::string_view kSseContentType = "text/event-stream";
constexpr std::string_view kLegacyDefaultPostPath = "/rpc";
constexpr std::string_view kLegacyDefaultSsePath = "/events";
constexpr std::string_view kSubscriptionsListenMethod = "subscriptions/listen";
/// Upper bound of one blocking read on a live response stream; close() and
/// arriving bytes wake the read earlier.
constexpr std::chrono::milliseconds kLiveStreamReadWait {1000};
/// Upper bound on pre-registration and recently-completed request ids
/// remembered by closeRequestStream().
constexpr std::size_t kMaxPendingClosedRequestIds = 1024U;
constexpr std::size_t kMaxRecentlyCompletedRequestIds = 1024U;
constexpr std::string_view kSseStreamTerminatedError = "SSE stream terminated before delivering the JSON-RPC response.";
enum class ResponseContentType : std::uint8_t
{
  kNone,
  kJson,
  kSse,
  kUnknown,
};

static auto responseContentType(const ServerResponse &response) -> ResponseContentType
{
  const auto contentType = getHeader(response.headers, kHeaderContentType);
  if (!contentType.has_value())
  {
    return response.body.empty() ? ResponseContentType::kNone : ResponseContentType::kUnknown;
  }

  std::string normalized = detail::toLowerAscii(*contentType);
  const std::size_t parametersSeparator = normalized.find(';');
  if (parametersSeparator != std::string::npos)
  {
    normalized = normalized.substr(0, parametersSeparator);
  }

  const std::string_view trimmed = detail::trimAsciiWhitespace(normalized);
  if (trimmed == kJsonContentType)
  {
    return ResponseContentType::kJson;
  }

  if (trimmed == kSseContentType)
  {
    return ResponseContentType::kSse;
  }

  return ResponseContentType::kUnknown;
}

struct ParsedHttpEndpointUrl
{
  std::string scheme;
  std::string host;
  std::string port;
  std::string requestTarget;
};

static auto normalizeRequestTarget(std::string_view rawTarget) -> std::string
{
  std::string normalized(rawTarget);
  const std::size_t fragmentSeparator = normalized.find('#');
  if (fragmentSeparator != std::string::npos)
  {
    normalized.erase(fragmentSeparator);
  }

  if (normalized.empty())
  {
    return "/";
  }

  if (normalized.front() == '?')
  {
    return "/" + normalized;
  }

  if (normalized.front() != '/')
  {
    normalized.insert(normalized.begin(), '/');
  }

  return normalized;
}

static auto parseHttpEndpointUrl(std::string_view endpointUrl) -> std::optional<ParsedHttpEndpointUrl>
{
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsedAbsolute = mcp::detail::parseAbsoluteUrl(endpointUrl);
  if (!parsedAbsolute.has_value())
  {
    return std::nullopt;
  }

  ParsedHttpEndpointUrl parsed;
  parsed.scheme = parsedAbsolute->scheme;
  if (parsed.scheme != "http" && parsed.scheme != "https")
  {
    return std::nullopt;
  }

  parsed.host = parsedAbsolute->host;
  parsed.port = std::to_string(parsedAbsolute->port);

  std::string requestTarget = parsedAbsolute->path;
  if (parsedAbsolute->query.has_value())
  {
    requestTarget += "?" + *parsedAbsolute->query;
  }

  parsed.requestTarget = normalizeRequestTarget(requestTarget);

  if (parsed.host.empty() || parsed.port.empty())
  {
    return std::nullopt;
  }

  return parsed;
}

static auto sameOrigin(const ParsedHttpEndpointUrl &left, const ParsedHttpEndpointUrl &right) -> bool
{
  return left.scheme == right.scheme && left.host == right.host && left.port == right.port;
}

static auto isLegacyFallbackStatus(std::uint16_t statusCode) -> bool
{
  return statusCode == kStatusBadRequest || statusCode == kStatusNotFound || statusCode == kStatusMethodNotAllowed;
}

static auto endpointPathFromUrl(std::string_view endpointUrl) -> std::string
{
  if (endpointUrl.empty())
  {
    return "/mcp";
  }

  const std::size_t schemeSeparator = endpointUrl.find("://");
  if (schemeSeparator == std::string_view::npos)
  {
    return endpointUrl.front() == '/' ? std::string(endpointUrl) : std::string("/") + std::string(endpointUrl);
  }

  const std::size_t pathStart = endpointUrl.find('/', schemeSeparator + 3);
  if (pathStart == std::string_view::npos)
  {
    return "/mcp";
  }

  return std::string(endpointUrl.substr(pathStart));
}

static auto isInitializeRequest(const jsonrpc::Message &message) -> bool
{
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return false;
  }

  return std::get<jsonrpc::Request>(message).method == "initialize";
}

static auto isRequestMessage(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Request>(message);
}

static auto isNotificationOrResponse(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Notification>(message) || std::holds_alternative<jsonrpc::SuccessResponse>(message)
    || std::holds_alternative<jsonrpc::ErrorResponse>(message);
}

static auto asResponse(const jsonrpc::Message &message) -> std::optional<jsonrpc::Response>
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(message))
  {
    return jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)};
  }

  if (std::holds_alternative<jsonrpc::ErrorResponse>(message))
  {
    return jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};
  }

  return std::nullopt;
}

static auto responseMatchesRequestId(const jsonrpc::Response &response, const jsonrpc::RequestId &requestId) -> bool
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    return std::get<jsonrpc::SuccessResponse>(response).id == requestId;
  }

  const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
  return errorResponse.id.has_value() && *errorResponse.id == requestId;
}

static auto wwwAuthenticateValues(const ServerResponse &response) -> std::vector<std::string>
{
  std::vector<std::string> values;
  for (const Header &header : response.headers)
  {
    if (detail::equalsIgnoreCaseAscii(header.name, kHeaderWwwAuthenticate))
    {
      values.push_back(header.value);
    }
  }

  return values;
}

/// The error for an HTTP status the client cannot use.
static auto unexpectedStatus(const ServerResponse &response, std::string_view expectation) -> HttpStatusError
{
  return {response.statusCode, "Unexpected HTTP status " + std::to_string(response.statusCode) + " (expected " + std::string(expectation) + ").", wwwAuthenticateValues(response)};
}

struct ParsedSsePayload
{
  std::vector<jsonrpc::Message> messages;
  std::optional<jsonrpc::Response> matchingResponse;
  std::optional<std::string> lastEventId;
  std::optional<std::uint32_t> retryMilliseconds;
};

struct ParsedLegacySsePayload
{
  std::vector<jsonrpc::Message> messages;
  std::optional<std::string> endpoint;
  std::optional<std::string> lastEventId;
  std::optional<std::uint32_t> retryMilliseconds;
  bool sawEndpointEvent = false;
  bool firstEventWasEndpoint = false;
};

/// `limits.maxMessageSizeBytes` as the parser understands it. To the parser
/// zero means "no limit"; to the client it means that no event payload is
/// accepted (sseEventExceedsLimit), so the parser still has to bound its lines.
static auto sseParserLimit(std::size_t maxMessageSizeBytes) noexcept -> std::size_t
{
  return maxMessageSizeBytes == 0U ? 1U : maxMessageSizeBytes;
}

static auto sseEventExceedsLimit(const mcp::http::sse::Event &event, std::size_t maxMessageSizeBytes) noexcept -> bool
{
  const std::size_t idBytes = event.id.has_value() ? event.id->size() : 0U;
  if (idBytes > maxMessageSizeBytes)
  {
    return true;
  }

  const std::size_t eventBytes = event.event.has_value() ? event.event->size() : 0U;
  if (eventBytes > maxMessageSizeBytes - idBytes)
  {
    return true;
  }

  return event.data.size() > maxMessageSizeBytes - idBytes - eventBytes;
}

static auto applyLastEventId(std::optional<std::string> &target, const std::optional<std::string> &eventId) -> void
{
  if (!eventId.has_value())
  {
    return;
  }

  if (eventId->empty())
  {
    target.reset();
  }
  else
  {
    target = eventId;
  }
}

static auto parseBoundedSseEvents(std::string_view payload, std::size_t maxMessageSizeBytes) -> std::vector<mcp::http::sse::Event>
{
  mcp::http::sse::EventStreamParser parser(sseParserLimit(maxMessageSizeBytes));
  parser.feed(payload);
  parser.finishAndFlush();
  return parser.takeEvents();
}

static auto parseSsePayload(std::string_view payload, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::size_t maxMessageSizeBytes) -> ParsedSsePayload
{
  ParsedSsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = parseBoundedSseEvents(payload, maxMessageSizeBytes);
  parsed.messages.reserve(events.size());

  for (const auto &event : events)
  {
    if (sseEventExceedsLimit(event, maxMessageSizeBytes))
    {
      throw std::runtime_error("SSE message exceeds configured max message size.");
    }

    if (event.id.has_value())
    {
      parsed.lastEventId = event.id;
    }

    if (event.retryMilliseconds.has_value())
    {
      parsed.retryMilliseconds = event.retryMilliseconds;
    }

    if (event.data.empty())
    {
      continue;
    }

    const jsonrpc::Message message = jsonrpc::parseMessage(event.data);
    if (awaitedRequestId.has_value())
    {
      const std::optional<jsonrpc::Response> response = asResponse(message);
      if (response.has_value() && responseMatchesRequestId(*response, *awaitedRequestId))
      {
        parsed.matchingResponse = response;
        continue;
      }
    }

    parsed.messages.push_back(message);
  }

  return parsed;
}

static auto parseLegacySsePayload(std::string_view payload, std::size_t maxMessageSizeBytes) -> ParsedLegacySsePayload
{
  ParsedLegacySsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = parseBoundedSseEvents(payload, maxMessageSizeBytes);
  parsed.messages.reserve(events.size());
  bool sawDispatchedEvent = false;

  for (const auto &event : events)
  {
    if (sseEventExceedsLimit(event, maxMessageSizeBytes))
    {
      throw std::runtime_error("Legacy SSE message exceeds configured max message size.");
    }

    if (event.id.has_value())
    {
      parsed.lastEventId = event.id;
    }

    if (event.retryMilliseconds.has_value())
    {
      parsed.retryMilliseconds = event.retryMilliseconds;
    }

    const std::string_view eventName = (event.event.has_value() && !event.event->empty()) ? std::string_view(*event.event) : std::string_view("message");
    if (eventName == "endpoint")
    {
      parsed.sawEndpointEvent = true;
      if (!sawDispatchedEvent)
      {
        parsed.firstEventWasEndpoint = true;
      }
      sawDispatchedEvent = true;

      if (!parsed.endpoint.has_value())
      {
        parsed.endpoint = std::string(detail::trimAsciiWhitespace(event.data));
      }

      continue;
    }

    if (!event.event.has_value() && event.data.empty())
    {
      continue;
    }

    sawDispatchedEvent = true;
    if (eventName != "message" || event.data.empty())
    {
      continue;
    }

    parsed.messages.push_back(jsonrpc::parseMessage(event.data));
  }

  return parsed;
}

using AsyncRequestExecutor = detail::StreamableHttpClientAccess::AsyncRequestExecutor;
using LiveSink = detail::StreamableHttpClientAccess::LiveSink;
using Origin = detail::StreamableHttpClientAccess::Origin;
using ExchangeCompletion = ::mcp::detail::Completion<ServerResponse>;
using ResponseHandler = std::function<void(ServerResponse)>;

static auto describeFailure(const std::exception_ptr &failure) -> std::string
{
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const std::exception &error)
  {
    return error.what();
  }
  catch (...)
  {
    return "unknown exception";
  }
}

/// Rethrows @p failure so that the object the caller's catch frame binds is a fresh one for
/// the types this dispatch lists: the operation that stored @p failure can end on a thread of
/// a runtime while the caller copies the object it catches, and handing over the stored
/// object itself lets the caller read what a worker thread frees. The caller's own copy of
/// @p failure keeps the stored object alive through the dispatch below. The listed types -
/// the SDK's own error types, transport::http::HttpStatusError and the common std subtypes -
/// reach the caller as fresh copies of themselves, matched by exact type only: a type derived
/// from a listed one (the application's own provider error, say) is not one of them and is
/// handed over as it is, so its dynamic type reaches the caller; every type not listed crosses
/// as it is for the same reason. The residual window those hand-overs keep - the caller binds
/// an object the settling thread may free - is the limitation the client-layer handover
/// documents, and this dispatch keeps the two symmetric.
[[noreturn]] static auto rethrowForCaller(const std::exception_ptr &failure) -> void
{
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const auth::EnterpriseAuthorizationError &error)
  {
    if (typeid(error) == typeid(auth::EnterpriseAuthorizationError))
    {
      throw auth::EnterpriseAuthorizationError(error);
    }
    throw;
  }
  catch (const auth::OAuthTokenEndpointError &error)
  {
    if (typeid(error) == typeid(auth::OAuthTokenEndpointError))
    {
      throw auth::OAuthTokenEndpointError(error);
    }
    throw;
  }
  catch (const auth::OAuthClientError &error)
  {
    if (typeid(error) == typeid(auth::OAuthClientError))
    {
      throw auth::OAuthClientError(error);
    }
    throw;
  }
  catch (const auth::AuthorizationDiscoveryError &error)
  {
    if (typeid(error) == typeid(auth::AuthorizationDiscoveryError))
    {
      throw auth::AuthorizationDiscoveryError(error);
    }
    throw;
  }
  catch (const auth::ClientRegistrationError &error)
  {
    if (typeid(error) == typeid(auth::ClientRegistrationError))
    {
      throw auth::ClientRegistrationError(error);
    }
    throw;
  }
  catch (const auth::LoopbackReceiverError &error)
  {
    if (typeid(error) == typeid(auth::LoopbackReceiverError))
    {
      throw auth::LoopbackReceiverError(error);
    }
    throw;
  }
  catch (const HttpStatusError &error)
  {
    if (typeid(error) == typeid(HttpStatusError))
    {
      throw HttpStatusError(error);
    }
    throw;
  }
  catch (const std::invalid_argument &error)
  {
    if (typeid(error) == typeid(std::invalid_argument))
    {
      throw std::invalid_argument(error);
    }
    throw;
  }
  catch (const std::logic_error &error)
  {
    if (typeid(error) == typeid(std::logic_error))
    {
      throw std::logic_error(error);
    }
    throw;
  }
  catch (const std::system_error &error)
  {
    if (typeid(error) == typeid(std::system_error))
    {
      throw std::system_error(error);
    }
    throw;
  }
  catch (const std::runtime_error &error)
  {
    if (typeid(error) == typeid(std::runtime_error))
    {
      throw std::runtime_error(error);
    }
    throw;
  }
  catch (...)
  {
    // Not listed: handed over as it is, so its dynamic type reaches the caller.
    throw;
  }
}

/// The turn of pieces of work of one client that must not overlap: the calls of a
/// RequestExecutor under `serializeExecutorCalls`, and the sends of the legacy HTTP+SSE
/// fallback. These rules keep it from stalling. Work takes the turn when it runs, on the thread
/// it runs on, and needs no other thread of a runtime until it gives the turn up: the turn is
/// never held by work that waits for a thread. Work whose thread waits for the turn (a call
/// of the synchronous API) is called whenever the turn is free, whoever else waits: it is never
/// kept waiting by work that waits for a thread of a runtime. It is also called when it may
/// have been cancelled (recallThreads()), so it ends then instead of waiting on. Such work
/// never waits for a turn that its own thread has (isHeldByCallingThread()). Work without a
/// thread waits in the order of asking and is called one at a time; one that is called and is
/// let go of instead (a runtime that was shut down) does not leave the others waiting.
class TurnTaking final : public std::enable_shared_from_this<TurnTaking>
{
public:
  /// The turn. It is given up when the last copy goes.
  using Turn = std::shared_ptr<void>;
  /// What work without a thread holds from the moment it was called back until it has the turn
  /// or waits again. While one is held no other work without a thread is called back.
  using Wake = std::shared_ptr<void>;
  using Waiter = std::function<void(Wake)>;
  using ThreadWaiter = std::function<void()>;

  /// The turn when it is free, else null. Only for work that runs and that keeps its thread
  /// while it has the turn.
  [[nodiscard]] auto tryTake() -> Turn
  {
    {
      const std::scoped_lock lock(mutex_);
      if (taken_)
      {
        return nullptr;
      }
      taken_ = true;
    }
    return token(Kind::kTurn);
  }

  /// For work that has no thread while it waits. Calls @p waiter once the turn is free and
  /// those that waited before it were called: at once on the calling thread, or on the thread
  /// that gives the turn up. @p waiter must not block: it hands the work to a thread, where the
  /// work asks for the turn again. @p again says that it was called back before and found the
  /// turn taken: it keeps its place.
  auto wait(Waiter waiter, bool again = false) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (again)
      {
        waiting_.push_front(std::move(waiter));
      }
      else
      {
        waiting_.push_back(std::move(waiter));
      }
    }
    pump();
  }

  /// For work whose thread waits for the turn. Calls @p waiter once, the next time the turn is
  /// free, together with every other such waiter: at once on the calling thread, or on the
  /// thread that gives the turn up. @p waiter must not block: it makes its thread ask for the
  /// turn again.
  auto waitWithThread(ThreadWaiter waiter) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      withThread_.push_back(std::move(waiter));
    }
    pump();
  }

  /// Calls every waiter that has a thread now, also while the turn is taken: one whose work
  /// was cancelled meanwhile ends it, the others wait again.
  auto recallThreads() noexcept -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      recall_ = true;
    }
    pump();
  }

  /// To be held by work that has the turn @p turn, on the thread it runs on, for as long as it
  /// has it. Nothing when @p turn is null.
  [[nodiscard]] auto enterHolding(const Turn &turn) -> std::optional<::mcp::detail::AsyncScope::Invocation>
  {
    if (turn == nullptr)
    {
      return std::nullopt;
    }
    return holding_.tryEnter();
  }

  /// True when the calling thread is inside the work that has the turn: a call that it makes
  /// and that waits on this thread for the turn would wait for itself.
  [[nodiscard]] auto isHeldByCallingThread() const noexcept -> bool { return holding_.isCurrentThreadActive(); }

private:
  enum class Kind : std::uint8_t
  {
    kTurn,
    kWake,
  };

  struct Token
  {
    Token(std::shared_ptr<TurnTaking> ownerIn, Kind kindIn) noexcept
      : owner(std::move(ownerIn))
      , kind(kindIn)
    {
    }
    ~Token() { owner->gone(kind); }

    Token(const Token &) = delete;
    auto operator=(const Token &) -> Token & = delete;
    Token(Token &&) = delete;
    auto operator=(Token &&) -> Token & = delete;

    std::shared_ptr<TurnTaking> owner;
    Kind kind;
  };

  /// The token of a flag that has just been set; the flag is cleared again when there is no
  /// memory for the token.
  auto token(Kind kind) -> std::shared_ptr<void>
  {
    try
    {
      return std::make_shared<Token>(shared_from_this(), kind);
    }
    catch (...)
    {
      gone(kind);
      throw;
    }
  }

  auto gone(Kind kind) noexcept -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      (kind == Kind::kTurn ? taken_ : waking_) = false;
    }
    pump();
  }

  /// While the turn is free: calls every waiter that has a thread, and the waiter without one
  /// that has waited longest unless one that was called is still on its way. After
  /// recallThreads() the waiters that have a thread are called although the turn is taken. One
  /// thread at a time runs the loop, and a call that comes while it runs makes it go round
  /// again: waiters that are let go of one after the other, each in the call of the one
  /// before, do not nest.
  auto pump() noexcept -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (pumping_)
      {
        repump_ = true;
        return;
      }
      pumping_ = true;
    }

    for (;;)
    {
      std::deque<ThreadWaiter> threads;
      Waiter next;
      {
        const std::scoped_lock lock(mutex_);
        if (!taken_ || recall_)
        {
          threads.swap(withThread_);
        }
        recall_ = false;
        if (!taken_ && !waking_ && !waiting_.empty())
        {
          next = std::move(waiting_.front());
          waiting_.pop_front();
          waking_ = true;
        }
        if (threads.empty() && !next && !repump_)
        {
          pumping_ = false;
          return;
        }
        repump_ = false;
      }

      for (const ThreadWaiter &waiter : threads)
      {
        try
        {
          waiter();
        }
        catch (...)  // NOLINT(bugprone-empty-catch)
        {
          // A waiter ends its own work when it cannot go on.
        }
      }

      if (next)
      {
        try
        {
          Wake wake;
          try
          {
            wake = std::make_shared<Token>(shared_from_this(), Kind::kWake);
          }
          catch (...)
          {
            // No memory for the token: this waiter is let go of, and the loop goes round again.
            const std::scoped_lock lock(mutex_);
            waking_ = false;
            throw;
          }
          next(std::move(wake));
        }
        catch (...)  // NOLINT(bugprone-empty-catch)
        {
          // The waiter is gone, and so is what it was called with: the loop goes round again.
        }
      }
    }
  }

  /// Guards the members below. Nothing is called under it.
  std::mutex mutex_;
  std::deque<Waiter> waiting_;
  std::deque<ThreadWaiter> withThread_;
  bool taken_ = false;
  bool waking_ = false;
  bool pumping_ = false;
  bool repump_ = false;
  bool recall_ = false;
  /// Holds a frame of the thread that has the turn (enterHolding()).
  ::mcp::detail::AsyncScope holding_;
};

/// Who drives an operation of the client: the thread that waits in one of the client's public
/// methods (CallerDriver), or a runtime (RuntimeDriver).
class OperationDriver
{
public:
  OperationDriver() = default;
  virtual ~OperationDriver() = default;
  OperationDriver(const OperationDriver &) = delete;
  auto operator=(const OperationDriver &) -> OperationDriver & = delete;
  OperationDriver(OperationDriver &&) = delete;
  auto operator=(OperationDriver &&) -> OperationDriver & = delete;

  /// Runs @p work where the application's code may run and a thread may block.
  virtual auto user(std::function<void()> work) -> void = 0;

  /// Continues the operation with @p work once an exchange has ended.
  virtual auto resume(std::function<void()> work) -> void = 0;

  /// Whether a thread waits for the operation and runs what user() and resume() are given.
  [[nodiscard]] virtual auto hasThread() const noexcept -> bool = 0;

  /// Lets @p delay pass, or less when @p cancellation is cancelled; @p next gets false when it was.
  virtual auto wait(std::chrono::milliseconds delay, std::shared_ptr<RequestCancellation> cancellation, std::function<void(bool)> next) -> void
  {
    user([delay, cancellation = std::move(cancellation), next = std::move(next)]() -> void { next(!cancellation->waitFor(delay)); });
  }

  /// Hands what @p live delivers to @p onBytes until that returns true or the stream has
  /// ended, then calls @p onEnd with whether it returned true.
  virtual auto readLive(std::shared_ptr<SseStreamSource> live, std::function<bool(std::string_view)> onBytes, std::function<void(bool)> onEnd) -> void
  {
    user(
      [live = std::move(live), onBytes = std::move(onBytes), onEnd = std::move(onEnd)]() -> void
      {
        for (;;)
        {
          const std::optional<std::string> bytes = live->read(kLiveStreamReadWait);
          if (!bytes.has_value())
          {
            onEnd(false);
            return;
          }

          if (onBytes(*bytes))
          {
            onEnd(true);
            return;
          }
        }
      });
  }
};

/// The thread that waits for the operation runs all of it that is not an exchange in flight.
class CallerDriver final : public OperationDriver
{
public:
  using Runner = std::function<void(std::function<void()>)>;

  explicit CallerDriver(Runner run)
    : run_(std::move(run))
  {
  }

  auto user(std::function<void()> work) -> void override { run_(std::move(work)); }
  auto resume(std::function<void()> work) -> void override { run_(std::move(work)); }
  [[nodiscard]] auto hasThread() const noexcept -> bool override { return true; }

private:
  Runner run_;
};

/// Nothing waits for the operation: it continues on the thread that ends an exchange, the
/// application's code runs on the blocking executor, and waits are timers.
class RuntimeDriver final : public OperationDriver
{
public:
  using Strand = boost::asio::strand<boost::asio::any_io_executor>;

  explicit RuntimeDriver(std::shared_ptr<runtime::Runtime> runtime)
    : runtime_(std::move(runtime))
  {
  }

  auto user(std::function<void()> work) -> void override { boost::asio::post(runtime_->blockingExecutor(), std::move(work)); }
  auto resume(std::function<void()> work) -> void override { work(); }
  [[nodiscard]] auto hasThread() const noexcept -> bool override { return false; }

  auto wait(std::chrono::milliseconds delay, std::shared_ptr<RequestCancellation> cancellation, std::function<void(bool)> next) -> void override
  {
    const Strand strand = boost::asio::make_strand(runtime_->ioExecutor());
    const auto timer = std::make_shared<boost::asio::steady_timer>(strand);

    // The hook is set before the wait can end: whatever `next` starts sets its own hook later.
    cancellation->setHook([timer, strand]() -> void { boost::asio::post(strand, [timer]() -> void { cancelTimer(*timer); }); });
    boost::asio::post(strand,
                      [timer, delay, cancellation = std::move(cancellation), next = std::move(next)]() mutable -> void
                      {
                        if (cancellation->isCancelled())
                        {
                          cancellation->clearHook();
                          next(false);
                          return;
                        }

                        timer->expires_after(delay);
                        timer->async_wait(
                          [timer, cancellation = std::move(cancellation), next = std::move(next)](const boost::system::error_code &) -> void
                          {
                            cancellation->clearHook();
                            next(!cancellation->isCancelled());
                          });
                      });
  }

  auto readLive(std::shared_ptr<SseStreamSource> live, std::function<bool(std::string_view)> onBytes, std::function<void(bool)> onEnd) -> void override
  {
    const auto read = std::make_shared<LiveRead>(boost::asio::make_strand(runtime_->ioExecutor()));
    read->live = std::move(live);
    read->onBytes = std::move(onBytes);
    read->onEnd = std::move(onEnd);

    // The stream holds the read until the read has ended, which it does once the stream is closed.
    read->live->setAvailabilityCallback([read]() -> void { boost::asio::post(read->strand, [read]() -> void { read->drain(); }); });
    boost::asio::post(read->strand, [read]() -> void { read->drain(); });
  }

private:
  static auto cancelTimer(boost::asio::steady_timer &timer) noexcept -> void
  {
    try
    {
      timer.cancel();
    }
    catch (...)
    {
      // The wait then ends when its delay has passed.
    }
  }

  /// One live stream being read; everything here runs on `strand`.
  struct LiveRead
  {
    explicit LiveRead(Strand strandIn)
      : strand(std::move(strandIn))
    {
    }

    auto drain() -> void
    {
      while (!ended)
      {
        const std::optional<std::string> bytes = live->read(std::chrono::milliseconds {0});
        if (!bytes.has_value())
        {
          end(/*stopped=*/false);
          return;
        }

        if (bytes->empty())
        {
          return;  // the stream calls back when it has more
        }

        if (onBytes(*bytes))
        {
          end(/*stopped=*/true);
        }
      }
    }

    auto end(bool stopped) -> void
    {
      ended = true;
      live->setAvailabilityCallback({});
      onBytes = nullptr;
      const std::function<void(bool)> done = std::move(onEnd);
      done(stopped);
    }

    Strand strand;
    std::shared_ptr<SseStreamSource> live;
    std::function<bool(std::string_view)> onBytes;
    std::function<void(bool)> onEnd;
    bool ended = false;
  };

  std::shared_ptr<runtime::Runtime> runtime_;
};

struct StreamableHttpClient::Impl : std::enable_shared_from_this<StreamableHttpClient::Impl>
{
  struct SseState
  {
    std::optional<std::string> lastEventId;
    std::uint32_t retryMilliseconds = 1000;
    bool active = false;
    std::uint64_t closeGeneration = 0;
  };

  struct LegacyState
  {
    std::string postPath;
    std::string ssePath;
    std::optional<std::string> lastEventId;
    std::uint32_t retryMilliseconds = 1000;
    std::vector<jsonrpc::Message> bufferedMessages;
  };

  /// Guards the state of the listen stream and the entries of the operations in flight. The
  /// only lock taken under it is the one of `options.headerState`; no application code runs
  /// under it and no completion is delivered.
  mutable std::mutex mutex;

  Impl(StreamableHttpClientOptions options, RequestExecutor requestExecutor, AsyncRequestExecutor asyncExecutor, std::shared_ptr<runtime::Runtime> runtime)
    : options(std::move(options))
    , requestExecutor(std::move(requestExecutor))
    , asyncExecutor(std::move(asyncExecutor))
    , runtime(std::move(runtime))
  {
    if (!this->requestExecutor && !this->asyncExecutor)
    {
      throw std::invalid_argument("StreamableHttpClient requires a request executor.");
    }

    if (this->options.endpointUrl.empty())
    {
      throw std::invalid_argument("StreamableHttpClientOptions.endpointUrl must not be empty.");
    }

    if (this->options.defaultRetryMilliseconds == 0)
    {
      this->options.defaultRetryMilliseconds = kDefaultRetryMilliseconds;
    }

    if (this->options.limits.maxRetryDelayMilliseconds > 0)
    {
      this->options.defaultRetryMilliseconds = std::min(this->options.defaultRetryMilliseconds, this->options.limits.maxRetryDelayMilliseconds);
    }

    const bool buildDefaultLegacyFallback = MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK != 0;
    legacyFallbackEnabled = this->options.enableLegacyHttpSseFallback.value_or(buildDefaultLegacyFallback);
    if (legacyFallbackEnabled)
    {
      parsedBaseEndpoint = parseHttpEndpointUrl(this->options.endpointUrl);
      if (!parsedBaseEndpoint.has_value())
      {
        throw std::invalid_argument("Legacy HTTP+SSE fallback requires an absolute http(s) StreamableHttpClientOptions.endpointUrl.");
      }
    }
  }

  auto applyAuthorizationHeader(HeaderList &headers) const -> void
  {
    // With an access token provider the token is attached per exchange instead
    // (Operation::exchange), so the static token is not used.
    if (!options.accessTokenProvider && options.bearerToken.has_value() && !options.bearerToken->empty())
    {
      setHeader(headers, kHeaderAuthorization, "Bearer " + *options.bearerToken);
    }
  }

  auto applyCommonRequestHeaders(HeaderList &headers, bool isInitializeRequest) const -> void
  {
    options.headerState->replayToRequestHeaders(headers, isInitializeRequest);
    applyAuthorizationHeader(headers);
  }

  auto makePostRequest(const jsonrpc::Message &message) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kPost;
    request.path = endpointPathFromUrl(options.endpointUrl);
    request.body = jsonrpc::serializeMessage(message);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptJsonAndSse));
    setHeader(request.headers, kHeaderContentType, std::string(kJsonContentType));
    applyCommonRequestHeaders(request.headers, isInitializeRequest(message));
    applyModernRoutingHeaders(request.headers, message);
    return request;
  }

  // 2026-07-28 routing headers (SEP-2243). Emitted only when the negotiated
  // protocol version is the modern revision; legacy requests (no negotiated
  // version, or any pre-2026-07-28 version) keep their exact former header
  // set.
  auto applyModernRoutingHeaders(HeaderList &headers, const jsonrpc::Message &message) const -> void
  {
    const std::optional<std::string> negotiatedVersion = options.headerState->negotiatedProtocolVersion();
    if (!negotiatedVersion.has_value() || *negotiatedVersion != kModernProtocolVersion)
    {
      return;
    }

    const std::optional<std::string_view> method = requestMethodOf(message);
    if (!method.has_value())
    {
      return;
    }

    setHeader(headers, kHeaderMcpMethod, std::string(*method));

    if (requiresMcpNameHeader(*method))
    {
      const std::optional<const jsonrpc::JsonValue *> params = requestParamsOf(message);
      const char *fieldName = *method == "resources/read" ? "uri" : "name";
      if (params.has_value() && (*params)->is_object() && (*params)->contains(fieldName) && (**params)[fieldName].is_string())
      {
        const std::string bodyValue = (**params)[fieldName].as<std::string>();
        setHeader(headers, kHeaderMcpName, encodeMcpHeaderValue(bodyValue));
      }
    }

    if (options.headerAnnotationProvider)
    {
      const HeaderList parameterHeaders = options.headerAnnotationProvider(message);
      for (const Header &parameterHeader : parameterHeaders)
      {
        setHeader(headers, parameterHeader.name, parameterHeader.value);
      }
    }
  }

  auto makeLegacyPostRequest(const jsonrpc::Message &message, std::string_view targetPath) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kPost;
    request.path = std::string(targetPath);
    request.body = jsonrpc::serializeMessage(message);

    setHeader(request.headers, kHeaderAccept, std::string(kJsonContentType));
    setHeader(request.headers, kHeaderContentType, std::string(kJsonContentType));
    applyAuthorizationHeader(request.headers);
    return request;
  }

  auto makeGetRequest(std::optional<std::string> lastEventId) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kGet;
    request.path = endpointPathFromUrl(options.endpointUrl);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptSseOnly));
    if (lastEventId.has_value() && !lastEventId->empty())
    {
      setHeader(request.headers, kHeaderLastEventId, std::move(*lastEventId));
    }

    applyCommonRequestHeaders(request.headers, /*isInitializeRequest=*/false);
    return request;
  }

  auto makeLegacyGetRequest(const LegacyState &state) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kGet;
    request.path = state.ssePath;

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptSseOnly));
    if (state.lastEventId.has_value() && !state.lastEventId->empty())
    {
      setHeader(request.headers, kHeaderLastEventId, *state.lastEventId);
    }

    applyAuthorizationHeader(request.headers);
    return request;
  }

  auto makeDeleteRequest() const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kDelete;
    request.path = endpointPathFromUrl(options.endpointUrl);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptJsonAndSse));
    applyCommonRequestHeaders(request.headers, /*isInitializeRequest=*/false);
    return request;
  }

  auto resolveLegacyPath(std::string_view configuredValue, std::string_view fallbackPath) const -> std::string
  {
    const std::string_view trimmed = detail::trimAsciiWhitespace(configuredValue);
    if (trimmed.empty())
    {
      return normalizeRequestTarget(fallbackPath);
    }

    if (trimmed.front() == '/' || trimmed.front() == '?')
    {
      return normalizeRequestTarget(trimmed);
    }

    const auto absolute = parseHttpEndpointUrl(trimmed);
    if (!absolute.has_value())
    {
      throw std::runtime_error("Legacy endpoint path must be an absolute path or same-origin absolute URL.");
    }

    if (!parsedBaseEndpoint.has_value() || !sameOrigin(*parsedBaseEndpoint, *absolute))
    {
      throw std::runtime_error("Legacy endpoint path must remain same-origin with the configured endpoint URL.");
    }

    return absolute->requestTarget;
  }

  auto captureSessionFromInitializeResponse(const jsonrpc::Message &requestMessage, const ServerResponse &response) const -> void
  {
    if (!isInitializeRequest(requestMessage) || response.statusCode >= kStatusBadRequest)
    {
      return;
    }

    const auto sessionHeader = getHeader(response.headers, kHeaderMcpSessionId);
    const std::optional<std::string_view> sessionView = sessionHeader.has_value() ? std::optional<std::string_view>(*sessionHeader) : std::nullopt;

    const auto protocolVersionHeader = getHeader(response.headers, kHeaderMcpProtocolVersion);
    const std::string_view protocolVersion = protocolVersionHeader.has_value() ? std::string_view(*protocolVersionHeader) : std::string_view {};

    if (!options.headerState->captureFromInitializeResponse(sessionView, protocolVersion))
    {
      throw std::runtime_error("Initialize response contained an invalid MCP-Session-Id or MCP-Protocol-Version.");
    }
  }

  /// Starts an operation with the calling thread as its driver, and waits there for its outcome.
  template<typename Result, typename Start>
  static auto runBlocking(const Start &start) -> Result
  {
    using Completion = ::mcp::detail::Completion<Result>;
    const auto caller = std::make_shared<detail::WaitingCaller<typename Completion::Result>>();
    start(std::make_shared<CallerDriver>([caller](std::function<void()> work) -> void { caller->run(std::move(work)); }),
          Completion(boost::asio::any_io_executor {}, [caller](typename Completion::Result result) -> void { caller->finish(std::move(result)); }));

    typename Completion::Result result = caller->wait();
    if (std::holds_alternative<Result>(result))
    {
      return std::get<Result>(std::move(result));
    }

    const typename Completion::Error &error = std::get<typename Completion::Error>(result);
    if (error.exception != nullptr)
    {
      // The caller frame holds its own copy of the stored pointer: the operation that
      // stored the exception can end on a thread of a runtime while the caller's catch
      // frame binds the object. rethrowForCaller() then throws a fresh object, created
      // on this thread, so the caller never binds the stored one.
      const std::exception_ptr failure = error.exception;
      rethrowForCaller(failure);
    }
    throw std::runtime_error(error.message);
  }

  /// One exchange, waited for on the calling thread: for the parts of the client that are
  /// blocking code (the legacy HTTP+SSE fallback and resumeResponseStream()).
  auto executeBlocking(const ServerRequest &request, const std::shared_ptr<auth::AccessTokenProvider> &tokenProvider) -> ServerResponse
  {
    return runBlocking<ServerResponse>(
      [self = shared_from_this(), &request, &tokenProvider](std::shared_ptr<OperationDriver> driver, ExchangeCompletion completion) -> void
      {
        const auto operation = std::make_shared<ExchangeOperation>(self, std::move(driver), tokenProvider, std::move(completion));
        operation->guarded([operation, &request]() -> void { operation->start(request); })();
      });
  }

  static auto attachProviderToken(HeaderList &headers, const std::optional<std::string> &token) -> void
  {
    headers.erase(std::remove_if(headers.begin(), headers.end(), [](const Header &header) -> bool { return detail::equalsIgnoreCaseAscii(header.name, kHeaderAuthorization); }),
                  headers.end());
    if (!token.has_value())
    {
      return;
    }

    const bool sendable = !token->empty()
      && std::all_of(token->begin(),
                     token->end(),
                     [](char character) -> bool
                     {
                       const auto octet = static_cast<unsigned char>(character);
                       return octet >= detail::kVisibleAsciiFirst && octet <= detail::kVisibleAsciiLast;
                     });
    if (!sendable)
    {
      throw std::runtime_error("AccessTokenProvider returned a token that cannot be sent as a bearer credential.");
    }

    headers.push_back(Header {std::string(kHeaderAuthorization), "Bearer " + *token});
  }

  auto waitForReconnect(std::uint32_t retryMilliseconds, const std::shared_ptr<RequestCancellation> &cancellation = nullptr) const -> bool
  {
    if (cancellation && cancellation->isCancelled())
    {
      return false;
    }

    if (options.waitBeforeReconnect)
    {
      const auto hookCall = hookCalls.tryEnter();
      if (cancellation && cancellation->isCancelled())
      {
        return false;
      }

      options.waitBeforeReconnect(retryMilliseconds);
      return !cancellation || !cancellation->isCancelled();
    }

    if (cancellation)
    {
      return !cancellation->waitFor(std::chrono::milliseconds(retryMilliseconds));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(retryMilliseconds));
    return true;
  }

  auto updateLegacyRetry(LegacyState &state, const std::optional<std::uint32_t> &retryMilliseconds) const -> void
  {
    const std::uint32_t retryCap = options.limits.maxRetryDelayMilliseconds;

    if (retryMilliseconds.has_value() && *retryMilliseconds > 0)
    {
      state.retryMilliseconds = retryCap > 0 ? std::min(*retryMilliseconds, retryCap) : *retryMilliseconds;
      return;
    }

    if (state.retryMilliseconds == 0)
    {
      state.retryMilliseconds = options.defaultRetryMilliseconds;
    }

    if (retryCap > 0)
    {
      state.retryMilliseconds = std::min(state.retryMilliseconds, retryCap);
    }
  }

  auto updateRetry(SseState &state, const std::optional<std::uint32_t> &retryMilliseconds) const -> void
  {
    const std::uint32_t retryCap = options.limits.maxRetryDelayMilliseconds;

    if (retryMilliseconds.has_value() && *retryMilliseconds > 0)
    {
      state.retryMilliseconds = retryCap > 0 ? std::min(*retryMilliseconds, retryCap) : *retryMilliseconds;
      return;
    }

    if (state.retryMilliseconds == 0)
    {
      state.retryMilliseconds = options.defaultRetryMilliseconds;
    }

    if (retryCap > 0)
    {
      state.retryMilliseconds = std::min(state.retryMilliseconds, retryCap);
    }
  }

  auto parseSseResponse(const ServerResponse &response, const std::optional<jsonrpc::RequestId> &awaitedRequestId, SseState &streamState) const -> ParsedSsePayload
  {
    if (response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "200");
    }

    const ResponseContentType contentType = responseContentType(response);
    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("Expected text/event-stream response while processing SSE stream.");
    }

    ParsedSsePayload parsed = parseSsePayload(response.body, awaitedRequestId, options.limits.maxMessageSizeBytes);
    applyLastEventId(streamState.lastEventId, parsed.lastEventId);
    updateRetry(streamState, parsed.retryMilliseconds);
    streamState.active = !response.sse.has_value() || !response.sse->terminateStream;
    return parsed;
  }

  auto parseLegacySseResponse(const ServerResponse &response, LegacyState &state) const -> ParsedLegacySsePayload
  {
    if (response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "200");
    }

    const ResponseContentType contentType = responseContentType(response);
    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("Expected text/event-stream response while using legacy HTTP+SSE fallback transport.");
    }

    ParsedLegacySsePayload parsed = parseLegacySsePayload(response.body, options.limits.maxMessageSizeBytes);
    applyLastEventId(state.lastEventId, parsed.lastEventId);
    updateLegacyRetry(state, parsed.retryMilliseconds);
    return parsed;
  }

  static auto appendMessagesAndCaptureResponse(StreamableHttpSendResult &result, std::vector<jsonrpc::Message> messages, const std::optional<jsonrpc::RequestId> &awaitedRequestId)
    -> void
  {
    for (auto &message : messages)
    {
      if (awaitedRequestId.has_value() && !result.response.has_value())
      {
        const std::optional<jsonrpc::Response> candidate = asResponse(message);
        if (candidate.has_value() && responseMatchesRequestId(*candidate, *awaitedRequestId))
        {
          result.response = *candidate;
          continue;
        }
      }

      result.messages.push_back(std::move(message));
    }
  }

  /// Runs in the turn of a legacy send (legacyTurn), on the thread that has it.
  auto beginLegacyFallback(const std::shared_ptr<auth::AccessTokenProvider> &tokenProvider, const std::shared_ptr<RequestCancellation> &cancellation) -> void
  {
    if (legacyState.has_value())
    {
      return;
    }

    LegacyState state;
    state.postPath = resolveLegacyPath(options.legacyFallbackPostPath, kLegacyDefaultPostPath);
    state.ssePath = resolveLegacyPath(options.legacyFallbackSsePath, kLegacyDefaultSsePath);
    state.retryMilliseconds = options.defaultRetryMilliseconds;

    ServerRequest endpointRequest = makeLegacyGetRequest(state);
    endpointRequest.cancellation = cancellation;
    const ServerResponse eventsResponse = executeBlocking(endpointRequest, tokenProvider);
    ParsedLegacySsePayload parsed = parseLegacySseResponse(eventsResponse, state);
    if (!parsed.firstEventWasEndpoint)
    {
      throw std::runtime_error("Legacy fallback expected initial SSE endpoint event.");
    }

    if (parsed.endpoint.has_value())
    {
      state.postPath = resolveLegacyPath(*parsed.endpoint, state.postPath);
    }

    state.bufferedMessages = std::move(parsed.messages);
    legacyState = std::move(state);
    legacyActive.store(true, std::memory_order_release);
  }

  auto shouldAttemptLegacyFallback(const jsonrpc::Message &message, const ServerResponse &response) const -> bool
  {
    return legacyFallbackEnabled && !legacyActive.load(std::memory_order_acquire) && isInitializeRequest(message) && isLegacyFallbackStatus(response.statusCode);
  }

  static auto populateResponseStreamMetadata(StreamableHttpSendResult &result, const SseState &streamState) -> void
  {
    if (streamState.lastEventId.has_value() && !streamState.lastEventId->empty())
    {
      result.lastEventId = streamState.lastEventId;
    }
    else
    {
      result.lastEventId.reset();
    }
    result.responseStreamOpen = streamState.active;
  }

  /// One-shot GET resume of a request-scoped POST SSE stream. Never touches listenState.
  auto resumeResponseStreamOnce(std::string lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::uint32_t retryMilliseconds) -> StreamableHttpSendResult
  {
    LiveStreamLease resumeLease(*this, awaitedRequestId);
    if (resumeLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    SseState streamState;
    streamState.lastEventId = std::move(lastEventId);
    streamState.retryMilliseconds = retryMilliseconds == 0 ? options.defaultRetryMilliseconds : retryMilliseconds;
    streamState.active = true;

    if (!waitForReconnect(streamState.retryMilliseconds, resumeLease.cancellation()) || resumeLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    ServerRequest resumeRequest = makeGetRequest(streamState.lastEventId);
    resumeRequest.cancellation = resumeLease.cancellation();
    ServerResponse resumed;
    try
    {
      resumed = executeBlocking(resumeRequest, options.accessTokenProvider);
    }
    catch (...)
    {
      if (resumeLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      throw;
    }

    StreamableHttpSendResult result;
    result.statusCode = resumed.statusCode;

    if (resumed.statusCode == kStatusNotFound)
    {
      result.responseStreamOpen = false;
      resumeLease.markCompleted();
      return result;
    }

    ParsedSsePayload parsed = parseSseResponse(resumed, awaitedRequestId, streamState);
    result.messages = std::move(parsed.messages);
    if (parsed.matchingResponse.has_value())
    {
      result.response = std::move(parsed.matchingResponse);
    }
    populateResponseStreamMetadata(result, streamState);
    resumeLease.markCompleted();
    return result;
  }

  /// Runs in the turn of a legacy send (legacyTurn), on the thread that has it.
  auto waitForLegacyResponse(const jsonrpc::RequestId &requestId,
                             StreamableHttpSendResult &result,
                             const std::shared_ptr<auth::AccessTokenProvider> &tokenProvider,
                             const std::shared_ptr<RequestCancellation> &cancellation) -> void
  {
    if (!legacyState.has_value())
    {
      throw std::runtime_error("Legacy fallback state was not initialized.");
    }

    LegacyState &state = legacyState.value();
    const std::uint32_t maxAttempts = options.limits.maxRetryAttempts;
    for (std::uint32_t attempt = 0; attempt < maxAttempts; ++attempt)
    {
      if (cancellation && cancellation->isCancelled())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      if (attempt > 0 && !waitForReconnect(state.retryMilliseconds, cancellation))
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      ServerRequest legacyGetRequest = makeLegacyGetRequest(state);
      legacyGetRequest.cancellation = cancellation;
      ServerResponse eventsResponse;
      try
      {
        eventsResponse = executeBlocking(legacyGetRequest, tokenProvider);
      }
      catch (...)
      {
        if (cancellation && cancellation->isCancelled())
        {
          throw std::runtime_error(std::string(kSseStreamTerminatedError));
        }
        throw;
      }
      result.statusCode = eventsResponse.statusCode;

      ParsedLegacySsePayload parsed = parseLegacySseResponse(eventsResponse, state);
      if (parsed.endpoint.has_value())
      {
        state.postPath = resolveLegacyPath(*parsed.endpoint, state.postPath);
      }

      appendMessagesAndCaptureResponse(result, std::move(parsed.messages), requestId);
      if (result.response.has_value())
      {
        return;
      }
    }

    throw std::runtime_error("Exceeded configured legacy SSE retry attempts without receiving a matching JSON-RPC response.");
  }

  /// Runs in the turn of a legacy send (legacyTurn), on the thread that has it.
  // NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex legacy protocol handling
  auto sendLegacy(const jsonrpc::Message &message, const std::shared_ptr<auth::AccessTokenProvider> &tokenProvider, const std::shared_ptr<RequestCancellation> &cancellation)
    -> StreamableHttpSendResult
  {
    if (!legacyState.has_value())
    {
      throw std::runtime_error("Legacy HTTP+SSE fallback is not initialized.");
    }

    LegacyState &legacy = legacyState.value();

    StreamableHttpSendResult result;
    const std::optional<jsonrpc::RequestId> awaitedRequestId = isRequestMessage(message) ? std::optional<jsonrpc::RequestId>(std::get<jsonrpc::Request>(message).id) : std::nullopt;

    appendMessagesAndCaptureResponse(result, std::move(legacy.bufferedMessages), awaitedRequestId);
    legacy.bufferedMessages.clear();

    if (awaitedRequestId.has_value() && result.response.has_value())
    {
      result.statusCode = kStatusOk;
      return result;
    }

    ServerRequest legacyPostRequest = makeLegacyPostRequest(message, legacy.postPath);
    legacyPostRequest.cancellation = cancellation;
    const ServerResponse response = executeBlocking(legacyPostRequest, tokenProvider);
    captureSessionFromInitializeResponse(message, response);
    result.statusCode = response.statusCode;
    if (isNotificationOrResponse(message))
    {
      if (response.statusCode != kStatusAccepted && response.statusCode != kStatusOk)
      {
        throw unexpectedStatus(response, "202 or 200");
      }

      if (response.statusCode == kStatusOk && responseContentType(response) == ResponseContentType::kSse)
      {
        ParsedLegacySsePayload parsed = parseLegacySseResponse(response, legacy);
        if (parsed.endpoint.has_value())
        {
          legacy.postPath = resolveLegacyPath(*parsed.endpoint, legacy.postPath);
        }

        appendMessagesAndCaptureResponse(result, std::move(parsed.messages), std::nullopt);
      }

      return result;
    }

    if (!isRequestMessage(message))
    {
      throw std::runtime_error("Unsupported JSON-RPC message kind for legacy HTTP+SSE send.");
    }

    const auto requestId = std::get<jsonrpc::Request>(message).id;
    if (response.statusCode != kStatusAccepted && response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "202 or 200");
    }

    if (response.statusCode == kStatusOk)
    {
      const ResponseContentType contentType = responseContentType(response);
      if (contentType == ResponseContentType::kJson)
      {
        if (response.body.size() > options.limits.maxMessageSizeBytes)
        {
          throw std::runtime_error("JSON response exceeds configured max message size.");
        }

        const jsonrpc::Message bodyMessage = jsonrpc::parseMessage(response.body);
        const std::optional<jsonrpc::Response> parsedResponse = asResponse(bodyMessage);
        if (!parsedResponse.has_value())
        {
          throw std::runtime_error("application/json response did not contain a JSON-RPC response object.");
        }

        result.response = parsedResponse;
        return result;
      }

      if (contentType == ResponseContentType::kSse)
      {
        ParsedLegacySsePayload parsed = parseLegacySseResponse(response, legacy);
        if (parsed.endpoint.has_value())
        {
          legacy.postPath = resolveLegacyPath(*parsed.endpoint, legacy.postPath);
        }

        appendMessagesAndCaptureResponse(result, std::move(parsed.messages), requestId);
        if (result.response.has_value())
        {
          return result;
        }
      }
      else if (!response.body.empty())
      {
        throw std::runtime_error("Legacy HTTP+SSE request response used an unsupported content type.");
      }
    }

    waitForLegacyResponse(requestId, result, tokenProvider, cancellation);
    return result;
  }

  /// One send() call's entry among the live response streams that
  /// closeLiveStreams() and closeRequestStream() end. It is registered before
  /// the request is issued, so a close that comes first still ends the
  /// stream the response opens.
  struct LiveStreamEntry
  {
    std::uint64_t key = 0;
    std::optional<jsonrpc::RequestId> requestId;
    std::shared_ptr<RequestCancellation> cancellation;
    std::shared_ptr<SseStreamSource> source;
    bool closeRequested = false;
    /// The response of the request is a stream that stays open (expectsLongLivedResponse()).
    bool longLived = false;
  };

  /// Keeps a send()/listen() call's entry registered while it executes and
  /// reads any live response stream, aborts the in-flight HTTP exchange or
  /// closes the live stream on cancel/stop, and records completed request ids
  /// so late closeRequestStream() calls do not poison reused ids.
  class LiveStreamLease
  {
  public:
    LiveStreamLease(Impl &impl, std::optional<jsonrpc::RequestId> requestId, bool longLived = false, const Origin &origin = nullptr)
      : impl_(&impl)
      , requestId_(std::move(requestId))
      , cancellation_(std::make_shared<RequestCancellation>())
      , key_(impl.registerLiveStream(requestId_, cancellation_, longLived, origin))
    {
    }

    ~LiveStreamLease()
    {
      try
      {
        std::shared_ptr<SseStreamSource> detachedSource;
        std::shared_ptr<RequestCancellation> detachedCancellation;
        {
          const std::scoped_lock lock(impl_->mutex);
          std::vector<LiveStreamEntry> &entries = impl_->liveStreams;
          for (auto it = entries.begin(); it != entries.end(); ++it)
          {
            if (it->key == key_)
            {
              detachedSource = std::move(it->source);
              detachedCancellation = std::move(it->cancellation);
              entries.erase(it);
              break;
            }
          }

          if (completed_ && requestId_.has_value())
          {
            impl_->recordRecentlyCompletedLocked(*requestId_);
          }
        }

        if (source_)
        {
          source_->close();
        }
      }
      catch (...)
      {
        // Destructors must not throw; the source still closes when released.
      }
    }

    LiveStreamLease(const LiveStreamLease &) = delete;
    LiveStreamLease(LiveStreamLease &&) = delete;
    auto operator=(const LiveStreamLease &) -> LiveStreamLease & = delete;
    auto operator=(LiveStreamLease &&) -> LiveStreamLease & = delete;

    /// Attaches the live stream the response opened, if any. A close that
    /// was requested before it arrived closes it at once.
    auto attach(std::shared_ptr<SseStreamSource> source) -> void
    {
      if (!source)
      {
        return;
      }

      bool closeRequested = false;
      {
        const std::scoped_lock lock(impl_->mutex);
        for (LiveStreamEntry &entry : impl_->liveStreams)
        {
          if (entry.key == key_)
          {
            entry.source = source;
            closeRequested = entry.closeRequested;
            break;
          }
        }
      }

      source_ = std::move(source);
      if (closeRequested)
      {
        source_->close();
      }
    }

    [[nodiscard]] auto source() const noexcept -> const std::shared_ptr<SseStreamSource> & { return source_; }

    [[nodiscard]] auto cancellation() const noexcept -> const std::shared_ptr<RequestCancellation> & { return cancellation_; }

    [[nodiscard]] auto isCloseRequested() const -> bool
    {
      const std::scoped_lock lock(impl_->mutex);
      for (const LiveStreamEntry &entry : impl_->liveStreams)
      {
        if (entry.key == key_)
        {
          return entry.closeRequested;
        }
      }

      return false;
    }

    auto markCompleted() noexcept -> void { completed_ = true; }

  private:
    Impl *impl_;
    std::optional<jsonrpc::RequestId> requestId_;
    std::shared_ptr<RequestCancellation> cancellation_;
    std::uint64_t key_ = 0;
    std::shared_ptr<SseStreamSource> source_;
    bool completed_ = false;
  };

  auto recordRecentlyCompletedLocked(const jsonrpc::RequestId &requestId) -> void
  {
    const auto existing = std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), requestId);
    if (existing != recentlyCompletedRequestIds.end())
    {
      return;
    }

    recentlyCompletedRequestIds.push_back(requestId);
    if (recentlyCompletedRequestIds.size() > kMaxRecentlyCompletedRequestIds)
    {
      recentlyCompletedRequestIds.pop_front();
    }
  }

  /// Adds a send()/listen() call's entry (LiveStreamLease) and returns its key.
  /// If closeRequestStream() already arrived for @p requestId before registration,
  /// consumes that remembered id and marks the new entry closed at once. The same when
  /// @p origin says that whoever started the operation has stopped: its closeLiveStreams()
  /// may have come before this entry existed.
  auto registerLiveStream(std::optional<jsonrpc::RequestId> requestId, const std::shared_ptr<RequestCancellation> &cancellation, bool longLived, const Origin &origin)
    -> std::uint64_t
  {
    bool closeRequested = false;
    std::uint64_t key = 0;
    {
      const std::scoped_lock lock(mutex);
      if (requestId.has_value())
      {
        const auto completed = std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), *requestId);
        if (completed != recentlyCompletedRequestIds.end())
        {
          recentlyCompletedRequestIds.erase(completed);
        }

        if (!pendingClosedRequestIds.empty())
        {
          const auto pending = std::find(pendingClosedRequestIds.begin(), pendingClosedRequestIds.end(), *requestId);
          if (pending != pendingClosedRequestIds.end())
          {
            pendingClosedRequestIds.erase(pending);
            closeRequested = true;
          }
        }
      }
      // Read under the lock: a closeLiveStreams() that follows the stop of the origin finds
      // an entry that was added before the origin said so.
      if (origin != nullptr && origin->load(std::memory_order_acquire))
      {
        closeRequested = true;
      }

      key = ++nextLiveStreamKey;
      liveStreams.push_back(LiveStreamEntry {key, std::move(requestId), cancellation, nullptr, closeRequested, longLived});
    }

    if (closeRequested && cancellation)
    {
      cancellation->cancel();
    }

    return key;
  }

  static auto abortCollectedStreams(const std::vector<std::shared_ptr<RequestCancellation>> &cancellations, const std::vector<std::shared_ptr<SseStreamSource>> &sources) noexcept
    -> void
  {
    for (const std::shared_ptr<RequestCancellation> &cancellation : cancellations)
    {
      if (cancellation)
      {
        cancellation->cancel();
      }
    }

    for (const std::shared_ptr<SseStreamSource> &source : sources)
    {
      try
      {
        source->close();
      }
      catch (...)
      {
        // Keep closing the remaining streams.
      }
    }
  }

  /// To be called after operations were cancelled: those that wait for a turn with their
  /// thread end then (Operation::runInTurn()).
  auto recallTurnWaiters() const noexcept -> void
  {
    executorTurn->recallThreads();
    legacyTurn->recallThreads();
  }

  auto closeLiveStreams() noexcept -> void
  {
    listenCloseGeneration.fetch_add(1, std::memory_order_acq_rel);
    std::vector<std::shared_ptr<RequestCancellation>> cancellations;
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    try
    {
      const std::scoped_lock lock(mutex);
      for (LiveStreamEntry &entry : liveStreams)
      {
        entry.closeRequested = true;
        if (entry.cancellation)
        {
          cancellations.push_back(entry.cancellation);
        }
        if (entry.source)
        {
          sources.push_back(entry.source);
        }
      }

      pendingClosedRequestIds.clear();
      recentlyCompletedRequestIds.clear();
    }
    catch (...)
    {
      // Out of memory: still clear remembered ids and close everything collected.
      const std::scoped_lock lock(mutex);
      pendingClosedRequestIds.clear();
      recentlyCompletedRequestIds.clear();
    }

    abortCollectedStreams(cancellations, sources);
    recallTurnWaiters();
  }

  auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool
  {
    try
    {
      if (!isModernNegotiated())
      {
        return false;
      }
    }
    catch (...)
    {
      return false;
    }

    std::vector<std::shared_ptr<RequestCancellation>> cancellations;
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    bool matched = false;
    bool recentlyCompleted = false;
    bool recorded = false;
    try
    {
      const std::scoped_lock lock(mutex);
      for (LiveStreamEntry &entry : liveStreams)
      {
        if (entry.requestId == requestId)
        {
          matched = true;
          entry.closeRequested = true;
          if (entry.cancellation)
          {
            cancellations.push_back(entry.cancellation);
          }
          if (entry.source)
          {
            sources.push_back(entry.source);
          }
        }
      }

      if (!matched)
      {
        if (std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), requestId) != recentlyCompletedRequestIds.end())
        {
          recentlyCompleted = true;
        }
        else
        {
          const auto existing = std::find(pendingClosedRequestIds.begin(), pendingClosedRequestIds.end(), requestId);
          if (existing == pendingClosedRequestIds.end())
          {
            pendingClosedRequestIds.push_back(requestId);
            if (pendingClosedRequestIds.size() > kMaxPendingClosedRequestIds)
            {
              pendingClosedRequestIds.pop_front();
            }
          }
          recorded = true;
        }
      }
    }
    catch (...)
    {
      // Out of memory: anything already collected still closes below;
      // report false if an unregistered id could not be recorded.
    }

    abortCollectedStreams(cancellations, sources);
    recallTurnWaiters();
    return matched || recentlyCompleted || recorded;
  }

  /// 2026-07-28 "Transport-Specific Cancellation": on Streamable HTTP a request whose response
  /// stream stays open (`subscriptions/listen`) is cancelled by ending that stream, and no
  /// `notifications/cancelled` is expected. True when @p message is that notification for such
  /// a request of this client that is still in flight: its stream has then been ended, also one
  /// that its response has yet to open, and the notification is not to be posted. So whoever
  /// sends the notification through this client cancels the listen, also a sender that knows
  /// nothing of closeRequestStream(), and without waiting for an executor call that the listen
  /// is still inside of.
  [[nodiscard]] auto endsStreamOfCancelledRequest(const jsonrpc::Message &message) noexcept -> bool
  {
    std::vector<std::shared_ptr<RequestCancellation>> cancellations;
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    bool matched = false;
    try
    {
      const auto *notification = std::get_if<jsonrpc::Notification>(&message);
      if (notification == nullptr || notification->method != ::mcp::util::cancellation::kCancelledNotificationMethod || !isModernNegotiated())
      {
        return false;
      }
      const std::optional<::mcp::util::cancellation::CancelledNotification> cancelled = ::mcp::util::cancellation::parseCancelledNotification(*notification);
      if (!cancelled.has_value())
      {
        return false;
      }

      const std::scoped_lock lock(mutex);
      for (LiveStreamEntry &entry : liveStreams)
      {
        if (entry.longLived && entry.requestId == cancelled->requestId)
        {
          matched = true;
          entry.closeRequested = true;
          if (entry.cancellation)
          {
            cancellations.push_back(entry.cancellation);
          }
          if (entry.source)
          {
            sources.push_back(entry.source);
          }
        }
      }
    }
    catch (...)
    {
      // Out of memory: what was collected is still ended below.
    }

    abortCollectedStreams(cancellations, sources);
    recallTurnWaiters();
    return matched;
  }

  /// Modern `subscriptions/listen` answers with a stream that stays open for
  /// the subscription's lifetime: ask the executor to hand it over live.
  [[nodiscard]] auto expectsLongLivedResponse(const jsonrpc::Message &message) const -> bool
  {
    return std::holds_alternative<jsonrpc::Request>(message) && std::get<jsonrpc::Request>(message).method == kSubscriptionsListenMethod && isModernNegotiated();
  }

  [[nodiscard]] auto isModernNegotiated() const -> bool
  {
    const std::optional<std::string> negotiatedVersion = options.headerState->negotiatedProtocolVersion();
    return negotiatedVersion.has_value() && *negotiatedVersion == kModernProtocolVersion;
  }

  /// The JSON-RPC error response for `message` carried by an HTTP error
  /// status answering a 2026-07-28 request, if the body is exactly that.
  [[nodiscard]] auto modernErrorResponseFor(const jsonrpc::Message &message, const ServerResponse &response) const -> std::optional<jsonrpc::Response>
  {
    if (response.statusCode < kStatusBadRequest || !isRequestMessage(message) || !isModernNegotiated() || responseContentType(response) != ResponseContentType::kJson
        || response.body.size() > options.limits.maxMessageSizeBytes)
    {
      return std::nullopt;
    }

    jsonrpc::Message bodyMessage;
    try
    {
      bodyMessage = jsonrpc::parseMessage(response.body);
    }
    catch (const std::exception &)
    {
      return std::nullopt;
    }

    if (!std::holds_alternative<jsonrpc::ErrorResponse>(bodyMessage))
    {
      return std::nullopt;
    }

    jsonrpc::Response errorResponse {std::get<jsonrpc::ErrorResponse>(bodyMessage)};
    if (!responseMatchesRequestId(errorResponse, std::get<jsonrpc::Request>(message).id))
    {
      return std::nullopt;
    }

    return errorResponse;
  }

  static auto throwIfCancelled(const ServerRequest &request) -> void
  {
    if (request.cancellation && request.cancellation->isCancelled())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }
  }

  /// One operation in flight. Its steps run one after the other, each on the thread its driver
  /// or the executor gives it, and it ends once: with the first succeed() or fail().
  struct Operation : std::enable_shared_from_this<Operation>
  {
    Operation(std::shared_ptr<Impl> implIn, std::shared_ptr<OperationDriver> driverIn, std::shared_ptr<auth::AccessTokenProvider> tokenProviderIn)
      : impl(std::move(implIn))
      , driver(std::move(driverIn))
      , tokenProvider(std::move(tokenProviderIn))
    {
    }

    virtual ~Operation() = default;
    Operation(const Operation &) = delete;
    auto operator=(const Operation &) -> Operation & = delete;
    Operation(Operation &&) = delete;
    auto operator=(Operation &&) -> Operation & = delete;

    /// Ends the operation as failed, unless it has ended.
    virtual auto fail(std::exception_ptr failure) noexcept -> void = 0;

    /// True once the operation was cancelled, or its stream was closed on purpose.
    [[nodiscard]] auto isCancelled() const -> bool { return (cancellation != nullptr && cancellation->isCancelled()) || (lease != nullptr && lease->isCloseRequested()); }

    /// Whether an exchange that failed is reported as the stream-termination error.
    [[nodiscard]] virtual auto reportsFailedExchangeAsTerminated() const -> bool { return isCancelled(); }

    /// True for the one caller that gets to end the operation.
    [[nodiscard]] auto claimEnd() noexcept -> bool { return !ended.exchange(true, std::memory_order_acq_rel); }

    /// Whether closeLiveStreams() cancels this operation: only then its hook calls are
    /// counted in Impl::hookCalls, for whoever waits for them after closing.
    [[nodiscard]] virtual auto isEndedByClosingStreams() const -> bool { return true; }

    /// To be held while a hook of the application is called; the cancellation is checked after.
    [[nodiscard]] auto enterHookCall() const -> std::optional<::mcp::detail::AsyncScope::Invocation>
    {
      if (!isEndedByClosingStreams())
      {
        return std::nullopt;
      }
      return impl->hookCalls.tryEnter();
    }

    /// Work that runs with a turn, and gives it up when it lets go of what it is given.
    using TurnWork = std::function<void(TurnTaking::Turn)>;

    /// Runs @p work where this operation runs the application's code, with the turn of
    /// @p turns. The work asks for the turn when it has its thread, not before, and keeps the
    /// thread while it has the turn (see TurnTaking). When it finds the turn taken, work a
    /// runtime drives gives its thread back and is handed to one again when the turn is free;
    /// work whose caller's thread waits is handed to that thread again, also when the
    /// operation may have been cancelled: it then ends instead of waiting for the turn. A call
    /// whose thread waits and is the thread that has the turn fails. @p wake is what the work
    /// holds when it was called back.
    auto runInTurn(const std::shared_ptr<TurnTaking> &turns, const std::shared_ptr<TurnWork> &work, TurnTaking::Wake wake = nullptr) -> void
    {
      driver->user(
        [self = shared_from_this(), turns, work, wake = std::move(wake)]() mutable -> void
        {
          if (self->ended.load(std::memory_order_acquire))
          {
            return;
          }

          try
          {
            // Cancelled before it had the turn: the work is not run, and the wait is over.
            if (self->isCancelled())
            {
              self->failExchange(std::make_exception_ptr(std::runtime_error(std::string(kSseStreamTerminatedError))));
              return;
            }

            if (TurnTaking::Turn turn = turns->tryTake(); turn != nullptr)
            {
              wake.reset();
              (*work)(std::move(turn));
              return;
            }

            // Other work has the turn. This work comes again when that has given it up.
            if (self->driver->hasThread())
            {
              if (turns->isHeldByCallingThread())
              {
                throw std::runtime_error(
                  "The call was made from inside the call it would have to wait for: a RequestExecutor call under serializeExecutorCalls, or a "
                  "send of the legacy HTTP+SSE fallback.");
              }
              turns->waitWithThread([self, turns, work]() -> void { self->runInTurnAgain(turns, work, nullptr); });
              // A cancellation that came before the waiter was known did not call it.
              if (self->isCancelled())
              {
                turns->recallThreads();
              }
              return;
            }
            turns->wait([self, turns, work](TurnTaking::Wake woken) -> void { self->runInTurnAgain(turns, work, std::move(woken)); }, /*again=*/wake != nullptr);
          }
          catch (...)
          {
            self->fail(std::current_exception());
          }
        });
    }

    /// runInTurn() for a waiter of the turn, which must not throw.
    auto runInTurnAgain(const std::shared_ptr<TurnTaking> &turns, const std::shared_ptr<TurnWork> &work, TurnTaking::Wake wake) noexcept -> void
    {
      try
      {
        runInTurn(turns, work, std::move(wake));
      }
      catch (...)
      {
        fail(std::current_exception());
      }
    }

    /// @p step as a callable for a driver or an executor: it does nothing once the operation
    /// has ended, and what it throws ends the operation.
    template<typename Step>
    [[nodiscard]] auto guarded(Step step) -> std::function<void()>
    {
      return [self = shared_from_this(), step = std::move(step)]() mutable -> void
      {
        if (self->ended.load(std::memory_order_acquire))
        {
          return;
        }

        try
        {
          step();
        }
        catch (...)
        {
          self->fail(std::current_exception());
        }
      };
    }

    auto throwIfCloseRequested() const -> void
    {
      if (lease->isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
    }

    /// Ends the operation because its exchange failed.
    auto failExchange(const std::exception_ptr &failure) noexcept -> void
    {
      try
      {
        if (reportsFailedExchangeAsTerminated())
        {
          fail(std::make_exception_ptr(std::runtime_error(std::string(kSseStreamTerminatedError))));
          return;
        }
      }
      catch (...)
      {
        // Reported as it is, below.
      }
      fail(failure);
    }

    /// Continues with @p next and the response of an exchange.
    auto deliver(const ResponseHandler &next, ServerResponse response) -> void
    {
      driver->resume(guarded([next, response = std::move(response)]() mutable -> void { next(std::move(response)); }));
    }

    /// One HTTP exchange: the token provider's part, the executor, and the single retry after a
    /// 401. @p next gets the response; a failure ends the operation. Nothing may follow this
    /// call in the step that makes it: @p next may already be running on another thread.
    auto exchange(ServerRequest request, ResponseHandler next) -> void
    {
      const auto prepared = std::make_shared<ServerRequest>(std::move(request));
      if (!tokenProvider)
      {
        executeOnce(prepared, std::move(next));
        return;
      }

      // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move
      driver->user([self = shared_from_this(), prepared, next = std::move(next)]() -> void { self->authorizeAndExecute(prepared, next); });
    }

    // Bearer attachment through an AccessTokenProvider: the token is fetched per exchange,
    // outside the executor lock, and travels only in the Authorization header. An HTTP 401
    // is reported to the provider and the request is retried exactly once with the token it
    // returns next; a second 401 is the response of the exchange.
    auto authorizeAndExecute(const std::shared_ptr<ServerRequest> &authorized, const ResponseHandler &next) -> void
    {
      const auto token = std::make_shared<std::optional<std::string>>();
      try
      {
        const auto hookCall = enterHookCall();
        throwIfCancelled(*authorized);
        *token = tokenProvider->accessToken();
        attachProviderToken(authorized->headers, *token);
      }
      catch (...)
      {
        failExchange(std::current_exception());
        return;
      }

      executeOnce(
        authorized,
        [self = shared_from_this(), authorized, token, next](ServerResponse response) -> void
        {
          if (response.statusCode != kStatusUnauthorized)
          {
            next(std::move(response));
            return;
          }

          self->driver->user([self, authorized, token, next, rejected = std::move(response)]() -> void { self->reauthorizeAndExecute(authorized, *token, rejected, next); });
        });
    }

    auto reauthorizeAndExecute(const std::shared_ptr<ServerRequest> &authorized,
                               const std::optional<std::string> &rejectedToken,
                               const ServerResponse &rejected,
                               const ResponseHandler &next) -> void
    {
      bool renewed = false;
      try
      {
        const auto hookCall = enterHookCall();
        throwIfCancelled(*authorized);

        auth::AccessTokenRejection rejection;
        rejection.rejectedToken = rejectedToken;
        rejection.wwwAuthenticate = wwwAuthenticateValues(rejected);
        tokenProvider->handleUnauthorized(rejection);
        throwIfCancelled(*authorized);

        const std::optional<std::string> renewedToken = tokenProvider->accessToken();
        renewed = renewedToken.has_value();
        if (renewed)
        {
          attachProviderToken(authorized->headers, renewedToken);
        }
      }
      catch (...)
      {
        failExchange(std::current_exception());
        return;
      }

      if (!renewed)
      {
        deliver(next, rejected);
        return;
      }
      executeOnce(authorized, next);
    }

    /// Hands @p request to the executor. @p next runs as a step of the operation.
    auto executeOnce(const std::shared_ptr<ServerRequest> &request, ResponseHandler next) -> void
    {
      if (!impl->asyncExecutor)
      {
        if (impl->options.serializeExecutorCalls)
        {
          runInTurn(impl->executorTurn,
                    std::make_shared<TurnWork>([self = shared_from_this(), request, next = std::move(next)](TurnTaking::Turn turn) -> void
                                               { self->callBlockingExecutor(*request, next, std::move(turn)); }));
          return;
        }

        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move
        driver->user([self = shared_from_this(), request, next = std::move(next)]() -> void { self->callBlockingExecutor(*request, next, nullptr); });
        return;
      }

      // The SDK's own executor. An operation whose thread waits for it exchanges a response
      // that is read whole on that thread, with no thread of the runtime: what waits with a
      // thread (a synchronous call, a legacy send that has its turn) then depends on nothing
      // the runtime's threads would have to do.
      if (impl->requestExecutor && driver->hasThread() && !request->streamResponse)
      {
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move
        driver->user([self = shared_from_this(), request, next = std::move(next)]() -> void { self->callBlockingExecutor(*request, next, nullptr); });
        return;
      }

      try
      {
        throwIfCancelled(*request);
        impl->asyncExecutor(*request,
                            ExchangeCompletion(boost::asio::any_io_executor {},
                                               [self = shared_from_this(), next = std::move(next)](ExchangeCompletion::Result result) -> void
                                               {
                                                 if (auto *response = std::get_if<ServerResponse>(&result); response != nullptr)
                                                 {
                                                   self->deliver(next, std::move(*response));
                                                   return;
                                                 }

                                                 const ExchangeCompletion::Error &error = std::get<ExchangeCompletion::Error>(result);
                                                 self->failExchange(error.exception != nullptr ? error.exception : std::make_exception_ptr(std::runtime_error(error.message)));
                                               }));
      }
      catch (...)
      {
        failExchange(std::current_exception());
      }
    }

    /// Calls the executor that blocks: the application's RequestExecutor, or the SDK's own one
    /// for an exchange on the calling thread. @p turn is the turn of the calls of the
    /// application's executor under `serializeExecutorCalls` (Impl::executorTurn), null
    /// otherwise; it is given up when the executor has returned, before the operation goes on.
    auto callBlockingExecutor(const ServerRequest &request, const ResponseHandler &next, TurnTaking::Turn turn) -> void
    {
      ServerResponse response;
      try
      {
        const auto hookCall = enterHookCall();
        const auto holding = impl->executorTurn->enterHolding(turn);
        throwIfCancelled(request);
        response = impl->requestExecutor(request);
      }
      catch (...)
      {
        turn.reset();
        failExchange(std::current_exception());
        return;
      }

      turn.reset();
      deliver(next, std::move(response));
    }

    /// Waits before a reconnect. @p next runs as a step of the operation and gets false when
    /// the operation was cancelled meanwhile. Nothing may follow this call in the step that
    /// makes it.
    auto backoff(std::uint32_t retryMilliseconds, std::function<void(bool)> next) -> void
    {
      // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move
      std::function<void(bool)> step = [self = shared_from_this(), next = std::move(next)](bool waited) -> void { self->guarded([&next, waited]() -> void { next(waited); })(); };
      if (cancellation->isCancelled())
      {
        step(false);
        return;
      }

      if (!impl->options.waitBeforeReconnect)
      {
        driver->wait(std::chrono::milliseconds(retryMilliseconds), cancellation, std::move(step));
        return;
      }

      driver->user(
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move
        [self = shared_from_this(), retryMilliseconds, step = std::move(step)]() -> void
        {
          bool cancelled = false;
          try
          {
            const auto hookCall = self->enterHookCall();
            cancelled = self->cancellation->isCancelled();
            if (!cancelled)
            {
              self->impl->options.waitBeforeReconnect(retryMilliseconds);
            }
          }
          catch (...)
          {
            self->fail(std::current_exception());
            return;
          }
          step(!cancelled && !self->cancellation->isCancelled());
        });
    }

    std::shared_ptr<Impl> impl;
    std::shared_ptr<OperationDriver> driver;
    /// Null when the client has none.
    std::shared_ptr<auth::AccessTokenProvider> tokenProvider;
    /// The entry of a send or listen operation among the live streams; it goes when the operation ends.
    std::unique_ptr<LiveStreamLease> lease;
    /// The lease's, or the one the caller gave. May be null.
    std::shared_ptr<RequestCancellation> cancellation;
    /// Who started the operation (StreamableHttpClientAccess::Origin). May be null.
    Origin origin;
    std::atomic<bool> ended {false};
  };

  template<typename Result>
  struct ResultOperation : Operation
  {
    using Completion = ::mcp::detail::Completion<Result>;

    ResultOperation(std::shared_ptr<Impl> implIn, std::shared_ptr<OperationDriver> driverIn, std::shared_ptr<auth::AccessTokenProvider> tokenProviderIn, Completion completionIn)
      : Operation(std::move(implIn), std::move(driverIn), std::move(tokenProviderIn))
      , completion(std::move(completionIn))
    {
    }

    auto succeed(Result value) -> void
    {
      if (!this->claimEnd())
      {
        return;
      }

      this->lease.reset();
      completion.complete(std::move(value));
    }

    auto fail(std::exception_ptr failure) noexcept -> void override
    {
      if (!this->claimEnd())
      {
        return;
      }

      try
      {
        onFailure();
        this->lease.reset();
        completion.fail(Completion::Error::failed(describeFailure(failure), failure));
      }
      catch (...)
      {
        // Out of memory: the completion says so itself when it goes.
      }
    }

    /// What the operation does to its lease before it ends as failed.
    virtual auto onFailure() -> void {}

    Completion completion;
  };

  /// One exchange and nothing else.
  struct ExchangeOperation final : ResultOperation<ServerResponse>
  {
    using ResultOperation<ServerResponse>::ResultOperation;

    [[nodiscard]] auto reportsFailedExchangeAsTerminated() const -> bool override { return false; }

    auto start(const ServerRequest &request) -> void
    {
      cancellation = request.cancellation;
      exchange(request,
               [operation = std::static_pointer_cast<ExchangeOperation>(shared_from_this())](ServerResponse response) -> void { operation->succeed(std::move(response)); });
    }
  };

  /// send(): one message to the server and, for a request, its response.
  struct SendOperation final : ResultOperation<StreamableHttpSendResult>
  {
    SendOperation(std::shared_ptr<Impl> implIn,
                  std::shared_ptr<OperationDriver> driverIn,
                  std::shared_ptr<auth::AccessTokenProvider> tokenProviderIn,
                  jsonrpc::Message messageIn,
                  LiveSink liveSinkIn,
                  Completion completionIn)
      : ResultOperation<StreamableHttpSendResult>(std::move(implIn), std::move(driverIn), std::move(tokenProviderIn), std::move(completionIn))
      , message(std::move(messageIn))
      , liveSink(std::move(liveSinkIn))
    {
    }

    [[nodiscard]] auto self() -> std::shared_ptr<SendOperation> { return std::static_pointer_cast<SendOperation>(shared_from_this()); }

    auto start() -> void
    {
      // Nothing is posted for the cancellation of a listen that is still in flight.
      if (impl->endsStreamOfCancelledRequest(message))
      {
        succeed(StreamableHttpSendResult {});
        return;
      }

      // Registered before the request is built (which may call headerAnnotationProvider), so
      // closeRequestStream()/closeLiveStreams() never hit a stale recentlyCompletedRequestIds
      // entry for a reused id.
      if (std::holds_alternative<jsonrpc::Request>(message))
      {
        requestId = std::get<jsonrpc::Request>(message).id;
      }
      lease = std::make_unique<LiveStreamLease>(*impl, requestId, impl->expectsLongLivedResponse(message), origin);
      cancellation = lease->cancellation();
      throwIfCloseRequested();

      if (impl->legacyActive.load(std::memory_order_acquire))
      {
        sendLegacy(/*beginFallback=*/false);
        return;
      }

      ServerRequest request = impl->makePostRequest(message);
      request.streamResponse = impl->expectsLongLivedResponse(message);
      request.cancellation = cancellation;
      exchange(std::move(request), [operation = self()](const ServerResponse &response) -> void { operation->onPostResponse(response); });
    }

    /// The legacy HTTP+SSE transport is blocking code that handles one message at a time. A
    /// send runs where this operation runs the application's code, takes the turn
    /// (Impl::legacyTurn) there, and keeps thread and turn until it has ended and its outcome
    /// has been delivered. Its exchanges are made from that thread and need no other one (see
    /// executeOnce()). Only the send that has the turn touches Impl::legacyState.
    auto sendLegacy(bool beginFallback) -> void
    {
      runInTurn(impl->legacyTurn,
                std::make_shared<TurnWork>(
                  [operation = self(), beginFallback](const TurnTaking::Turn &turn /*until the send has ended*/) -> void
                  {
                    const auto holding = operation->impl->legacyTurn->enterHolding(turn);
                    try
                    {
                      if (beginFallback)
                      {
                        operation->impl->beginLegacyFallback(operation->tokenProvider, operation->cancellation);
                      }
                      operation->result = operation->impl->sendLegacy(operation->message, operation->tokenProvider, operation->cancellation);
                      operation->complete();
                    }
                    catch (...)
                    {
                      operation->fail(std::current_exception());
                    }
                  }));
    }

    /// The operation has its result.
    auto complete() -> void
    {
      lease->markCompleted();
      succeed(std::move(result));
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity) - one branch per kind of answer
    auto onPostResponse(const ServerResponse &response) -> void
    {
      lease->attach(response.sse.has_value() ? response.sse->live : nullptr);
      throwIfCloseRequested();

      if (impl->shouldAttemptLegacyFallback(message, response))
      {
        sendLegacy(/*beginFallback=*/true);
        return;
      }

      // A 2026-07-28 request refused with an HTTP error status carries its
      // JSON-RPC error response (HeaderMismatch, MethodNotFound, ...): that
      // response answers the request.
      if (std::optional<jsonrpc::Response> refusal = impl->modernErrorResponseFor(message, response); refusal.has_value())
      {
        result.statusCode = response.statusCode;
        result.response = std::move(refusal);
        complete();
        return;
      }

      // Handle HTTP 404 - session has been terminated by server
      if (response.statusCode == kStatusNotFound)
      {
        impl->options.headerState->clear();
        {
          // A listen GET of the ended session that is still in flight installs nothing.
          const std::scoped_lock lock(impl->mutex);
          impl->listenState.reset();
          ++impl->listenEpoch;
        }
        throw unexpectedStatus(response, "200");
      }

      // Handle HTTP 400 - session required but not provided
      if (response.statusCode == kStatusBadRequest)
      {
        const auto errorBody = detail::trimAsciiWhitespace(response.body);
        throw HttpStatusError(response.statusCode, "HTTP 400: " + std::string(errorBody), wwwAuthenticateValues(response));
      }

      impl->captureSessionFromInitializeResponse(message, response);
      result.statusCode = response.statusCode;

      if (isNotificationOrResponse(message))
      {
        if (response.statusCode != kStatusAccepted)
        {
          throw unexpectedStatus(response, "202");
        }
        complete();
        return;
      }

      if (!isRequestMessage(message))
      {
        throw std::runtime_error("Unsupported JSON-RPC message kind for HTTP send.");
      }

      if (response.statusCode != kStatusOk)
      {
        throw unexpectedStatus(response, "200");
      }

      const ResponseContentType contentType = responseContentType(response);
      if (contentType == ResponseContentType::kJson)
      {
        if (response.body.size() > impl->options.limits.maxMessageSizeBytes)
        {
          throw std::runtime_error("JSON response exceeds configured max message size.");
        }

        const jsonrpc::Message bodyMessage = jsonrpc::parseMessage(response.body);
        const std::optional<jsonrpc::Response> parsedResponse = asResponse(bodyMessage);
        if (!parsedResponse.has_value())
        {
          throw std::runtime_error("application/json response did not contain a JSON-RPC response object.");
        }

        result.response = parsedResponse;
        complete();
        return;
      }

      if (contentType != ResponseContentType::kSse)
      {
        throw std::runtime_error("HTTP response content type was neither application/json nor text/event-stream.");
      }

      finishSse(response);
    }

    auto finishSse(const ServerResponse &response) -> void
    {
      // POST SSE is request-scoped and must not clobber the separate GET listenState.
      // Resumption inside the operation is resumeStream(); resumeResponseStream() with
      // StreamableHttpSendResult::lastEventId resumes from outside.
      streamState.retryMilliseconds = impl->options.defaultRetryMilliseconds;
      streamState.active = !response.sse.has_value() || !response.sse->terminateStream;

      if (lease->source() == nullptr)
      {
        ParsedSsePayload parsed = impl->parseSseResponse(response, requestId, streamState);
        result.messages = std::move(parsed.messages);
        if (parsed.matchingResponse.has_value())
        {
          result.response = std::move(parsed.matchingResponse);
          populateResponseStreamMetadata(result, streamState);
          complete();
          return;
        }

        resumeStream(/*deliverLive=*/false);
        return;
      }

      throwIfCloseRequested();

      // The body bytes read with the response headers and the live tail go through one
      // WHATWG EventStreamParser, which also tracks Last-Event-ID and retry.
      parser = std::make_unique<mcp::http::sse::EventStreamParser>(sseParserLimit(impl->options.limits.maxMessageSizeBytes));
      if (feedLive(response.body))
      {
        onLiveEnd(/*gotResponse=*/true);
        return;
      }

      driver->readLive(
        lease->source(),
        [operation = self()](std::string_view bytes) -> bool
        {
          try
          {
            return operation->feedLive(bytes);
          }
          catch (...)
          {
            operation->liveFailure = std::current_exception();
            return true;
          }
        },
        [operation = self()](bool gotResponse) -> void { operation->guarded([operation, gotResponse]() -> void { operation->onLiveEnd(gotResponse); })(); });
    }

    auto deliverLive(jsonrpc::Message liveMessage) -> void
    {
      if (liveSink)
      {
        liveSink(std::move(liveMessage));
        return;
      }

      result.messages.push_back(std::move(liveMessage));
    }

    /// Dispatches the events @p bytes complete, in order, and records Last-Event-ID and retry.
    /// Returns true once the response to the request is in `result`.
    auto feedLive(std::string_view bytes) -> bool
    {
      if (bytes.empty())
      {
        return false;
      }

      parser->feed(bytes);
      const std::vector<mcp::http::sse::Event> events = parser->takeEvents();
      for (const mcp::http::sse::Event &event : events)
      {
        if (sseEventExceedsLimit(event, impl->options.limits.maxMessageSizeBytes))
        {
          throw std::runtime_error("SSE message exceeds configured max message size.");
        }

        applyLastEventId(streamState.lastEventId, event.id);

        if (event.retryMilliseconds.has_value())
        {
          impl->updateRetry(streamState, event.retryMilliseconds);
        }

        if (event.data.empty())
        {
          continue;
        }

        jsonrpc::Message liveMessage = jsonrpc::parseMessage(event.data);
        const std::optional<jsonrpc::Response> candidate = asResponse(liveMessage);
        if (candidate.has_value() && requestId.has_value() && responseMatchesRequestId(*candidate, *requestId))
        {
          result.response = candidate;
          return true;
        }

        deliverLive(std::move(liveMessage));
      }

      return false;
    }

    /// The live stream delivered the response, or ended.
    auto onLiveEnd(bool gotResponse) -> void
    {
      if (liveFailure != nullptr)
      {
        std::rethrow_exception(liveFailure);
      }

      if (gotResponse)
      {
        populateResponseStreamMetadata(result, streamState);
        complete();
        return;
      }

      // Bytes without a terminating blank line at the end of the stream are discarded (WHATWG §9.2.6).
      parser->finish();

      // 2026-07-28 streams are never resumed; pre-2026-07-28 live streams with
      // a Last-Event-ID resume via GET unless explicitly cancelled or terminated.
      const bool canResume =
        !lease->isCloseRequested() && !impl->isModernNegotiated() && streamState.active && streamState.lastEventId.has_value() && !streamState.lastEventId->empty();
      if (!canResume)
      {
        if (!lease->isCloseRequested())
        {
          lease->markCompleted();
        }
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      resumeStream(/*deliverLive=*/true);
    }

    /// The stream ended without the response: asks for the rest with GET and Last-Event-ID,
    /// up to `limits.maxRetryAttempts` times.
    auto resumeStream(bool deliverLive) -> void
    {
      resuming = true;
      resumedIsLive = deliverLive;
      resumeNextAttempt();
    }

    auto resumeNextAttempt() -> void
    {
      if (resumeAttempts >= impl->options.limits.maxRetryAttempts)
      {
        throw std::runtime_error("Exceeded configured SSE resume retry attempts without receiving a matching response.");
      }
      ++resumeAttempts;

      if (cancellation->isCancelled())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      if (!streamState.active)
      {
        throw std::runtime_error("SSE stream terminated before delivering the JSON-RPC response.");
      }

      if (!streamState.lastEventId.has_value() || streamState.lastEventId->empty())
      {
        throw std::runtime_error("Cannot resume SSE stream without Last-Event-ID.");
      }

      backoff(streamState.retryMilliseconds,
              [operation = self()](bool waited) -> void
              {
                if (!waited)
                {
                  throw std::runtime_error(std::string(kSseStreamTerminatedError));
                }

                ServerRequest resumeRequest = operation->impl->makeGetRequest(operation->streamState.lastEventId);
                resumeRequest.cancellation = operation->cancellation;
                operation->exchange(std::move(resumeRequest), [operation](const ServerResponse &response) -> void { operation->onResumeResponse(response); });
              });
    }

    auto onResumeResponse(const ServerResponse &response) -> void
    {
      resumed.statusCode = response.statusCode;

      ParsedSsePayload parsed = impl->parseSseResponse(response, requestId, streamState);
      resumed.messages.insert(resumed.messages.end(), std::make_move_iterator(parsed.messages.begin()), std::make_move_iterator(parsed.messages.end()));
      if (!parsed.matchingResponse.has_value())
      {
        resumeNextAttempt();
        return;
      }

      resumed.response = std::move(parsed.matchingResponse);
      populateResponseStreamMetadata(resumed, streamState);

      // What the resumed stream delivered goes where the first stream's messages went.
      if (resumedIsLive)
      {
        for (jsonrpc::Message &resumedMessage : resumed.messages)
        {
          deliverLive(std::move(resumedMessage));
        }
      }
      else
      {
        result.messages.insert(result.messages.end(), std::make_move_iterator(resumed.messages.begin()), std::make_move_iterator(resumed.messages.end()));
      }

      result.response = std::move(resumed.response);
      result.statusCode = resumed.statusCode;
      result.lastEventId = std::move(resumed.lastEventId);
      result.responseStreamOpen = resumed.responseStreamOpen;
      complete();
    }

    auto onFailure() -> void override
    {
      // A stream that ended for good while it was resumed leaves its request id free for reuse.
      if (resuming && !streamState.active && lease != nullptr && !lease->isCloseRequested())
      {
        lease->markCompleted();
      }
    }

    jsonrpc::Message message;
    /// Gets the messages of a live response stream; empty: they are collected in `result`.
    LiveSink liveSink;
    std::optional<jsonrpc::RequestId> requestId;
    StreamableHttpSendResult result;
    SseState streamState;
    std::unique_ptr<mcp::http::sse::EventStreamParser> parser;
    /// What reading the live stream threw; rethrown by onLiveEnd().
    std::exception_ptr liveFailure;
    bool resuming = false;
    bool resumedIsLive = false;
    std::uint32_t resumeAttempts = 0;
    StreamableHttpSendResult resumed;
  };

  /// openListenStream(): the first GET of the listen stream.
  struct OpenListenOperation final : ResultOperation<StreamableHttpListenResult>
  {
    using ResultOperation<StreamableHttpListenResult>::ResultOperation;

    [[nodiscard]] auto closedOrSuperseded() const -> bool { return lease->isCloseRequested() || impl->listenCloseGeneration.load(std::memory_order_acquire) != closeGeneration; }

    auto start() -> void
    {
      lease = std::make_unique<LiveStreamLease>(*impl, std::nullopt, /*longLived=*/false, origin);
      cancellation = lease->cancellation();
      closeGeneration = impl->listenCloseGeneration.load(std::memory_order_acquire);

      if (impl->legacyActive.load(std::memory_order_acquire))
      {
        throw std::runtime_error("openListenStream is not supported after legacy HTTP+SSE fallback activation.");
      }

      {
        // Bump epoch so in-flight polls from a prior listen generation are discarded.
        const std::scoped_lock lock(impl->mutex);
        ++impl->listenEpoch;
        epoch = impl->listenEpoch;
        impl->listenState.reset();
      }

      if (closedOrSuperseded())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      streamState.retryMilliseconds = impl->options.defaultRetryMilliseconds;
      streamState.closeGeneration = closeGeneration;
      ServerRequest listenRequest = impl->makeGetRequest(std::nullopt);
      listenRequest.cancellation = cancellation;
      exchange(std::move(listenRequest),
               [operation = std::static_pointer_cast<OpenListenOperation>(shared_from_this())](const ServerResponse &response) -> void { operation->onResponse(response); });
    }

    auto onResponse(const ServerResponse &response) -> void
    {
      if (closedOrSuperseded())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      result.statusCode = response.statusCode;

      // 404: the server has terminated the session. 405: it offers no GET stream.
      if (response.statusCode == kStatusNotFound || response.statusCode == kStatusMethodNotAllowed)
      {
        if (response.statusCode == kStatusNotFound)
        {
          impl->options.headerState->clear();
        }

        {
          const std::scoped_lock lock(impl->mutex);
          if (epoch == impl->listenEpoch)
          {
            impl->listenState.reset();
          }
        }
        result.streamOpen = false;
        succeed(std::move(result));
        return;
      }

      ParsedSsePayload parsed = impl->parseSseResponse(response, std::nullopt, streamState);
      result.messages = std::move(parsed.messages);
      result.streamOpen = streamState.active;

      {
        const std::scoped_lock lock(impl->mutex);
        if (epoch != impl->listenEpoch || impl->listenCloseGeneration.load(std::memory_order_acquire) != closeGeneration)
        {
          // A newer openListenStream/terminate/closeLiveStreams won the race: no stale state is installed.
          result.streamOpen = false;
        }
        else if (streamState.active)
        {
          impl->listenState = streamState;
        }
        else
        {
          impl->listenState.reset();
        }
      }
      succeed(std::move(result));
    }

    StreamableHttpListenResult result;
    SseState streamState;
    std::uint64_t closeGeneration = 0;
    std::uint64_t epoch = 0;
  };

  /// pollListenStream(): the reconnect delay, then the next GET of the listen stream.
  struct PollListenOperation final : ResultOperation<StreamableHttpListenResult>
  {
    using ResultOperation<StreamableHttpListenResult>::ResultOperation;

    [[nodiscard]] auto closed() const -> bool { return impl->listenCloseGeneration.load(std::memory_order_acquire) != streamState.closeGeneration; }

    auto start() -> void
    {
      // Registered before the wait, so closeLiveStreams() ends the reconnect delay at once
      // and no follow-up GET is issued.
      lease = std::make_unique<LiveStreamLease>(*impl, std::nullopt, /*longLived=*/false, origin);
      cancellation = lease->cancellation();

      if (impl->legacyActive.load(std::memory_order_acquire))
      {
        throw std::runtime_error("pollListenStream is not supported after legacy HTTP+SSE fallback activation.");
      }

      const bool closeRequested = lease->isCloseRequested();
      {
        const std::scoped_lock lock(impl->mutex);
        if (!impl->listenState.has_value())
        {
          throw std::runtime_error("No active GET listen stream to poll.");
        }

        if (closeRequested || impl->listenCloseGeneration.load(std::memory_order_acquire) != impl->listenState->closeGeneration)
        {
          impl->listenState.reset();
          ++impl->listenEpoch;
          throw std::runtime_error(std::string(kSseStreamTerminatedError));
        }

        // A copy: the stream may be replaced while this operation waits and reads.
        epoch = impl->listenEpoch;
        streamState = *impl->listenState;
      }

      backoff(streamState.retryMilliseconds,
              [operation = std::static_pointer_cast<PollListenOperation>(shared_from_this())](bool waited) -> void
              {
                if (!waited || operation->lease->isCloseRequested() || operation->closed())
                {
                  throw std::runtime_error(std::string(kSseStreamTerminatedError));
                }

                ServerRequest pollRequest = operation->impl->makeGetRequest(operation->streamState.lastEventId);
                pollRequest.cancellation = operation->cancellation;
                operation->exchange(std::move(pollRequest), [operation](const ServerResponse &response) -> void { operation->onResponse(response); });
              });
    }

    auto onResponse(const ServerResponse &response) -> void
    {
      result.statusCode = response.statusCode;
      {
        const std::scoped_lock lock(impl->mutex);
        if (epoch != impl->listenEpoch || !impl->listenState.has_value() || closed())
        {
          // The listen stream was replaced or closed during the exchange.
          if (impl->listenState.has_value() && closed())
          {
            impl->listenState.reset();
            ++impl->listenEpoch;
          }
          result.streamOpen = false;
        }
        else if (response.statusCode == kStatusNotFound)
        {
          // The server has terminated the session.
          impl->options.headerState->clear();
          impl->listenState.reset();
          ++impl->listenEpoch;
          result.streamOpen = false;
        }
        else
        {
          ParsedSsePayload parsed = impl->parseSseResponse(response, std::nullopt, streamState);
          result.messages = std::move(parsed.messages);
          result.streamOpen = streamState.active;
          if (streamState.active)
          {
            // If another poll of the same epoch got further, the last writer wins on lastEventId.
            *impl->listenState = streamState;
          }
          else
          {
            impl->listenState.reset();
            ++impl->listenEpoch;
          }
        }
      }
      succeed(std::move(result));
    }

    StreamableHttpListenResult result;
    SseState streamState;
    std::uint64_t epoch = 0;
  };

  /// terminateSession(): the DELETE of the session, when there is one.
  struct TerminateOperation final : ResultOperation<bool>
  {
    using ResultOperation<bool>::ResultOperation;

    [[nodiscard]] auto reportsFailedExchangeAsTerminated() const -> bool override { return false; }
    [[nodiscard]] auto isEndedByClosingStreams() const -> bool override { return false; }

    auto start(std::shared_ptr<RequestCancellation> cancellationIn) -> void
    {
      cancellation = std::move(cancellationIn);
      if (impl->legacyActive.load(std::memory_order_acquire))
      {
        throw std::runtime_error("terminateSession is not supported after legacy HTTP+SSE fallback activation.");
      }

      if (!impl->options.headerState->replayOnSubsequentRequests())
      {
        succeed(/*value=*/true);  // no active session to terminate
        return;
      }

      ServerRequest deleteRequest = impl->makeDeleteRequest();
      deleteRequest.cancellation = cancellation;
      exchange(std::move(deleteRequest),
               [operation = std::static_pointer_cast<TerminateOperation>(shared_from_this())](const ServerResponse &response) -> void { operation->onResponse(response); });
    }

    auto onResponse(const ServerResponse &response) -> void
    {
      // 405 Method Not Allowed: the server does not support DELETE.
      if (response.statusCode == kStatusMethodNotAllowed)
      {
        succeed(/*value=*/false);
        return;
      }

      if (response.statusCode < kStatusOk || response.statusCode >= kStatusMultipleChoices)
      {
        throw unexpectedStatus(response, "2xx");
      }

      impl->options.headerState->clear();
      {
        const std::scoped_lock lock(impl->mutex);
        impl->listenState.reset();
        ++impl->listenEpoch;
      }
      succeed(/*value=*/true);
    }
  };

  static auto startSend(std::shared_ptr<Impl> self,
                        std::shared_ptr<OperationDriver> driver,
                        jsonrpc::Message message,
                        std::shared_ptr<auth::AccessTokenProvider> tokenProvider,
                        LiveSink liveSink,
                        ::mcp::detail::Completion<StreamableHttpSendResult> completion,
                        Origin origin = nullptr) -> void
  {
    const auto operation =
      std::make_shared<SendOperation>(std::move(self), std::move(driver), std::move(tokenProvider), std::move(message), std::move(liveSink), std::move(completion));
    operation->origin = std::move(origin);
    operation->guarded([operation]() -> void { operation->start(); })();
  }

  static auto startOpenListen(std::shared_ptr<Impl> self,
                              std::shared_ptr<OperationDriver> driver,
                              ::mcp::detail::Completion<StreamableHttpListenResult> completion,
                              Origin origin = nullptr) -> void
  {
    std::shared_ptr<auth::AccessTokenProvider> tokenProvider = self->options.accessTokenProvider;
    const auto operation = std::make_shared<OpenListenOperation>(std::move(self), std::move(driver), std::move(tokenProvider), std::move(completion));
    operation->origin = std::move(origin);
    operation->guarded([operation]() -> void { operation->start(); })();
  }

  static auto startPollListen(std::shared_ptr<Impl> self,
                              std::shared_ptr<OperationDriver> driver,
                              ::mcp::detail::Completion<StreamableHttpListenResult> completion,
                              Origin origin = nullptr) -> void
  {
    std::shared_ptr<auth::AccessTokenProvider> tokenProvider = self->options.accessTokenProvider;
    const auto operation = std::make_shared<PollListenOperation>(std::move(self), std::move(driver), std::move(tokenProvider), std::move(completion));
    operation->origin = std::move(origin);
    operation->guarded([operation]() -> void { operation->start(); })();
  }

  static auto startTerminate(std::shared_ptr<Impl> self,
                             std::shared_ptr<OperationDriver> driver,
                             std::shared_ptr<RequestCancellation> cancellation,
                             ::mcp::detail::Completion<bool> completion) -> void
  {
    std::shared_ptr<auth::AccessTokenProvider> tokenProvider = self->options.accessTokenProvider;
    const auto operation = std::make_shared<TerminateOperation>(std::move(self), std::move(driver), std::move(tokenProvider), std::move(completion));
    operation->guarded([operation, cancellation = std::move(cancellation)]() -> void { operation->start(cancellation); })();
  }

  /// The driver of an operation nothing waits for.
  [[nodiscard]] auto runtimeDriver() const -> std::shared_ptr<OperationDriver>
  {
    return std::make_shared<RuntimeDriver>(runtime != nullptr ? runtime : runtime::Runtime::shared());
  }

  [[nodiscard]] auto hasActiveListenStream() const -> bool
  {
    const std::scoped_lock lock(mutex);
    return listenState.has_value();
  }

  auto resumeResponseStream(std::string_view lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId) -> StreamableHttpSendResult
  {
    if (legacyActive.load(std::memory_order_acquire))
    {
      throw std::runtime_error("resumeResponseStream is not supported after legacy HTTP+SSE fallback activation.");
    }

    if (lastEventId.empty())
    {
      throw std::invalid_argument("resumeResponseStream requires a non-empty lastEventId.");
    }

    // Entirely independent of GET listenState — request-scoped POST stream resume.
    return resumeResponseStreamOnce(std::string(lastEventId), awaitedRequestId, options.defaultRetryMilliseconds);
  }

  StreamableHttpClientOptions options;
  /// The application's executor, or, together with `asyncExecutor`, the SDK's own executor as
  /// a call that blocks and needs no thread of a runtime for a response that is read whole.
  RequestExecutor requestExecutor;
  /// The SDK's own executor. `serializeExecutorCalls` does not apply to it.
  AsyncRequestExecutor asyncExecutor;
  /// The turn of the calls of `requestExecutor` when `serializeExecutorCalls` is set: one runs
  /// at a time, where its operation runs the application's code, and no lock is held meanwhile.
  std::shared_ptr<TurnTaking> executorTurn = std::make_shared<TurnTaking>();
  /// Where the operations run that nothing waits for; null: the shared runtime.
  std::shared_ptr<runtime::Runtime> runtime;
  /// Entered for every call of a hook of the application (token provider, waitBeforeReconnect,
  /// a RequestExecutor that blocks). A call checks inside it whether its operation was
  /// cancelled, so whoever has cancelled the operations and joined this knows that no hook runs.
  mutable ::mcp::detail::AsyncScope hookCalls;
  bool legacyFallbackEnabled = false;
  std::optional<ParsedHttpEndpointUrl> parsedBaseEndpoint;
  /// The turn of the sends of the legacy HTTP+SSE transport, which handles one message at a time.
  std::shared_ptr<TurnTaking> legacyTurn = std::make_shared<TurnTaking>();
  /// Touched only by the legacy send that has the turn.
  std::optional<LegacyState> legacyState;
  /// Set together with legacyState; the fallback is never left.
  std::atomic<bool> legacyActive {false};
  /// Guarded by mutex, like listenEpoch.
  std::optional<SseState> listenState;
  /// Incremented whenever the GET listen stream is opened, replaced, or closed.
  /// In-flight poll/open operations capture the epoch and discard stale commits.
  std::uint64_t listenEpoch {0};
  std::atomic<std::uint64_t> listenCloseGeneration {0};
  /// One entry per send() or listen operation in progress (see LiveStreamLease), plus a
  /// bounded FIFO of request ids cancelled before their send() registered. Guarded by mutex.
  std::vector<LiveStreamEntry> liveStreams;
  std::deque<jsonrpc::RequestId> pendingClosedRequestIds;
  std::deque<jsonrpc::RequestId> recentlyCompletedRequestIds;
  std::uint64_t nextLiveStreamKey {0};
};

StreamableHttpClient::StreamableHttpClient(StreamableHttpClientOptions options, RequestExecutor requestExecutor)
  : impl_(std::make_shared<Impl>(std::move(options), std::move(requestExecutor), AsyncRequestExecutor {}, nullptr))
{
}

StreamableHttpClient::StreamableHttpClient(std::shared_ptr<Impl> impl) noexcept
  : impl_(std::move(impl))
{
}

StreamableHttpClient::~StreamableHttpClient()
{
  // Operations nothing waits for hold the state of the client until they end: end them.
  if (impl_)
  {
    impl_->closeLiveStreams();
  }
}

StreamableHttpClient::StreamableHttpClient(StreamableHttpClient &&other) noexcept = default;

auto StreamableHttpClient::operator=(StreamableHttpClient &&other) noexcept -> StreamableHttpClient & = default;

auto StreamableHttpClient::send(const jsonrpc::Message &message) -> StreamableHttpSendResult
{
  return detail::StreamableHttpClientAccess::send(*this, message, impl_->options.liveMessageHandler ? LiveSink(impl_->options.liveMessageHandler) : LiveSink {}, nullptr);
}

auto StreamableHttpClient::openListenStream() -> StreamableHttpListenResult
{
  return Impl::runBlocking<StreamableHttpListenResult>(
    [&impl = impl_](std::shared_ptr<OperationDriver> driver, ::mcp::detail::Completion<StreamableHttpListenResult> completion) -> void
    { Impl::startOpenListen(impl, std::move(driver), std::move(completion)); });
}

auto StreamableHttpClient::pollListenStream() -> StreamableHttpListenResult
{
  return Impl::runBlocking<StreamableHttpListenResult>(
    [&impl = impl_](std::shared_ptr<OperationDriver> driver, ::mcp::detail::Completion<StreamableHttpListenResult> completion) -> void
    { Impl::startPollListen(impl, std::move(driver), std::move(completion)); });
}

auto StreamableHttpClient::hasActiveListenStream() const -> bool
{
  return impl_->hasActiveListenStream();
}

auto StreamableHttpClient::resumeResponseStream(std::string_view lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId) -> StreamableHttpSendResult
{
  return impl_->resumeResponseStream(lastEventId, awaitedRequestId);
}

auto StreamableHttpClient::terminateSession() -> bool
{
  return Impl::runBlocking<bool>([&impl = impl_](std::shared_ptr<OperationDriver> driver, ::mcp::detail::Completion<bool> completion) -> void
                                 { Impl::startTerminate(impl, std::move(driver), nullptr, std::move(completion)); });
}

auto StreamableHttpClient::closeLiveStreams() noexcept -> void
{
  if (impl_)
  {
    impl_->closeLiveStreams();
  }
}

auto StreamableHttpClient::closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool
{
  return impl_ && impl_->closeRequestStream(requestId);
}

auto detail::StreamableHttpClientAccess::make(StreamableHttpClientOptions options,
                                              AsyncRequestExecutor executor,
                                              StreamableHttpClient::RequestExecutor onWaitingThread,
                                              std::shared_ptr<runtime::Runtime> runtime) -> StreamableHttpClient
{
  return StreamableHttpClient(std::make_shared<StreamableHttpClient::Impl>(std::move(options), std::move(onWaitingThread), std::move(executor), std::move(runtime)));
}

auto detail::StreamableHttpClientAccess::make(StreamableHttpClientOptions options, StreamableHttpClient::RequestExecutor executor, std::shared_ptr<runtime::Runtime> runtime)
  -> StreamableHttpClient
{
  return StreamableHttpClient(std::make_shared<StreamableHttpClient::Impl>(std::move(options), std::move(executor), AsyncRequestExecutor {}, std::move(runtime)));
}

auto detail::StreamableHttpClientAccess::send(StreamableHttpClient &client, const jsonrpc::Message &message, LiveSink liveSink, Origin origin) -> StreamableHttpSendResult
{
  return StreamableHttpClient::Impl::runBlocking<StreamableHttpSendResult>(
    [&impl = client.impl_, &message, &liveSink, &origin](std::shared_ptr<OperationDriver> driver, ::mcp::detail::Completion<StreamableHttpSendResult> completion) -> void
    { StreamableHttpClient::Impl::startSend(impl, std::move(driver), message, impl->options.accessTokenProvider, std::move(liveSink), std::move(completion), std::move(origin)); });
}

auto detail::StreamableHttpClientAccess::asyncSend(StreamableHttpClient &client,
                                                   jsonrpc::Message message,
                                                   std::shared_ptr<auth::AccessTokenProvider> tokenProvider,
                                                   LiveSink liveSink,
                                                   Origin origin,
                                                   ::mcp::detail::Completion<StreamableHttpSendResult> completion) -> void
{
  const std::shared_ptr<StreamableHttpClient::Impl> &impl = client.impl_;
  if (!tokenProvider)
  {
    tokenProvider = impl->options.accessTokenProvider;
  }
  StreamableHttpClient::Impl::startSend(impl, impl->runtimeDriver(), std::move(message), std::move(tokenProvider), std::move(liveSink), std::move(completion), std::move(origin));
}

auto detail::StreamableHttpClientAccess::asyncOpenListenStream(StreamableHttpClient &client, Origin origin, ::mcp::detail::Completion<StreamableHttpListenResult> completion)
  -> void
{
  StreamableHttpClient::Impl::startOpenListen(client.impl_, client.impl_->runtimeDriver(), std::move(completion), std::move(origin));
}

auto detail::StreamableHttpClientAccess::asyncPollListenStream(StreamableHttpClient &client, Origin origin, ::mcp::detail::Completion<StreamableHttpListenResult> completion)
  -> void
{
  StreamableHttpClient::Impl::startPollListen(client.impl_, client.impl_->runtimeDriver(), std::move(completion), std::move(origin));
}

auto detail::StreamableHttpClientAccess::asyncTerminateSession(StreamableHttpClient &client,
                                                               std::shared_ptr<RequestCancellation> cancellation,
                                                               ::mcp::detail::Completion<bool> completion) -> void
{
  StreamableHttpClient::Impl::startTerminate(client.impl_, client.impl_->runtimeDriver(), std::move(cancellation), std::move(completion));
}

auto detail::StreamableHttpClientAccess::waitForHookCalls(StreamableHttpClient &client, const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool
{
  return client.impl_->hookCalls.joinUntil(deadline);
}

auto detail::StreamableHttpClientAccess::isInHookCall(const StreamableHttpClient &client) noexcept -> bool
{
  return client.impl_->hookCalls.isCurrentThreadActive();
}

}  // namespace mcp::transport::http

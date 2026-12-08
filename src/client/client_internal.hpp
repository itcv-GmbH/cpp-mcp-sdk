#pragma once

#include <atomic>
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
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/steady_timer.hpp>

#include "mcp/client/client.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/types.hpp"

namespace mcp::client
{
inline constexpr std::string_view kInitializeMethod = "initialize";
inline constexpr std::string_view kPingMethod = "ping";
inline constexpr std::string_view kInitializedNotificationMethod = "notifications/initialized";
inline constexpr std::string_view kDefaultClientName = "mcp-cpp-client";
inline constexpr std::string_view kServerDiscoverMethod = "server/discover";
inline constexpr std::string_view kSubscriptionsListenMethod = "subscriptions/listen";
inline constexpr std::string_view kToolsListMethod = "tools/list";
inline constexpr std::string_view kToolsCallMethod = "tools/call";
inline constexpr std::string_view kResourcesListMethod = "resources/list";
inline constexpr std::string_view kResourcesReadMethod = "resources/read";
inline constexpr std::string_view kResourcesTemplatesListMethod = "resources/templates/list";
inline constexpr std::string_view kPromptsListMethod = "prompts/list";
inline constexpr std::string_view kPromptsGetMethod = "prompts/get";
inline constexpr std::string_view kRootsListMethod = "roots/list";
inline constexpr std::string_view kSamplingCreateMessageMethod = "sampling/createMessage";
inline constexpr std::string_view kElicitationCreateMethod = "elicitation/create";
inline constexpr std::string_view kTasksGetMethod = "tasks/get";
inline constexpr std::string_view kTasksUpdateMethod = "tasks/update";
inline constexpr std::string_view kTasksResultMethod = "tasks/result";
inline constexpr std::string_view kTasksListMethod = "tasks/list";
inline constexpr std::string_view kTasksCancelMethod = "tasks/cancel";
inline constexpr std::string_view kTasksStatusNotificationMethod = "notifications/tasks/status";
inline constexpr std::string_view kRootsListChangedNotificationMethod = "notifications/roots/list_changed";
inline constexpr std::string_view kElicitationCompleteNotificationMethod = "notifications/elicitation/complete";
inline constexpr std::string_view kToolsListChangedNotificationMethod = "notifications/tools/list_changed";
inline constexpr std::string_view kResourcesListChangedNotificationMethod = "notifications/resources/list_changed";
inline constexpr std::string_view kPromptsListChangedNotificationMethod = "notifications/prompts/list_changed";

inline constexpr std::string_view kAuthContextFingerprintSalt = "mcp-sdk-auth-context";

// Bounds for the era probe: a silent legacy peer must not hang start() or
// the first request forever.
inline constexpr auto kDiscoverProbeTimeout = std::chrono::milliseconds {5000};
// Bound for peer-supplied error data quoted in an exception message.
inline constexpr std::size_t kMaxQuotedErrorDataBytes = 512U;

inline auto suppressException() noexcept -> void {}

enum class ClientThreadRole : std::uint8_t
{
  kStdioReader,
  kTransportInbound,
};

struct OwnedClientFrame
{
  /// The client core that owns the frame's thread; compared, never dereferenced.
  const void *owner = nullptr;
  ClientThreadRole role = ClientThreadRole::kTransportInbound;
  OwnedClientFrame *previous = nullptr;
};

// Defined in client_lifetime.cpp: the head of the calling thread's owned-client
// frame list (thread-local state).
auto currentOwnedClientFrame() noexcept -> OwnedClientFrame *&;

class ClientOwnedThreadGuard
{
public:
  ClientOwnedThreadGuard(const void *owner, ClientThreadRole role) noexcept
    : frame_ {owner, role, currentOwnedClientFrame()}
  {
    currentOwnedClientFrame() = &frame_;
  }

  ~ClientOwnedThreadGuard() noexcept { currentOwnedClientFrame() = frame_.previous; }

  ClientOwnedThreadGuard(const ClientOwnedThreadGuard &) = delete;
  auto operator=(const ClientOwnedThreadGuard &) -> ClientOwnedThreadGuard & = delete;
  ClientOwnedThreadGuard(ClientOwnedThreadGuard &&) = delete;
  auto operator=(ClientOwnedThreadGuard &&) -> ClientOwnedThreadGuard & = delete;

private:
  OwnedClientFrame frame_;
};

auto hasThreadRoleFor(const void *owner, ClientThreadRole role) noexcept -> bool;
auto isCurrentThreadOwnedBy(const void *owner) noexcept -> bool;

struct Client::Core::SendAuthContextCapture
{
  mutable std::mutex mutex;
  std::optional<std::string> authContext;
  bool uncacheable = false;

  auto record(std::string value) -> void
  {
    const std::scoped_lock lock(mutex);
    authContext = std::move(value);
    uncacheable = false;
  }

  auto markUncacheable() -> void
  {
    const std::scoped_lock lock(mutex);
    authContext.reset();
    uncacheable = true;
  }

  [[nodiscard]] auto value() const -> std::optional<std::string>
  {
    const std::scoped_lock lock(mutex);
    return authContext;
  }

  [[nodiscard]] auto isUncacheable() const -> bool
  {
    const std::scoped_lock lock(mutex);
    return uncacheable;
  }
};

/// The application's handler of one subscriptions/listen stream. A notification keeps the entry
/// it arrived for, so what arrived before the stream ended still reaches the handler. `revoked`
/// is set when the application itself gives the handler up (cancel, unregister, replacement) or
/// the listen timed out: what has not reached the handler by then never does.
struct Client::Core::SubscriptionHandlerEntry
{
  explicit SubscriptionHandlerEntry(jsonrpc::NotificationHandler callable)
    : handler(std::move(callable))
  {
  }

  jsonrpc::NotificationHandler handler;
  std::atomic<bool> revoked {false};
};

struct Client::Core::ActiveSubscription
{
  jsonrpc::RequestId id;
  std::string idKey;
  SubscriptionStreamEnd onStreamEnd;
  /// What the SDK tracks about the stream; called where a notification of the stream arrives.
  std::function<void(const jsonrpc::Notification &)> onArrival;
  std::shared_ptr<boost::asio::steady_timer> timeoutTimer;
  bool cancelOnTimeout = true;
  bool sendStarted = false;
  bool sendCompleted = false;
  bool cancelSentViaNotification = false;
  std::atomic<bool> cancelled {false};
  std::atomic<bool> reported {false};

  ActiveSubscription(jsonrpc::RequestId requestId, std::string key, SubscriptionStreamEnd callback, bool cancelTimeout)
    : id(std::move(requestId))
    , idKey(std::move(key))
    , onStreamEnd(std::move(callback))
    , cancelOnTimeout(cancelTimeout)
  {
  }

  ActiveSubscription(const ActiveSubscription &) = delete;
  auto operator=(const ActiveSubscription &) -> ActiveSubscription & = delete;
  ActiveSubscription(ActiveSubscription &&) = delete;
  auto operator=(ActiveSubscription &&) -> ActiveSubscription & = delete;

  ~ActiveSubscription() { reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was dropped because the client is stopping"))); }

  auto reportEnd(std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) noexcept -> void
  {
    if (reported.exchange(true))
    {
      return;
    }

    try
    {
      if (onStreamEnd)
      {
        onStreamEnd(id, std::move(response), failure);
      }
    }
    catch (...)
    {
      suppressException();
    }
  }
};

struct Client::Core::DrainedSubscriptions
{
  std::vector<std::shared_ptr<ActiveSubscription>> active;
  std::unordered_map<std::string, std::shared_ptr<SubscriptionHandlerEntry>> handlers;
};

namespace detail
{

// Defined in client_dispatch.cpp.
auto describeException(const std::exception_ptr &failure) -> std::string;
auto makeAuthContextFingerprint(const std::string &token) -> std::string;

// Defined in client_subscriptions.cpp.
auto subscriptionIdKey(const jsonrpc::RequestId &id) -> std::string;

/// An authorization failure inside the client (HTTP 401/403, or an exception
/// of the transport's AccessTokenProvider) with the original exception
/// attached. The application never sees this type: it gets cause() rethrown.
class AuthorizationFailure final : public std::runtime_error
{
public:
  explicit AuthorizationFailure(std::exception_ptr cause)
    : std::runtime_error(describeException(cause))
    , cause_(std::move(cause))
  {
  }

  [[nodiscard]] auto cause() const noexcept -> const std::exception_ptr & { return cause_; }

private:
  std::exception_ptr cause_;
};

}  // namespace detail
}  // namespace mcp::client

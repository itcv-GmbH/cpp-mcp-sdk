// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/client/client.hpp"

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/client/client_initialize_configuration.hpp"
#include "mcp/client/detail/cache_eligibility.hpp"
#include "mcp/client/detail/client_result_cache.hpp"
#include "mcp/client/elicitation_action.hpp"
#include "mcp/client/elicitation_context.hpp"
#include "mcp/client/form_elicitation_handler.hpp"
#include "mcp/client/form_elicitation_request.hpp"
#include "mcp/client/form_elicitation_result.hpp"
#include "mcp/client/list_prompts_result.hpp"
#include "mcp/client/list_resource_templates_result.hpp"
#include "mcp/client/list_resources_result.hpp"
#include "mcp/client/list_tools_result.hpp"
#include "mcp/client/read_resource_result.hpp"
#include "mcp/client/root_entry.hpp"
#include "mcp/client/roots_list_context.hpp"
#include "mcp/client/roots_provider.hpp"
#include "mcp/client/sampling.hpp"
#include "mcp/client/sampling_create_message_context.hpp"
#include "mcp/client/url_elicitation_completion.hpp"
#include "mcp/client/url_elicitation_handler.hpp"
#include "mcp/client/url_elicitation_request.hpp"
#include "mcp/client/url_elicitation_result.hpp"
#include "mcp/detail/inbound_loop.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/detail/input_request_validation.hpp"
#include "mcp/ext/extension_registry.hpp"
#include "mcp/jsonrpc/encode_options.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/lifecycle/session/capability_error.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/lifecycle_error.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/response_callback.hpp"
#include "mcp/lifecycle/session/session_options.hpp"
#include "mcp/lifecycle/session/session_role.hpp"
#include "mcp/mrtr/codec.hpp"
#include "mcp/mrtr/input_fetcher.hpp"
#include "mcp/mrtr/round.hpp"
#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/validation_result.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/prompt_argument_definition.hpp"
#include "mcp/server/prompt_definition.hpp"
#include "mcp/server/prompt_get_result.hpp"
#include "mcp/server/prompt_message.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_content_kind.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_template_definition.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_annotations.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/header_value_codec.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/http_status_error.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/stdio_client_options.hpp"
#include "mcp/transport/stdio_client_stderr_mode.hpp"
#include "mcp/transport/stdio_subprocess_spawn_options.hpp"
#include "mcp/transport/stdio_transport.hpp"
#include "mcp/transport/streamable_http_client_transport.hpp"
#include "mcp/transport/transport.hpp"
#include "mcp/util/cancellation.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/in_memory_task_store.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_augmentation_request.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::client
{
static constexpr std::string_view kInitializeMethod = "initialize";
static constexpr std::string_view kPingMethod = "ping";
static constexpr std::string_view kInitializedNotificationMethod = "notifications/initialized";
static constexpr std::string_view kDefaultClientName = "mcp-cpp-client";
static constexpr std::string_view kServerDiscoverMethod = "server/discover";
static constexpr std::string_view kSubscriptionsListenMethod = "subscriptions/listen";
static constexpr std::string_view kToolsListMethod = "tools/list";
static constexpr std::string_view kToolsCallMethod = "tools/call";
static constexpr std::string_view kResourcesListMethod = "resources/list";
static constexpr std::string_view kResourcesReadMethod = "resources/read";
static constexpr std::string_view kResourcesTemplatesListMethod = "resources/templates/list";
static constexpr std::string_view kPromptsListMethod = "prompts/list";
static constexpr std::string_view kPromptsGetMethod = "prompts/get";
static constexpr std::string_view kRootsListMethod = "roots/list";
static constexpr std::string_view kSamplingCreateMessageMethod = "sampling/createMessage";
static constexpr std::string_view kElicitationCreateMethod = "elicitation/create";
static constexpr std::string_view kTasksGetMethod = "tasks/get";
static constexpr std::string_view kTasksUpdateMethod = "tasks/update";
static constexpr std::string_view kTasksResultMethod = "tasks/result";
static constexpr std::string_view kTasksListMethod = "tasks/list";
static constexpr std::string_view kTasksCancelMethod = "tasks/cancel";
static constexpr std::string_view kTasksStatusNotificationMethod = "notifications/tasks/status";
static constexpr std::string_view kRootsListChangedNotificationMethod = "notifications/roots/list_changed";
static constexpr std::string_view kElicitationCompleteNotificationMethod = "notifications/elicitation/complete";
static constexpr std::string_view kToolsListChangedNotificationMethod = "notifications/tools/list_changed";
static constexpr std::string_view kResourcesListChangedNotificationMethod = "notifications/resources/list_changed";
static constexpr std::string_view kPromptsListChangedNotificationMethod = "notifications/prompts/list_changed";

static constexpr std::string_view kAuthContextFingerprintSalt = "mcp-sdk-auth-context";

static constexpr std::size_t kClientAsyncWorkerCount = 4U;
static constexpr std::size_t kClientCallbackWorkerCount = 1U;
static constexpr auto kAsyncCallbackPollInterval = std::chrono::milliseconds {10};
// Bounds for the era probe: a silent legacy peer must not hang start() or
// the first request forever.
static constexpr auto kDiscoverProbeTimeout = std::chrono::milliseconds {5000};
// Bound for peer-supplied error data quoted in an exception message.
static constexpr std::size_t kMaxQuotedErrorDataBytes = 512U;

inline auto suppressException() noexcept -> void {}

enum class ClientThreadRole : std::uint8_t
{
  kAsyncWorker,
  kCallbackWorker,
  kSubscriptionWorker,
  kStdioReader,
  kTransportInbound,
};

struct OwnedClientFrame
{
  const Client *client = nullptr;
  ClientThreadRole role = ClientThreadRole::kAsyncWorker;
  OwnedClientFrame *previous = nullptr;
};

auto currentOwnedClientFrame() noexcept -> OwnedClientFrame *&
{
  thread_local OwnedClientFrame *head = nullptr;
  return head;
}

class ClientOwnedThreadGuard
{
public:
  ClientOwnedThreadGuard(const Client &client, ClientThreadRole role) noexcept
    : frame_ {&client, role, currentOwnedClientFrame()}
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

auto hasThreadRoleFor(const Client *client, ClientThreadRole role) noexcept -> bool
{
  for (const OwnedClientFrame *frame = currentOwnedClientFrame(); frame != nullptr; frame = frame->previous)
  {
    if (frame->client == client && frame->role == role)
    {
      return true;
    }
  }
  return false;
}

auto isCurrentThreadOwnedBy(const Client *client) noexcept -> bool
{
  for (const OwnedClientFrame *frame = currentOwnedClientFrame(); frame != nullptr; frame = frame->previous)
  {
    if (frame->client == client)
    {
      return true;
    }
  }
  return false;
}

// Deterministic deferred-destruction facility for the rare case where user code
// drops the last shared_ptr<Client> from inside a client-owned thread (which
// cannot join itself). Unlike a static boost::asio::thread_pool, the worker
// exits as soon as the queue drains (no idle background thread) and never
// abandons queued clients at teardown. Callers may also invoke
// Client::waitForDeferredDeletions() to join all deferred destructions before
// main() exits.
class DeferredClientReaper : public std::enable_shared_from_this<DeferredClientReaper>
{
public:
  static auto createStandalone() -> std::shared_ptr<DeferredClientReaper>
  {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Private constructor
    return std::shared_ptr<DeferredClientReaper>(new DeferredClientReaper());
  }

  static auto sharedInstance() -> std::shared_ptr<DeferredClientReaper>
  {
    if (exitGuardDestroyed().load(std::memory_order_acquire))
    {
      // Static exit guard already ran; hand back a standalone reaper owned by
      // the caller/deleter instead of touching a destroyed static object.
      return createStandalone();
    }

    struct ReaperHolder
    {
      std::shared_ptr<DeferredClientReaper> reaper = DeferredClientReaper::createStandalone();

      ReaperHolder() = default;
      ReaperHolder(const ReaperHolder &) = delete;
      auto operator=(const ReaperHolder &) -> ReaperHolder & = delete;
      ReaperHolder(ReaperHolder &&) = delete;
      auto operator=(ReaperHolder &&) -> ReaperHolder & = delete;

      ~ReaperHolder() noexcept
      {
        if (reaper)
        {
          try
          {
            reaper->drain();
          }
          catch (...)
          {
            suppressException();
          }
        }
        exitGuardDestroyed().store(true, std::memory_order_release);
        reaper.reset();
      }
    };

    static const ReaperHolder holder;
    return holder.reaper;
  }

  static auto drainGlobalIfAlive() -> void
  {
    if (exitGuardDestroyed().load(std::memory_order_acquire))
    {
      return;
    }
    sharedInstance()->drain();
  }

  auto enqueue(const Client *client) noexcept -> void
  {
    std::thread previousWorker;
    {
      const std::scoped_lock lock(mutex_);
      queue_.push_back(client);
      ++pendingCount_;
      if (!workerActive_)
      {
        previousWorker = std::move(worker_);
        workerActive_ = true;
        try
        {
          // Keep the reaper alive for the lifetime of the worker thread so a
          // static-teardown drop after ReaperHolder has run never destroys the
          // reaper on the client-owned thread that called enqueue().
          std::shared_ptr<DeferredClientReaper> self = shared_from_this();
          worker_ = std::thread([self = std::move(self)]() noexcept -> void { self->run(); });
        }
        catch (...)
        {
          workerActive_ = false;
          suppressException();
        }
      }
    }

    if (previousWorker.joinable())
    {
      try
      {
        previousWorker.join();
      }
      catch (...)
      {
        suppressException();
      }
    }
  }

  auto drain() -> void
  {
    if (isCurrentReaperWorker())
    {
      return;
    }

    const std::scoped_lock drainLock(drainMutex_);
    for (;;)
    {
      std::thread finishedWorker;
      const Client *fallbackClient = nullptr;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        idleCv_.wait(lock, [this]() -> bool { return !workerActive_; });
        finishedWorker = std::move(worker_);
        if (!queue_.empty())
        {
          // Thread spawn previously failed under resource exhaustion: drain
          // the remaining entry on the calling (non-worker) thread.
          fallbackClient = queue_.front();
          queue_.pop_front();
          --pendingCount_;
        }
      }

      if (finishedWorker.joinable())
      {
        finishedWorker.join();
      }

      if (fallbackClient != nullptr)
      {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Fallback cleanup when worker spawn failed
        delete fallbackClient;
        continue;
      }

      return;
    }
  }

  ~DeferredClientReaper() noexcept
  {
    if (worker_.joinable() && worker_.get_id() == std::this_thread::get_id())
    {
      // Reachable only when the static exit guard already finished and the
      // final queued Client finished tearing down on this reaper thread; the
      // thread is returning immediately to OS exit and cannot join itself.
      worker_.detach();
      return;
    }

    try
    {
      drain();
    }
    catch (...)
    {
      suppressException();
    }
  }

  DeferredClientReaper(const DeferredClientReaper &) = delete;
  auto operator=(const DeferredClientReaper &) -> DeferredClientReaper & = delete;
  DeferredClientReaper(DeferredClientReaper &&) = delete;
  auto operator=(DeferredClientReaper &&) -> DeferredClientReaper & = delete;

private:
  DeferredClientReaper() = default;

  static auto exitGuardDestroyed() noexcept -> std::atomic<bool> &
  {
    static std::atomic<bool> destroyed {false};
    return destroyed;
  }

  static auto isCurrentReaperWorker() noexcept -> bool &
  {
    thread_local bool inReaperWorker = false;
    return inReaperWorker;
  }

  class ReaperWorkerScope
  {
  public:
    ReaperWorkerScope() noexcept
      : previous_(isCurrentReaperWorker())
    {
      isCurrentReaperWorker() = true;
    }

    ~ReaperWorkerScope() noexcept { isCurrentReaperWorker() = previous_; }

    ReaperWorkerScope(const ReaperWorkerScope &) = delete;
    auto operator=(const ReaperWorkerScope &) -> ReaperWorkerScope & = delete;
    ReaperWorkerScope(ReaperWorkerScope &&) = delete;
    auto operator=(ReaperWorkerScope &&) -> ReaperWorkerScope & = delete;

  private:
    bool previous_ = false;
  };

  auto run() noexcept -> void
  {
    const ReaperWorkerScope workerScope;
    for (;;)
    {
      const Client *client = nullptr;
      {
        const std::scoped_lock lock(mutex_);
        if (queue_.empty())
        {
          workerActive_ = false;
          idleCv_.notify_all();
          return;
        }
        client = queue_.front();
        queue_.pop_front();
      }

      try
      {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Intentional deferred destruction off worker thread
        delete client;
      }
      catch (...)
      {
        suppressException();
      }

      {
        const std::scoped_lock lock(mutex_);
        --pendingCount_;
      }
    }
  }

  std::mutex drainMutex_;
  std::mutex mutex_;
  std::condition_variable idleCv_;
  std::deque<const Client *> queue_;
  std::size_t pendingCount_ = 0;
  bool workerActive_ = false;
  std::thread worker_;
};

static auto makeReadyResponseFuture(jsonrpc::Response response) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

static auto makeFailedResponseFuture(std::exception_ptr failure) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_exception(std::move(failure));
  return promise.get_future();
}

static auto describeException(const std::exception_ptr &failure) -> std::string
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
    return "unknown error";
  }
}

// JSON-RPC error data for an exception message: strings as is, anything else
// serialized; cut at kMaxQuotedErrorDataBytes.
static auto quoteErrorData(const jsonrpc::JsonValue &data) -> std::string
{
  std::string text = data.is_string() ? data.as<std::string>() : data.to_string();
  if (text.size() > kMaxQuotedErrorDataBytes)
  {
    text.resize(kMaxQuotedErrorDataBytes);
    text += "...";
  }

  return text;
}

// Opaque, non-reversible fingerprint of the transport credentials used to
// scope private cache entries. The raw token is never stored or used as a
// cache key.
static auto makeAuthContextFingerprint(const std::string &token) -> std::string
{
  const std::size_t hash = std::hash<std::string> {}(token + std::string(kAuthContextFingerprintSalt));
  std::ostringstream stream;
  stream << "fp:" << std::hex << hash;
  return stream.str();
}

struct Client::SendAuthContextCapture
{
  class Scope
  {
  public:
    explicit Scope(SendAuthContextCapture *capture) noexcept
      : previous_(currentSlot())
    {
      currentSlot() = capture;
    }

    ~Scope() noexcept { currentSlot() = previous_; }

    Scope(const Scope &) = delete;
    auto operator=(const Scope &) -> Scope & = delete;
    Scope(Scope &&) = delete;
    auto operator=(Scope &&) -> Scope & = delete;

  private:
    SendAuthContextCapture *previous_ = nullptr;
  };

  static auto recordActive(std::string value) -> void
  {
    if (SendAuthContextCapture *capture = currentSlot(); capture != nullptr)
    {
      capture->record(std::move(value));
    }
  }

  static auto markActiveUncacheable() -> void
  {
    if (SendAuthContextCapture *capture = currentSlot(); capture != nullptr)
    {
      capture->markUncacheable();
    }
  }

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

private:
  static auto currentSlot() noexcept -> SendAuthContextCapture *&
  {
    thread_local SendAuthContextCapture *slot = nullptr;
    return slot;
  }
};

struct Client::ActiveSubscription
{
  jsonrpc::RequestId id;
  std::string idKey;
  SubscriptionStreamEnd onStreamEnd;
  std::shared_ptr<boost::asio::steady_timer> timeoutTimer;
  std::weak_ptr<SubscriptionWorker> worker;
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

struct Client::SubscriptionWorker
{
  std::thread thread;
  std::atomic<bool> done {false};
  std::atomic<bool> cancelled {false};
};
struct Client::DrainedSubscriptions
{
  std::vector<std::shared_ptr<ActiveSubscription>> active;
  std::unordered_map<std::string, jsonrpc::NotificationHandler> handlers;
};
namespace
{

/// Converts a listen request id to the demux map key used by
/// Client::handleNotification (string ids verbatim, integers as decimal).
auto subscriptionIdKey(const jsonrpc::RequestId &id) -> std::string  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (std::holds_alternative<std::int64_t>(id))
  {
    return std::to_string(std::get<std::int64_t>(id));
  }
  return std::get<std::string>(id);
}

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

class ActiveListenCancelScope
{
public:
  explicit ActiveListenCancelScope(const std::atomic<bool> *cancelledFlag) noexcept
    : previous_(currentSlot())
  {
    currentSlot() = cancelledFlag;
  }

  ~ActiveListenCancelScope() noexcept { currentSlot() = previous_; }

  ActiveListenCancelScope(const ActiveListenCancelScope &) = delete;
  auto operator=(const ActiveListenCancelScope &) -> ActiveListenCancelScope & = delete;
  ActiveListenCancelScope(ActiveListenCancelScope &&) = delete;
  auto operator=(ActiveListenCancelScope &&) -> ActiveListenCancelScope & = delete;

  [[nodiscard]] static auto isCurrentCancelled() noexcept -> bool
  {
    const std::atomic<bool> *flag = currentSlot();
    return flag != nullptr && flag->load(std::memory_order_acquire);
  }

private:
  static auto currentSlot() noexcept -> const std::atomic<bool> *&
  {
    thread_local const std::atomic<bool> *slot = nullptr;
    return slot;
  }

  const std::atomic<bool> *previous_ = nullptr;
};

/// The application's token provider as the HTTP transport sees it: every
/// exception it throws leaves as an AuthorizationFailure, so a failed send can
/// be told apart from a legacy server's answer (Client::dispatchOutboundMessage).
class AuthorizationMarkingTokenProvider final : public auth::AccessTokenProvider
{
public:
  explicit AuthorizationMarkingTokenProvider(std::shared_ptr<auth::AccessTokenProvider> provider,
                                             std::function<void(const std::optional<std::string> &)> onTokenAcquired = {},
                                             std::function<void()> onTokenTorn = {})
    : provider_(std::move(provider))
    , onTokenAcquired_(std::move(onTokenAcquired))
    , onTokenTorn_(std::move(onTokenTorn))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    if (ActiveListenCancelScope::isCurrentCancelled())
    {
      throw std::runtime_error("subscriptions/listen was cancelled");
    }

    std::optional<std::string> token;
    try
    {
      // Prefer an atomic (token, authorizationContext) snapshot when the
      // underlying provider implements it so concurrent rotations cannot pair
      // an old token with a new context key.
      if (std::optional<TokenWithContext> snapshot = provider_->accessTokenWithContext(); snapshot.has_value())
      {
        if (onTokenAcquired_)
        {
          onTokenAcquired_(snapshot->authorizationContext);
        }
        token = std::move(snapshot->token);
      }
      else
      {
        // Fallback for custom AccessTokenProvider subclasses that do not override
        // accessTokenWithContext(): detect any overlapping handleUnauthorized()
        // call without holding locks across I/O, and fail closed (do not cache)
        // if a concurrent rotation may have torn the (token, context) pair.
        const std::uint64_t activeBefore = activeUnauthorizedCalls_.load(std::memory_order_acquire);
        const std::uint64_t completedBefore = completedUnauthorizedCalls_.load(std::memory_order_acquire);
        token = provider_->accessToken();
        const std::optional<std::string> context = provider_->authorizationContext();
        const std::uint64_t activeAfter = activeUnauthorizedCalls_.load(std::memory_order_acquire);
        const std::uint64_t completedAfter = completedUnauthorizedCalls_.load(std::memory_order_acquire);
        if (activeBefore != 0U || activeAfter != 0U || completedBefore != completedAfter)
        {
          if (onTokenTorn_)
          {
            onTokenTorn_();
          }
        }
        else if (onTokenAcquired_)
        {
          onTokenAcquired_(context);
        }
      }
    }
    catch (...)
    {
      if (ActiveListenCancelScope::isCurrentCancelled())
      {
        throw std::runtime_error("subscriptions/listen was cancelled");
      }
      throw AuthorizationFailure(std::current_exception());
    }

    if (ActiveListenCancelScope::isCurrentCancelled())
    {
      throw std::runtime_error("subscriptions/listen was cancelled");
    }
    return token;
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    try
    {
      return provider_->accessTokenWithContext();
    }
    catch (...)
    {
      throw AuthorizationFailure(std::current_exception());
    }
  }

  auto handleUnauthorized(const auth::AccessTokenRejection &rejection) -> void override
  {
    struct UnauthorizedScope
    {
      std::atomic<std::uint64_t> &active;
      std::atomic<std::uint64_t> &completed;

      UnauthorizedScope(std::atomic<std::uint64_t> &activeRef, std::atomic<std::uint64_t> &completedRef) noexcept
        : active(activeRef)
        , completed(completedRef)
      {
        active.fetch_add(1U, std::memory_order_acq_rel);
      }

      ~UnauthorizedScope() noexcept
      {
        completed.fetch_add(1U, std::memory_order_release);
        active.fetch_sub(1U, std::memory_order_acq_rel);
      }

      UnauthorizedScope(const UnauthorizedScope &) = delete;
      auto operator=(const UnauthorizedScope &) -> UnauthorizedScope & = delete;
      UnauthorizedScope(UnauthorizedScope &&) = delete;
      auto operator=(UnauthorizedScope &&) -> UnauthorizedScope & = delete;
    };

    const UnauthorizedScope scope(activeUnauthorizedCalls_, completedUnauthorizedCalls_);
    try
    {
      provider_->handleUnauthorized(rejection);
    }
    catch (...)
    {
      throw AuthorizationFailure(std::current_exception());
    }
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return provider_->authorizationContext(); }

private:
  std::shared_ptr<auth::AccessTokenProvider> provider_;
  std::function<void(const std::optional<std::string> &)> onTokenAcquired_;
  std::function<void()> onTokenTorn_;
  std::atomic<std::uint64_t> activeUnauthorizedCalls_ {0};
  std::atomic<std::uint64_t> completedUnauthorizedCalls_ {0};
};
}  // namespace
// Highest version usable in a legacy initialize handshake. The stateless
// revision (2026-07-28) is excluded: it defines no initialize/initialized
// handshake, so proposing it would break exact legacy behavior.
static auto latestLegacySupportedVersion(const std::vector<std::string> &supportedVersions) -> std::string
{
  std::string best;
  for (const auto &version : supportedVersions)
  {
    if (version == kStatelessProtocolVersion)
    {
      continue;
    }

    if (best.empty() || version > best)
    {
      best = version;
    }
  }

  if (best.empty())
  {
    return std::string(sdk::kProtocolVersion20251125);
  }

  return best;
}

// The revisions a stateless (2026-07-28 and later) exchange may select. The
// handshake-based revisions are left out: they have no per-request metadata, so
// a modern request or a -32022 retry must never be labelled with one. Revision
// names are ISO dates, which order as text.
static auto clientSupportedStatelessProtocolVersions() -> std::vector<std::string>
{
  std::vector<std::string> versions;
  for (const std::string_view version : sdk::kSupportedProtocolVersions)
  {
    if (version >= kStatelessProtocolVersion)
    {
      versions.emplace_back(version);
    }
  }

  return versions;
}

auto selectMutualProtocolVersion(const std::vector<std::string> &serverSupported, const std::vector<std::string> &clientSupported) -> std::optional<std::string>
{
  std::optional<std::string> best;
  for (const auto &version : serverSupported)
  {
    const bool clientHas = std::find(clientSupported.begin(), clientSupported.end(), version) != clientSupported.end();
    if (!clientHas)
    {
      continue;
    }

    if (!best.has_value() || version > *best)
    {
      best = version;
    }
  }

  return best;
}

// Extracts the server's advertised supported protocol versions from an
// UnsupportedProtocolVersionError (-32022) response body.
static auto errorSupportedVersions(const jsonrpc::Response &response) -> std::vector<std::string>
{
  std::vector<std::string> versions;
  if (!std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    return versions;
  }

  const auto &error = std::get<jsonrpc::ErrorResponse>(response).error;
  if (error.code != kUnsupportedProtocolVersionErrorCode || !error.data.has_value() || !error.data->is_object())
  {
    return versions;
  }

  const auto &data = *error.data;
  if (!data.contains("supported") || !data["supported"].is_array())
  {
    return versions;
  }

  for (const auto &versionJson : data["supported"].array_range())
  {
    if (versionJson.is_string())
    {
      versions.push_back(versionJson.as<std::string>());
    }
  }

  return versions;
}

static auto parseDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult
{
  if (!result.is_object() || !result.contains("supportedVersions") || !result["supportedVersions"].is_array())
  {
    throw std::runtime_error("Invalid server/discover response: supportedVersions must be an array");
  }

  DiscoverResult parsed;
  parsed.resultType =
    result.contains(sdk::kResultTypeKey) && result[sdk::kResultTypeKey].is_string() ? result[sdk::kResultTypeKey].as<std::string>() : std::string(sdk::kResultTypeComplete);

  parsed.supportedVersions.reserve(result["supportedVersions"].size());
  for (const auto &versionJson : result["supportedVersions"].array_range())
  {
    if (!versionJson.is_string())
    {
      throw std::runtime_error("Invalid server/discover response: supportedVersions entries must be strings");
    }

    parsed.supportedVersions.push_back(versionJson.as<std::string>());
  }

  if (result.contains("capabilities") && result["capabilities"].is_object())
  {
    parsed.capabilities = ::mcp::detail::parseServerCapabilities(result["capabilities"]);
  }

  if (result.contains("_meta") && result["_meta"].is_object())
  {
    parsed.metadata = result["_meta"];
    const auto serverInfoJson = sdk::getMetaServerInfo(parsed.metadata);
    if (serverInfoJson.has_value())
    {
      parsed.serverInfo = ::mcp::detail::parseImplementation(*serverInfoJson, std::string {}, std::string {});
    }
  }

  if (result.contains("instructions") && result["instructions"].is_string())
  {
    parsed.instructions = result["instructions"].as<std::string>();
  }

  return parsed;
}

/**
 * @brief Parsed modern result fields shared by every typed success path.
 *
 * ``resultType`` is "complete" when absent (legacy peers), per the 2026-07-28
 * backward-compatibility rule; when ``enforce`` is set (stateless mode) an
 * absent or malformed resultType is a hard error, and any unrecognized value
 * (anything outside complete/input_required/task) is always rejected.
 */
struct ModernResultFields
{
  std::string resultType;
  std::optional<lifecycle::session::Implementation> serverInfo;
  jsoncons::json meta = jsoncons::json::object();
};

/// F1-07: decides whether a non-core `resultType` value was registered by an
/// extension both peers negotiated for the method being parsed.
using ExtensionResultTypePredicate = std::function<bool(std::string_view)>;

static auto extractModernResultFields(const jsonrpc::JsonValue &result, std::string_view method, bool enforce, const ExtensionResultTypePredicate &isExtensionResultType = {})
  -> ModernResultFields
{
  ModernResultFields fields;

  if (result.contains("_meta") && result["_meta"].is_object())
  {
    fields.meta = result["_meta"];
    const auto serverInfoJson = sdk::getMetaServerInfo(fields.meta);
    if (serverInfoJson.has_value())
    {
      fields.serverInfo = ::mcp::detail::parseImplementation(*serverInfoJson, std::string {}, std::string {});
    }
  }

  if (!result.contains(sdk::kResultTypeKey))
  {
    if (enforce)
    {
      throw std::runtime_error("Invalid '" + std::string(method) + "' response: modern results must include a resultType");
    }

    fields.resultType = std::string(sdk::kResultTypeComplete);
    return fields;
  }

  const auto &typeValue = result[sdk::kResultTypeKey];
  if (!typeValue.is_string() || typeValue.as_string_view().empty())
  {
    if (enforce)
    {
      throw std::runtime_error("Invalid '" + std::string(method) + "' response: resultType must be a non-empty string");
    }

    fields.resultType = std::string(sdk::kResultTypeComplete);
    return fields;
  }

  const std::string_view type = typeValue.as_string_view();
  const bool core = type == sdk::kResultTypeComplete || type == sdk::kResultTypeInputRequired;
  // 2026-07-28 basic/index: "A `resultType` of any value unrecognized by the
  // client MUST be considered invalid." Extension values (the tasks
  // extension's "task" included) are recognized only through the
  // extension registry, for a negotiated extension and this method.
  if (!core && !(isExtensionResultType && isExtensionResultType(type)))
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: unrecognized resultType '" + std::string(type) + "'");
  }

  fields.resultType = std::string(type);
  return fields;
}

template<typename ResultType>
static auto applyResultMetadata(ResultType &parsed, const jsonrpc::JsonValue &result, std::string_view method, bool enforce) -> void
{
  const ModernResultFields fields = extractModernResultFields(result, method, enforce);
  parsed.resultType = fields.resultType;
  parsed.serverInfo = std::move(fields.serverInfo);
}

static auto parseToolDefinition(const jsonrpc::JsonValue &toolJson) -> server::ToolDefinition;

static auto extractResponseId(const jsonrpc::Response &response) -> std::optional<jsonrpc::RequestId>
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    return std::get<jsonrpc::SuccessResponse>(response).id;
  }

  return std::get<jsonrpc::ErrorResponse>(response).id;
}

static auto mcpSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator validator = schema::Validator::loadPinnedMcpSchema();
  return validator;
}

static auto ensureValidResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void
{
  const schema::ValidationResult validationResult = mcpSchemaValidator().validateInstance(result, definitionName);
  if (!validationResult.valid)
  {
    throw std::runtime_error("Schema validation failed for '" + std::string(method) + "' result: " + schema::formatDiagnostics(validationResult));
  }
}

/// The vendored io.modelcontextprotocol/tasks schema (task results).
static auto tasksSchemaValidator() -> const schema::Validator &
{
  static const schema::Validator validator = schema::Validator::loadTasksExtensionSchema();
  return validator;
}

static auto ensureValidTaskResultSchema(const jsonrpc::JsonValue &result, std::string_view definitionName, std::string_view method) -> void
{
  const schema::ValidationResult validationResult = tasksSchemaValidator().validateInstance(result, definitionName);
  if (!validationResult.valid)
  {
    throw std::runtime_error("Schema validation failed for '" + std::string(method) + "' result: " + schema::formatDiagnostics(validationResult));
  }
}

static auto responseToResultOrThrow(const jsonrpc::Response &response, std::string_view method) -> const jsonrpc::JsonValue &
{
  if (std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
    std::ostringstream stream;
    stream << "Request '" << method << "' failed with code " << errorResponse.error.code;
    if (!errorResponse.error.message.empty())
    {
      stream << ": " << errorResponse.error.message;
    }

    if (errorResponse.error.code == static_cast<std::int32_t>(JsonRpcErrorCode::kMissingRequiredClientCapability))
    {
      jsonrpc::JsonValue required = jsonrpc::JsonValue::object();
      if (errorResponse.error.data.has_value() && errorResponse.error.data->is_object() && errorResponse.error.data->contains("requiredCapabilities"))
      {
        required = (*errorResponse.error.data)["requiredCapabilities"];
      }
      throw MissingRequiredCapabilityError(stream.str(), std::move(required));
    }

    throw std::runtime_error(stream.str());
  }

  return std::get<jsonrpc::SuccessResponse>(response).result;
}

static auto parseCursor(const jsonrpc::JsonValue &result, std::string_view method) -> std::optional<std::string>
{
  if (!result.contains("nextCursor"))
  {
    return std::nullopt;
  }

  if (!result["nextCursor"].is_string())
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: nextCursor must be a string when present");
  }

  return result["nextCursor"].as<std::string>();
}

// Validates and parses the caching hints (ttlMs / cacheScope). Modern
// complete cacheable results require both fields; legacy omissions use the
// conservative defaults of immediately stale and private.
static auto parseCacheControl(const jsonrpc::JsonValue &result, bool requireHints) -> server::CacheControl
{
  server::CacheControl cacheControl;

  if (result.contains("ttlMs"))
  {
    if (!result["ttlMs"].is_int64())
    {
      throw std::runtime_error("Invalid cacheable result: ttlMs must be an integer");
    }

    const std::int64_t ttlMs = result["ttlMs"].as<std::int64_t>();
    if (ttlMs < 0)
    {
      cacheControl.ttl = std::chrono::milliseconds(0);
    }
    else
    {
      cacheControl.ttl = std::chrono::milliseconds(ttlMs);
    }
  }
  else if (requireHints)
  {
    throw std::runtime_error("Invalid modern cacheable result: required field ttlMs is missing");
  }

  if (result.contains("cacheScope"))
  {
    if (!result["cacheScope"].is_string())
    {
      throw std::runtime_error("Invalid cacheable result: cacheScope must be a string");
    }

    const auto scope = server::parseCacheScope(result["cacheScope"].as<std::string>());
    if (!scope.has_value())
    {
      throw std::runtime_error(R"(Invalid cacheable result: cacheScope must be "public" or "private")");
    }

    cacheControl.scope = *scope;
  }
  else if (requireHints)
  {
    throw std::runtime_error("Invalid modern cacheable result: required field cacheScope is missing");
  }

  return cacheControl;
}

static auto parseListToolsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListToolsResult
{
  if (!result.contains("tools") || !result["tools"].is_array())
  {
    throw std::runtime_error("Invalid tools/list response: tools must be an array");
  }

  ListToolsResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.tools.reserve(result["tools"].size());
  for (const auto &toolJson : result["tools"].array_range())
  {
    parsedResult.tools.push_back(parseToolDefinition(toolJson));
  }

  return parsedResult;
}

static auto parseToolDefinition(const jsonrpc::JsonValue &toolJson) -> server::ToolDefinition
{
  if (!toolJson.is_object() || !toolJson.contains("name") || !toolJson["name"].is_string() || !toolJson.contains("inputSchema") || !toolJson["inputSchema"].is_object())
  {
    throw std::runtime_error("Invalid tools/list response: tool definition is missing required fields");
  }

  server::ToolDefinition definition;
  definition.name = toolJson["name"].as<std::string>();
  definition.inputSchema = toolJson["inputSchema"];

  if (toolJson.contains("title") && toolJson["title"].is_string())
  {
    definition.title = toolJson["title"].as<std::string>();
  }

  if (toolJson.contains("description") && toolJson["description"].is_string())
  {
    definition.description = toolJson["description"].as<std::string>();
  }

  if (toolJson.contains("icons"))
  {
    definition.icons = toolJson["icons"];
  }

  if (toolJson.contains("outputSchema") && toolJson["outputSchema"].is_object())
  {
    definition.outputSchema = toolJson["outputSchema"];
  }

  if (toolJson.contains("annotations"))
  {
    definition.annotations = toolJson["annotations"];
  }

  if (toolJson.contains("execution"))
  {
    definition.execution = toolJson["execution"];
  }

  if (toolJson.contains("_meta"))
  {
    definition.metadata = toolJson["_meta"];
  }

  return definition;
}

// 2026-07-28 (SEP-2243): clients MUST exclude tools whose x-mcp-header
// annotations violate the mirroring constraints from tools/list. The
// annotation validation predicate lives in the transport layer. Applied in
// stateless mode only (legacy peers predate the annotation concept).
static auto filterToolsWithInvalidHeaderAnnotations(ListToolsResult &parsedResult, bool modern) -> void
{
  if (!modern)
  {
    return;
  }

  std::vector<server::ToolDefinition> filtered;
  filtered.reserve(parsedResult.tools.size());
  for (auto &tool : parsedResult.tools)
  {
    if (transport::http::validateXMcpHeaderAnnotations(tool.inputSchema).empty())
    {
      filtered.push_back(std::move(tool));
    }
  }

  parsedResult.tools = std::move(filtered);
}

static auto parseResourceDefinition(const jsonrpc::JsonValue &resourceJson) -> server::ResourceDefinition
{
  if (!resourceJson.is_object() || !resourceJson.contains("uri") || !resourceJson["uri"].is_string() || !resourceJson.contains("name") || !resourceJson["name"].is_string())
  {
    throw std::runtime_error("Invalid resources/list response: resource definition is missing required fields");
  }

  server::ResourceDefinition definition;
  definition.uri = resourceJson["uri"].as<std::string>();
  definition.name = resourceJson["name"].as<std::string>();

  if (resourceJson.contains("title") && resourceJson["title"].is_string())
  {
    definition.title = resourceJson["title"].as<std::string>();
  }

  if (resourceJson.contains("description") && resourceJson["description"].is_string())
  {
    definition.description = resourceJson["description"].as<std::string>();
  }

  if (resourceJson.contains("icons"))
  {
    definition.icons = resourceJson["icons"];
  }

  if (resourceJson.contains("mimeType") && resourceJson["mimeType"].is_string())
  {
    definition.mimeType = resourceJson["mimeType"].as<std::string>();
  }

  if (resourceJson.contains("size") && (resourceJson["size"].is_uint64() || resourceJson["size"].is_int64()))
  {
    definition.size = resourceJson["size"].as<std::uint64_t>();
  }

  if (resourceJson.contains("annotations"))
  {
    definition.annotations = resourceJson["annotations"];
  }

  if (resourceJson.contains("_meta"))
  {
    definition.metadata = resourceJson["_meta"];
  }

  return definition;
}

static auto parseListResourcesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourcesResult
{
  if (!result.contains("resources") || !result["resources"].is_array())
  {
    throw std::runtime_error("Invalid resources/list response: resources must be an array");
  }

  ListResourcesResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.resources.reserve(result["resources"].size());
  for (const auto &resourceJson : result["resources"].array_range())
  {
    parsedResult.resources.push_back(parseResourceDefinition(resourceJson));
  }

  return parsedResult;
}

static auto parseResourceContent(const jsonrpc::JsonValue &contentJson) -> server::ResourceContent
{
  if (!contentJson.is_object() || !contentJson.contains("uri") || !contentJson["uri"].is_string())
  {
    throw std::runtime_error("Invalid resources/read response: content is missing required uri field");
  }

  server::ResourceContent content;
  content.uri = contentJson["uri"].as<std::string>();

  if (contentJson.contains("mimeType") && contentJson["mimeType"].is_string())
  {
    content.mimeType = contentJson["mimeType"].as<std::string>();
  }

  if (contentJson.contains("annotations"))
  {
    content.annotations = contentJson["annotations"];
  }

  if (contentJson.contains("_meta"))
  {
    content.metadata = contentJson["_meta"];
  }

  if (contentJson.contains("text") && contentJson["text"].is_string())
  {
    content.kind = server::ResourceContentKind::kText;
    content.value = contentJson["text"].as<std::string>();
    return content;
  }

  if (contentJson.contains("blob") && contentJson["blob"].is_string())
  {
    content.kind = server::ResourceContentKind::kBlobBase64;
    content.value = contentJson["blob"].as<std::string>();
    return content;
  }

  throw std::runtime_error("Invalid resources/read response: content must include either text or blob");
}

static auto parseReadResourcePage(const jsonrpc::JsonValue &result, bool requireHints) -> ReadResourceResult
{
  if (!result.contains("contents") || !result["contents"].is_array())
  {
    throw std::runtime_error("Invalid resources/read response: contents must be an array");
  }

  ReadResourceResult parsedResult;
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.contents.reserve(result["contents"].size());
  for (const auto &contentJson : result["contents"].array_range())
  {
    parsedResult.contents.push_back(parseResourceContent(contentJson));
  }

  return parsedResult;
}

static auto parseResourceTemplateDefinition(const jsonrpc::JsonValue &templateJson) -> server::ResourceTemplateDefinition
{
  if (!templateJson.is_object() || !templateJson.contains("uriTemplate") || !templateJson["uriTemplate"].is_string() || !templateJson.contains("name")
      || !templateJson["name"].is_string())
  {
    throw std::runtime_error("Invalid resources/templates/list response: resource template is missing required fields");
  }

  server::ResourceTemplateDefinition definition;
  definition.uriTemplate = templateJson["uriTemplate"].as<std::string>();
  definition.name = templateJson["name"].as<std::string>();

  if (templateJson.contains("title") && templateJson["title"].is_string())
  {
    definition.title = templateJson["title"].as<std::string>();
  }

  if (templateJson.contains("description") && templateJson["description"].is_string())
  {
    definition.description = templateJson["description"].as<std::string>();
  }

  if (templateJson.contains("icons"))
  {
    definition.icons = templateJson["icons"];
  }

  if (templateJson.contains("mimeType") && templateJson["mimeType"].is_string())
  {
    definition.mimeType = templateJson["mimeType"].as<std::string>();
  }

  if (templateJson.contains("annotations"))
  {
    definition.annotations = templateJson["annotations"];
  }

  if (templateJson.contains("_meta"))
  {
    definition.metadata = templateJson["_meta"];
  }

  return definition;
}

static auto parsePromptArgument(const jsonrpc::JsonValue &argumentJson) -> server::PromptArgumentDefinition
{
  if (!argumentJson.is_object() || !argumentJson.contains("name") || !argumentJson["name"].is_string())
  {
    throw std::runtime_error("Invalid prompts/list response: prompt argument is missing required name field");
  }

  server::PromptArgumentDefinition argument;
  argument.name = argumentJson["name"].as<std::string>();

  if (argumentJson.contains("title") && argumentJson["title"].is_string())
  {
    argument.title = argumentJson["title"].as<std::string>();
  }

  if (argumentJson.contains("description") && argumentJson["description"].is_string())
  {
    argument.description = argumentJson["description"].as<std::string>();
  }

  if (argumentJson.contains("required") && argumentJson["required"].is_bool())
  {
    argument.required = argumentJson["required"].as<bool>();
  }

  if (argumentJson.contains("_meta"))
  {
    argument.metadata = argumentJson["_meta"];
  }

  return argument;
}

static auto parseListResourceTemplatesPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListResourceTemplatesResult
{
  if (!result.contains("resourceTemplates") || !result["resourceTemplates"].is_array())
  {
    throw std::runtime_error("Invalid resources/templates/list response: resourceTemplates must be an array");
  }

  ListResourceTemplatesResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.resourceTemplates.reserve(result["resourceTemplates"].size());
  for (const auto &templateJson : result["resourceTemplates"].array_range())
  {
    parsedResult.resourceTemplates.push_back(parseResourceTemplateDefinition(templateJson));
  }

  return parsedResult;
}

static auto parsePromptDefinition(const jsonrpc::JsonValue &promptJson) -> server::PromptDefinition
{
  if (!promptJson.is_object() || !promptJson.contains("name") || !promptJson["name"].is_string())
  {
    throw std::runtime_error("Invalid prompts/list response: prompt definition is missing required name field");
  }

  server::PromptDefinition definition;
  definition.name = promptJson["name"].as<std::string>();

  if (promptJson.contains("title") && promptJson["title"].is_string())
  {
    definition.title = promptJson["title"].as<std::string>();
  }

  if (promptJson.contains("description") && promptJson["description"].is_string())
  {
    definition.description = promptJson["description"].as<std::string>();
  }

  if (promptJson.contains("icons"))
  {
    definition.icons = promptJson["icons"];
  }

  if (promptJson.contains("arguments"))
  {
    if (!promptJson["arguments"].is_array())
    {
      throw std::runtime_error("Invalid prompts/list response: prompt arguments must be an array when present");
    }

    for (const auto &argumentJson : promptJson["arguments"].array_range())
    {
      definition.arguments.push_back(parsePromptArgument(argumentJson));
    }
  }

  if (promptJson.contains("_meta"))
  {
    definition.metadata = promptJson["_meta"];
  }

  return definition;
}

static auto parseListPromptsPage(const jsonrpc::JsonValue &result, std::string_view method, bool requireHints) -> ListPromptsResult
{
  if (!result.contains("prompts") || !result["prompts"].is_array())
  {
    throw std::runtime_error("Invalid prompts/list response: prompts must be an array");
  }

  ListPromptsResult parsedResult;
  parsedResult.nextCursor = parseCursor(result, method);
  parsedResult.cacheControl = parseCacheControl(result, requireHints);
  parsedResult.prompts.reserve(result["prompts"].size());
  for (const auto &promptJson : result["prompts"].array_range())
  {
    parsedResult.prompts.push_back(parsePromptDefinition(promptJson));
  }

  return parsedResult;
}

static auto parsePromptMessage(const jsonrpc::JsonValue &messageJson) -> server::PromptMessage
{
  if (!messageJson.is_object() || !messageJson.contains("role") || !messageJson["role"].is_string() || !messageJson.contains("content") || !messageJson["content"].is_object())
  {
    throw std::runtime_error("Invalid prompts/get response: message must include role and object content");
  }

  server::PromptMessage message;
  message.role = messageJson["role"].as<std::string>();
  message.content = messageJson["content"];
  return message;
}

static auto ensureServerCapabilityAvailable(const Client &client, std::string_view capabilityName, std::string_view method) -> void
{
  const auto negotiatedCapabilities = client.negotiatedServerCapabilities();
  if (!negotiatedCapabilities.has_value())
  {
    return;
  }

  if (negotiatedCapabilities->hasCapability(capabilityName))
  {
    return;
  }

  throw lifecycle::session::CapabilityError("Server capability '" + std::string(capabilityName) + "' is required for method '" + std::string(method) + "'");
}

static auto makeRootsUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Roots not supported"), requestId);
}

static auto makeSamplingUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Sampling not supported"), requestId);
}

static auto makeSamplingInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId);
}

static auto makeElicitationUnsupportedResponse(const jsonrpc::RequestId &requestId, const std::string &reason) -> jsonrpc::Response
{
  jsonrpc::JsonValue errorData = jsonrpc::JsonValue::object();
  errorData["reason"] = reason;
  return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::move(errorData), "Elicitation not supported"), requestId);
}

static auto makeElicitationInvalidParamsResponse(const jsonrpc::RequestId &requestId, std::string message) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, std::move(message)), requestId);
}

static auto toActionString(ElicitationAction action) -> const char *
{
  switch (action)
  {
    case ElicitationAction::kAccept:
      return "accept";
    case ElicitationAction::kDecline:
      return "decline";
    case ElicitationAction::kCancel:
      return "cancel";
  }

  return "cancel";
}

class SubprocessStdioClientTransport final : public transport::Transport
{
public:
  SubprocessStdioClientTransport(transport::StdioClientOptions options,
                                 std::function<void(const jsonrpc::Message &)> inboundMessageHandler,
                                 ErrorReporter errorReporter = {},
                                 std::function<void()> onDisconnected = {},
                                 const Client *ownerClient = nullptr)
    : options_(std::move(options))
    , inboundMessageHandler_(std::move(inboundMessageHandler))
    , errorReporter_(std::move(errorReporter))
    , onDisconnected_(std::move(onDisconnected))
    , ownerClient_(ownerClient)
  {
    if (options_.executablePath.empty())
    {
      throw std::invalid_argument("StdioClientOptions.executablePath must not be empty");
    }
  }

  ~SubprocessStdioClientTransport() noexcept override
  {
    try
    {
      stop();
    }
    catch (...)
    {
      // Suppress exceptions from destructor - noexcept guarantee
      suppressException();
    }
  }

  SubprocessStdioClientTransport(const SubprocessStdioClientTransport &) = delete;
  auto operator=(const SubprocessStdioClientTransport &) -> SubprocessStdioClientTransport & = delete;
  SubprocessStdioClientTransport(SubprocessStdioClientTransport &&) = delete;
  auto operator=(SubprocessStdioClientTransport &&) -> SubprocessStdioClientTransport & = delete;

  auto attach(std::weak_ptr<lifecycle::Session> session) -> void override
  {
    const std::scoped_lock lock(mutex_);
    attachedSession_ = std::move(session);
  }

  auto start() -> void override
  {
    const std::scoped_lock lock(mutex_);
    if (running_.exchange(true))
    {
      // Already running - idempotent start()
      return;
    }
    disconnectedNotified_.store(false);

    transport::StdioSubprocessSpawnOptions spawnOptions;
    spawnOptions.argv.push_back(options_.executablePath);
    spawnOptions.argv.insert(spawnOptions.argv.end(), options_.arguments.begin(), options_.arguments.end());
    spawnOptions.envOverrides = options_.environment;
    spawnOptions.stderrMode = transport::StdioClientStderrMode::kCapture;
    spawnOptions.errorReporter = errorReporter_;

    subprocess_ = transport::StdioTransport::spawnSubprocess(spawnOptions);
    if (!subprocess_.valid())
    {
      running_.store(false);
      throw std::runtime_error("Failed to spawn stdio subprocess transport");
    }

    readerLoop_ = std::make_unique<::mcp::detail::InboundLoop>(
      [this]() noexcept -> void
      {
        try
        {
          readerLoop();
        }
        catch (...)
        {
          reportCurrentException(errorReporter_, "SubprocessStdioClientTransport::readerLoop");
        }
      });
    readerLoop_->start();
  }

  auto stop() noexcept -> void override
  {
    running_.store(false);

    // Never self-join or lock stopMutex_ from inside our own reader thread:
    // close stdin so the subprocess unwinds; the non-reader stop() / destructor
    // (or DeferredClientReaper) performs shutdown() and readerLoop_->join().
    if (isCurrentReaderThread(this))
    {
      try
      {
        const std::scoped_lock writeLock(writeMutex_);
        if (subprocess_.valid())
        {
          subprocess_.closeStdin();
        }
      }
      catch (...)
      {
        suppressException();
      }
      return;
    }

    // Serialize teardown so concurrent stop() calls and unexpected-disconnect
    // races ALWAYS wait until subprocess_.shutdown() and readerLoop_->join()
    // have completely finished before returning.
    const std::scoped_lock stopLock(stopMutex_);

    std::unique_ptr<::mcp::detail::InboundLoop> readerLoop;
    {
      const std::scoped_lock lock(mutex_);
      readerLoop = std::move(readerLoop_);
    }

    try
    {
      if (readerLoop)
      {
        readerLoop->stop();
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      const std::scoped_lock writeLock(writeMutex_);
      if (subprocess_.valid())
      {
        subprocess_.closeStdin();
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      if (subprocess_.valid())
      {
        static_cast<void>(subprocess_.shutdown());
      }
    }
    catch (...)
    {
      suppressException();
    }

    try
    {
      if (readerLoop)
      {
        readerLoop->join();
      }
    }
    catch (...)
    {
      suppressException();
    }
  }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(jsonrpc::Message message) -> void override
  {
    const std::scoped_lock writeLock(writeMutex_);
    if (!running_.load() || !subprocess_.valid())
    {
      throw std::runtime_error("Stdio subprocess transport must be running before send().");
    }

    jsonrpc::EncodeOptions encodeOptions;
    encodeOptions.disallowEmbeddedNewlines = true;
    subprocess_.writeLine(jsonrpc::serializeMessage(message, encodeOptions));
  }

private:
  struct ReaderThreadFrame
  {
    const SubprocessStdioClientTransport *transport = nullptr;
    ReaderThreadFrame *previous = nullptr;
  };

  static auto currentReaderFrame() noexcept -> ReaderThreadFrame *&
  {
    thread_local ReaderThreadFrame *head = nullptr;
    return head;
  }

  static auto isCurrentReaderThread(const SubprocessStdioClientTransport *transport) noexcept -> bool
  {
    for (const ReaderThreadFrame *frame = currentReaderFrame(); frame != nullptr; frame = frame->previous)
    {
      if (frame->transport == transport)
      {
        return true;
      }
    }
    return false;
  }

  class ReaderThreadGuard
  {
  public:
    explicit ReaderThreadGuard(const SubprocessStdioClientTransport *transport) noexcept
      : frame_ {transport, currentReaderFrame()}
    {
      currentReaderFrame() = &frame_;
    }

    ~ReaderThreadGuard() noexcept { currentReaderFrame() = frame_.previous; }

    ReaderThreadGuard(const ReaderThreadGuard &) = delete;
    auto operator=(const ReaderThreadGuard &) -> ReaderThreadGuard & = delete;
    ReaderThreadGuard(ReaderThreadGuard &&) = delete;
    auto operator=(ReaderThreadGuard &&) -> ReaderThreadGuard & = delete;

  private:
    ReaderThreadFrame frame_;
  };

  auto notifyUnexpectedDisconnect() noexcept -> void
  {
    const bool wasRunning = running_.exchange(false);
    if (!wasRunning || disconnectedNotified_.exchange(true) || !onDisconnected_)
    {
      return;
    }

    try
    {
      onDisconnected_();
    }
    catch (...)
    {
      reportCurrentException(errorReporter_, "SubprocessStdioClientTransport::onDisconnected");
    }
  }

  auto readerLoop() -> void
  {
    std::optional<ClientOwnedThreadGuard> clientThreadGuard;
    if (ownerClient_ != nullptr)
    {
      clientThreadGuard.emplace(*ownerClient_, ClientThreadRole::kStdioReader);
    }
    const ReaderThreadGuard readerThreadGuard(this);
    while (true)
    {
      std::string line;
      if (!running_.load() || !subprocess_.valid())
      {
        break;
      }

      bool hasLine = false;
      try
      {
        hasLine = subprocess_.readLine(line);
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter_, "SubprocessStdioClientTransport::readLine", error.what());
        notifyUnexpectedDisconnect();
        break;
      }

      if (!hasLine)
      {
        notifyUnexpectedDisconnect();
        break;
      }

      if (line.empty())
      {
        continue;
      }

      if (line.size() > options_.limits.maxMessageSizeBytes)
      {
        continue;
      }

      try
      {
        const jsonrpc::Message inboundMessage = jsonrpc::parseMessage(line);
        if (inboundMessageHandler_)
        {
          inboundMessageHandler_(inboundMessage);
        }
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter_, "SubprocessStdioClientTransport::parseMessage", error.what());
      }
    }
  }

  mutable std::mutex mutex_;
  mutable std::mutex stopMutex_;
  mutable std::mutex writeMutex_;
  std::atomic<bool> running_ {false};
  std::atomic<bool> disconnectedNotified_ {false};
  transport::StdioClientOptions options_;
  std::weak_ptr<lifecycle::Session> attachedSession_;
  transport::StdioSubprocess subprocess_;
  std::unique_ptr<::mcp::detail::InboundLoop> readerLoop_;
  std::function<void(const jsonrpc::Message &)> inboundMessageHandler_;
  ErrorReporter errorReporter_;
  std::function<void()> onDisconnected_;
  const Client *ownerClient_ = nullptr;
};

auto Client::waitForDeferredDeletions() -> void
{
  if (currentOwnedClientFrame() != nullptr || jsonrpc::Router::isCurrentThreadAnyTimeoutWorker())
  {
    throw std::logic_error("Client::waitForDeferredDeletions() cannot be called from a client- or router-owned thread");
  }
  DeferredClientReaper::drainGlobalIfAlive();
}

auto Client::create(lifecycle::session::SessionOptions options) -> std::shared_ptr<Client>
{
  // Capture shared ownership of the process-wide reaper inside each Client's
  // custom deleter so the reaper always outlives every Client regardless of
  // static destruction order, while ReaperHolder deterministically drains at
  // program exit.
  std::shared_ptr<DeferredClientReaper> reaper = DeferredClientReaper::sharedInstance();

  // Extract error reporter before moving options
  sdk::ErrorReporter errorReporter = std::move(options.errorReporter);

  // NOLINTNEXTLINE(modernize-return-braced-init-list)
  return std::shared_ptr<Client>(new Client(std::make_shared<lifecycle::Session>(std::move(options)), std::move(errorReporter)),
                                 [reaper = std::move(reaper)](Client *client) noexcept -> void
                                 {
                                   if (!client)
                                   {
                                     return;
                                   }

                                   // Check thread ownership via thread_local without locking
                                   // client->mutex_ (zero deadlock risk even if called while
                                   // tearing down callbacks, and covers every client-owned
                                   // thread including the stdio reader and router timer).
                                   if (isCurrentThreadOwnedBy(client) || client->router_.isCurrentThreadTimeoutWorker())
                                   {
                                     reaper->enqueue(client);
                                     return;
                                   }

                                   // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) - Intentional deletion in cleanup lambda
                                   delete client;
                                 });
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex initialization required by MCP protocol
Client::Client(std::shared_ptr<lifecycle::Session> session, sdk::ErrorReporter errorReporter)
  : session_(std::move(session))
  , errorReporter_(std::move(errorReporter))
  , router_(
      [errorReporter = errorReporter_]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = errorReporter;
        return opts;
      }())
  , callbackDispatchPool_(std::make_unique<boost::asio::thread_pool>(kClientCallbackWorkerCount))
  , asyncWorkPool_(std::make_unique<boost::asio::thread_pool>(kClientAsyncWorkerCount))
{
  if (!session_)
  {
    throw std::invalid_argument("Client requires a non-null session");
  }

  session_->setRole(lifecycle::session::SessionRole::kClient);

  router_.setOutboundMessageSender([this](const jsonrpc::RequestContext &, jsonrpc::Message message) -> void { dispatchOutboundMessage(std::move(message)); });

  // io.modelcontextprotocol/tasks: `Mcp-Name` carries params.taskId on the
  // task methods (tasks.md "Routing Headers"), and `resultType: "task"` is
  // accepted on tools/call only while both peers negotiated the extension
  // (a CreateTaskResult anywhere else is an invalid response).
  ext::ExtensionDescriptor tasksExtension;
  tasksExtension.id = std::string(util::kTasksExtensionId);
  tasksExtension.methods = {std::string(kTasksGetMethod), std::string(kTasksUpdateMethod), std::string(kTasksCancelMethod)};
  tasksExtension.mcpNameMappings = {
    ext::McpNameMapping {std::string(kTasksGetMethod), "taskId"},
    ext::McpNameMapping {std::string(kTasksUpdateMethod), "taskId"},
    ext::McpNameMapping {std::string(kTasksCancelMethod), "taskId"},
  };
  tasksExtension.resultTypes = {ext::ResultTypeMapping {std::string(util::kTaskResultTypeTask), {std::string(kToolsCallMethod)}}};
  extensionRegistry_.registerExtension(std::move(tasksExtension));

  taskReceiver_ = std::make_shared<util::TaskReceiver>(std::make_shared<util::InMemoryTaskStore>());
  taskReceiver_->setStatusObserver(
    [weakSession = std::weak_ptr<lifecycle::Session>(session_), errorReporter = errorReporter_](const jsonrpc::RequestContext &, const util::Task &task) -> void
    {
      const std::shared_ptr<lifecycle::Session> session = weakSession.lock();
      if (!session)
      {
        return;
      }

      const auto negotiatedParameters = session->negotiatedParameters();
      if (!negotiatedParameters.has_value() || !negotiatedParameters->clientCapabilities().tasks().has_value())
      {
        return;
      }

      if (!session->canSendNotification(kTasksStatusNotificationMethod))
      {
        return;
      }

      try
      {
        session->sendNotification(std::string(kTasksStatusNotificationMethod), util::taskToJson(task));
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter, "Client::taskStatusObserver", error.what());
      }
    });

  router_.registerRequestHandler(std::string(kPingMethod),
                                 [](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 {
                                   jsonrpc::SuccessResponse response;
                                   response.id = request.id;
                                   response.result = jsonrpc::JsonValue::object();
                                   return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
                                 });

  router_.registerRequestHandler(
    std::string(kRootsListMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->roots().has_value())
      {
        return makeReadyResponseFuture(makeRootsUnsupportedResponse(request.id, "Client does not have roots capability"));
      }

      std::optional<RootsProvider> rootsProvider;
      {
        const std::scoped_lock lock(mutex_);
        rootsProvider = rootsProvider_;
      }

      if (!rootsProvider.has_value())
      {
        return makeReadyResponseFuture(makeRootsUnsupportedResponse(request.id, "Client does not have a registered roots provider"));
      }

      std::vector<RootEntry> roots;
      try
      {
        roots = (*rootsProvider)(RootsListContext {context});
      }
      catch (const std::exception &error)
      {
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("roots/list failed: ") + error.what()), request.id));
      }

      jsonrpc::JsonValue rootsJson = jsonrpc::JsonValue::array();
      for (const auto &root : roots)
      {
        if (!::mcp::detail::isFileUri(root.uri))
        {
          return makeReadyResponseFuture(
            jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "roots/list provider returned invalid root URI; expected file://"), request.id));
        }

        jsonrpc::JsonValue rootJson = jsonrpc::JsonValue::object();
        rootJson["uri"] = root.uri;
        if (root.name.has_value())
        {
          rootJson["name"] = *root.name;
        }
        if (root.metadata.has_value())
        {
          rootJson["_meta"] = *root.metadata;
        }

        rootsJson.push_back(std::move(rootJson));
      }

      jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = jsonrpc::JsonValue::object();
      response.result["roots"] = std::move(rootsJson);
      return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
    });

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  router_.registerRequestHandler(
    std::string(kSamplingCreateMessageMethod),
    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->sampling().has_value())
      {
        return makeReadyResponseFuture(makeSamplingUnsupportedResponse(request.id, "Client does not have sampling capability"));
      }

      std::optional<SamplingCreateMessageHandler> samplingCreateMessageHandler;
      {
        const std::scoped_lock lock(mutex_);
        samplingCreateMessageHandler = samplingCreateMessageHandler_;
      }

      if (!samplingCreateMessageHandler.has_value())
      {
        return makeReadyResponseFuture(makeSamplingUnsupportedResponse(request.id, "Client does not have a registered sampling/createMessage handler"));
      }

      const bool samplingTaskSupported = negotiatedCapabilities->tasks().has_value() && negotiatedCapabilities->tasks()->samplingCreateMessage;
      util::TaskAugmentationRequest taskAugmentation;
      if (samplingTaskSupported)
      {
        std::string taskParseError;
        taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
        if (!taskParseError.empty())
        {
          return makeReadyResponseFuture(makeSamplingInvalidParamsResponse(request.id, taskParseError));
        }
      }

      jsonrpc::JsonValue effectiveParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
      if (effectiveParams.is_object() && effectiveParams.contains("task"))
      {
        effectiveParams.erase("task");
      }

      if (const auto semanticError = ::mcp::detail::validateSamplingRequestSemantics(negotiatedCapabilities->sampling()->tools, effectiveParams); semanticError.has_value())
      {
        return makeReadyResponseFuture(makeSamplingInvalidParamsResponse(request.id, *semanticError));
      }

      if (samplingTaskSupported && taskAugmentation.requested)
      {
        util::CreateTaskResult createTaskResult;
        try
        {
          createTaskResult = taskReceiver_->createTask(context, taskAugmentation);
        }
        catch (const std::exception &error)
        {
          return makeReadyResponseFuture(makeSamplingInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what()));
        }

        const std::string taskId = createTaskResult.task.taskId;
        const SamplingCreateMessageHandler taskHandler = *samplingCreateMessageHandler;
        // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
        const jsonrpc::RequestContext taskContext = context;
        // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
        const jsonrpc::JsonValue taskParams = effectiveParams;
        const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;

        const std::function<void()> taskWorker =
          // NOLINTNEXTLINE(bugprone-exception-escape) - Exception handling is intentional
          [taskReceiver, taskId, taskHandler, taskContext, taskParams]() mutable -> void
        {
          jsonrpc::Response taskResponse;
          try
          {
            std::optional<jsonrpc::JsonValue> result = taskHandler(SamplingCreateMessageContext {taskContext}, taskParams);
            if (!result.has_value())
            {
              JsonRpcError rejectionError;
              rejectionError.code = -1;
              rejectionError.message = "User rejected sampling request";
              taskResponse = jsonrpc::makeErrorResponse(std::move(rejectionError), std::int64_t {0});
            }
            else
            {
              ensureValidResultSchema(*result, "CreateMessageResult", kSamplingCreateMessageMethod);
              jsonrpc::SuccessResponse success;
              success.id = std::int64_t {0};
              success.result = std::move(*result);
              taskResponse = std::move(success);
            }
          }
          catch (const std::exception &error)
          {
            taskResponse = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("sampling/createMessage failed: ") + error.what()), std::int64_t {0});
          }

          static_cast<void>(taskReceiver->completeTaskWithResponse(taskContext, taskId, taskResponse, util::TaskStatus::kCompleted));
        };

        if (!postManagedTask(taskWorker))
        {
          static_cast<void>(taskReceiver->cancelTask(taskContext, taskId, std::string("Task cancelled because client is stopping.")));
        }

        jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = util::createTaskResultToJson(createTaskResult);
        return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
      }

      std::optional<jsonrpc::JsonValue> result;
      try
      {
        result = (*samplingCreateMessageHandler)(SamplingCreateMessageContext {context}, effectiveParams);
      }
      catch (const std::exception &error)
      {
        return makeReadyResponseFuture(
          jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("sampling/createMessage failed: ") + error.what()), request.id));
      }

      if (!result.has_value())
      {
        JsonRpcError rejectionError;
        rejectionError.code = -1;
        rejectionError.message = "User rejected sampling request";
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(std::move(rejectionError), request.id));
      }

      ensureValidResultSchema(*result, "CreateMessageResult", kSamplingCreateMessageMethod);

      jsonrpc::SuccessResponse response;
      response.id = request.id;
      response.result = std::move(*result);
      return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
    });

  router_.registerRequestHandler(
    std::string(kElicitationCreateMethod),
    // NOLINTNEXTLINE(readability-function-cognitive-complexity) - Elicitation protocol handling requires multiple branches
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->elicitation().has_value())
      {
        return makeReadyResponseFuture(makeElicitationUnsupportedResponse(request.id, "Client does not have elicitation capability"));
      }

      std::optional<FormElicitationHandler> formElicitationHandler;
      std::optional<UrlElicitationHandler> urlElicitationHandler;
      {
        const std::scoped_lock lock(mutex_);
        formElicitationHandler = formElicitationHandler_;
        urlElicitationHandler = urlElicitationHandler_;
      }

      const jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
      if (!params.is_object())
      {
        return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create requires object params"));
      }

      const bool elicitationTaskSupported = negotiatedCapabilities->tasks().has_value() && negotiatedCapabilities->tasks()->elicitationCreate;
      if (elicitationTaskSupported)
      {
        std::string taskParseError;
        const util::TaskAugmentationRequest taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
        if (!taskParseError.empty())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, taskParseError));
        }

        if (taskAugmentation.requested)
        {
          util::CreateTaskResult createTaskResult;
          try
          {
            createTaskResult = taskReceiver_->createTask(context, taskAugmentation);
          }
          catch (const std::exception &error)
          {
            return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what()));
          }

          const std::string taskId = createTaskResult.task.taskId;

          jsonrpc::Request internalRequest = request;
          internalRequest.id = std::string("elicitation-task-") + taskId;
          if (internalRequest.params.has_value() && internalRequest.params->is_object() && internalRequest.params->contains("task"))
          {
            internalRequest.params->erase("task");
          }

          const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;
          // NOLINTNEXTLINE(performance-unnecessary-copy-initialization) - Copy required for thread capture
          const jsonrpc::RequestContext taskContext = context;
          std::weak_ptr<Client> weakClient;
          try
          {
            weakClient = shared_from_this();
          }
          catch (const std::bad_weak_ptr &)
          {
            weakClient.reset();
          }

          // The worker runs on asyncWorkPool_, which stop() joins before the client is destroyed, so `this` stays
          // valid for as long as it runs. It must not own the client: a worker that dropped the last reference would
          // push the destruction onto the deletion pool, where nothing can wait for it before the process exits.
          const std::function<void()> taskWorker =
            // NOLINTNEXTLINE(bugprone-exception-escape) - Exception handling is intentional
            [this, weakClient, taskReceiver, taskContext, internalRequest, taskId]() mutable -> void
          {
            jsonrpc::Response taskResponse;
            if (!weakClient.expired())
            {
              taskResponse = handleRequest(taskContext, internalRequest).get();
            }
            else
            {
              taskResponse = jsonrpc::makeErrorResponse(
                jsonrpc::makeInternalError(std::nullopt, "Task worker could not continue because the client instance is no longer available"), std::int64_t {0});
            }

            static_cast<void>(taskReceiver->completeTaskWithResponse(taskContext, taskId, taskResponse, util::TaskStatus::kCompleted));
          };

          if (!postManagedTask(taskWorker))
          {
            static_cast<void>(taskReceiver->cancelTask(taskContext, taskId, std::string("Task cancelled because client is stopping.")));
          }

          jsonrpc::SuccessResponse response;
          response.id = request.id;
          response.result = util::createTaskResultToJson(createTaskResult);
          return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
        }
      }

      std::string mode = "form";
      if (params.contains("mode"))
      {
        if (!params["mode"].is_string())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create params.mode must be a string when present"));
        }

        mode = params["mode"].as<std::string>();
      }

      if (mode == "form")
      {
        if (!negotiatedCapabilities->elicitation()->form)
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "Server requested unsupported elicitation mode 'form'"));
        }

        if (!formElicitationHandler.has_value())
        {
          return makeReadyResponseFuture(makeElicitationUnsupportedResponse(request.id, "Client does not have a registered form elicitation handler"));
        }

        if (!params.contains("message") || !params["message"].is_string())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create form mode requires string params.message"));
        }

        if (const auto schemaError = ::mcp::detail::validateFormRequestedSchema(params); schemaError.has_value())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, *schemaError));
        }

        FormElicitationRequest formRequest;
        formRequest.message = params["message"].as<std::string>();
        formRequest.requestedSchema = params["requestedSchema"];
        if (params.contains("_meta"))
        {
          formRequest.metadata = params["_meta"];
        }

        FormElicitationResult formResult;
        try
        {
          formResult = (*formElicitationHandler)(ElicitationCreateContext {context}, formRequest);
        }
        catch (const std::exception &error)
        {
          return makeReadyResponseFuture(
            jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("elicitation/create form handling failed: ") + error.what()), request.id));
        }

        jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
        result["action"] = toActionString(formResult.action);

        if (formResult.action == ElicitationAction::kAccept)
        {
          if (!formResult.content.has_value() || !::mcp::detail::validateFormResultContent(*formResult.content))
          {
            return makeReadyResponseFuture(jsonrpc::makeErrorResponse(
              jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler returned invalid accept content; expected flat primitive object"), request.id));
          }

          if (const auto contentError = ::mcp::detail::validateFormResultContentAgainstSchema(params["requestedSchema"], *formResult.content); contentError.has_value())
          {
            return makeReadyResponseFuture(jsonrpc::makeErrorResponse(
              jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler returned content violating requestedSchema: " + *contentError), request.id));
          }

          result["content"] = *formResult.content;
        }
        else if (formResult.content.has_value())
        {
          return makeReadyResponseFuture(
            jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "elicitation/create form handler must omit content unless action is 'accept'"), request.id));
        }

        ensureValidResultSchema(result, "ElicitResult", kElicitationCreateMethod);

        jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = std::move(result);
        return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
      }

      if (mode == "url")
      {
        if (!negotiatedCapabilities->elicitation()->url)
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "Server requested unsupported elicitation mode 'url'"));
        }

        if (!urlElicitationHandler.has_value())
        {
          return makeReadyResponseFuture(makeElicitationUnsupportedResponse(request.id, "Client does not have a registered URL elicitation handler"));
        }

        if (!params.contains("message") || !params["message"].is_string())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.message"));
        }

        if (!params.contains("url") || !params["url"].is_string())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.url"));
        }

        if (!params.contains("elicitationId") || !params["elicitationId"].is_string())
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires string params.elicitationId"));
        }

        const std::string url = params["url"].as<std::string>();
        if (!::mcp::detail::isValidAbsoluteUrlForElicitation(url))
        {
          return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create url mode requires a valid absolute URL"));
        }

        UrlElicitationRequest urlRequest;
        urlRequest.elicitationId = params["elicitationId"].as<std::string>();
        urlRequest.message = params["message"].as<std::string>();
        urlRequest.url = url;
        if (params.contains("_meta"))
        {
          urlRequest.metadata = params["_meta"];
        }

        UrlElicitationResult urlResult;
        try
        {
          urlResult = (*urlElicitationHandler)(ElicitationCreateContext {context}, urlRequest);
        }
        catch (const std::exception &error)
        {
          return makeReadyResponseFuture(
            jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("elicitation/create url handling failed: ") + error.what()), request.id));
        }

        jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
        result["action"] = toActionString(urlResult.action);
        ensureValidResultSchema(result, "ElicitResult", kElicitationCreateMethod);

        if (urlResult.action == ElicitationAction::kAccept)
        {
          const std::scoped_lock lock(mutex_);
          pendingUrlElicitationIds_.insert(urlRequest.elicitationId);
        }

        jsonrpc::SuccessResponse response;
        response.id = request.id;
        response.result = std::move(result);
        return makeReadyResponseFuture(jsonrpc::Response {std::move(response)});
      }

      return makeReadyResponseFuture(makeElicitationInvalidParamsResponse(request.id, "elicitation/create mode must be 'form' or 'url'"));
    });

  router_.registerRequestHandler(
    std::string(kTasksGetMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value())
      {
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Tasks are not supported by this client"), request.id));
      }

      return makeReadyResponseFuture(taskReceiver_->handleTasksGetRequest(context, request));
    });

  router_.registerRequestHandler(
    std::string(kTasksResultMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value())
      {
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Tasks are not supported by this client"), request.id));
      }

      return makeReadyResponseFuture(taskReceiver_->handleTasksResultRequest(context, request));
    });

  router_.registerRequestHandler(
    std::string(kTasksListMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value() || !negotiatedCapabilities->tasks()->list)
      {
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/list is not supported by this client"), request.id));
      }

      return makeReadyResponseFuture(taskReceiver_->handleTasksListRequest(context, request));
    });

  router_.registerRequestHandler(
    std::string(kTasksCancelMethod),
    [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
    {
      const auto negotiatedCapabilities = negotiatedClientCapabilities();
      if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->tasks().has_value() || !negotiatedCapabilities->tasks()->cancel)
      {
        return makeReadyResponseFuture(jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/cancel is not supported by this client"), request.id));
      }

      return makeReadyResponseFuture(taskReceiver_->handleTasksCancelRequest(context, request));
    });

  router_.registerNotificationHandler(std::string(kElicitationCompleteNotificationMethod),
                                      [this](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
                                      {
                                        if (!notification.params.has_value() || !notification.params->is_object() || !notification.params->contains("elicitationId")
                                            || !(*notification.params)["elicitationId"].is_string())
                                        {
                                          return;
                                        }

                                        const std::string elicitationId = (*notification.params)["elicitationId"].as<std::string>();
                                        std::optional<UrlElicitationCompletionHandler> completionHandler;
                                        {
                                          const std::scoped_lock lock(mutex_);
                                          const auto pendingElicitation = pendingUrlElicitationIds_.find(elicitationId);
                                          if (pendingElicitation == pendingUrlElicitationIds_.end())
                                          {
                                            return;
                                          }

                                          pendingUrlElicitationIds_.erase(pendingElicitation);
                                          completionHandler = urlElicitationCompletionHandler_;
                                        }

                                        if (completionHandler.has_value())
                                        {
                                          (*completionHandler)(ElicitationCreateContext {context}, elicitationId);
                                        }
                                      });
}

Client::~Client() noexcept
{
  try
  {
    stop();
  }
  catch (...)
  {
    suppressException();
  }
}

auto Client::session() const noexcept -> const std::shared_ptr<lifecycle::Session> &
{
  return session_;
}

auto Client::attachTransport(std::shared_ptr<transport::Transport> transport) -> void
{
  if (!transport)
  {
    throw std::invalid_argument("Client transport must not be null");
  }

  std::shared_ptr<transport::Transport> previousTransport;
  std::shared_ptr<auth::AccessTokenProvider> previousTokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    // A new transport is a new peer: cached results, tool schemas, and any
    // transport-scoped authorization identity must not leak across the
    // boundary.
    resultCache_.clear();
    toolInputSchemas_.clear();
    requestInputSchemas_.clear();
    requestAuthCaptures_.clear();
    authorizationFailures_.clear();
    dynamicAuthContext_.reset();
    previousTokenProvider = std::move(transportTokenProvider_);
    discoveredServerCapabilities_.reset();
    probeAttempted_ = false;
    previousTransport = std::move(transport_);
    transport_ = std::move(transport);
  }

  session_->attachTransport(transport_);
  transport_->attach(session_);
}

auto Client::connectStdio(const transport::StdioClientOptions &options) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    // The stdio subprocess carries no authorization identity; clear any
    // inherited one so private cache entries cannot cross transports.
    dynamicAuthContext_.reset();
  }

  auto transport = std::make_shared<SubprocessStdioClientTransport>(
    options,
    [this](const jsonrpc::Message &inboundMessage) -> void
    {
      try
      {
        handleMessage(jsonrpc::RequestContext(), inboundMessage);
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter_, "Client::handleMessage", error.what());
      }
    },
    errorReporter_,
    [this]() -> void { handleTransportDisconnected("Stdio subprocess transport closed"); },
    this);

  attachTransport(std::move(transport));
}

auto Client::connectHttp(const transport::http::HttpClientOptions &options) -> void
{
  updateTransportAuthContext(options.bearerToken);

  auto sharedHeaderState = options.headerState;
  {
    const std::scoped_lock lock(mutex_);
    httpHeaderState_ = sharedHeaderState;
  }

  const auto runtime = std::make_shared<transport::http::HttpClientRuntime>(options);

  transport::http::StreamableHttpClientOptions streamableOptions;
  streamableOptions.endpointUrl = options.endpointUrl;
  streamableOptions.bearerToken = options.bearerToken;
  streamableOptions.accessTokenProvider = options.accessTokenProvider;
  streamableOptions.tls = options.tls;
  streamableOptions.limits = options.limits;
  streamableOptions.headerState = std::move(sharedHeaderState);
  streamableOptions.enableLegacyHttpSseFallback = options.enableLegacyHttpSseFallback;
  streamableOptions.legacyFallbackPostPath = options.legacyFallbackPostPath;
  streamableOptions.legacyFallbackSsePath = options.legacyFallbackSsePath;
  streamableOptions.enableGetListen = options.enableGetListen;
  streamableOptions.errorReporter = options.errorReporter;
  streamableOptions.headerAnnotationProvider = [this](const jsonrpc::Message &message) -> transport::http::HeaderList { return buildModernRequestHeaders(message); };

  connectHttp(std::move(streamableOptions),
              [runtime = runtime](const transport::http::ServerRequest &request) -> transport::http::ServerResponse { return runtime->execute(request); });
}

auto Client::connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void
{
  // With a token provider the static bearer token is never sent (see the transport options).
  updateTransportAuthContext(options.accessTokenProvider ? std::nullopt : options.bearerToken);
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider = options.accessTokenProvider;
  if (tokenProvider)
  {
    options.accessTokenProvider = std::make_shared<AuthorizationMarkingTokenProvider>(
      tokenProvider,
      [](const std::optional<std::string> &context) -> void { SendAuthContextCapture::recordActive(makeAuthContextFingerprint("provider:" + context.value_or(std::string()))); },
      []() -> void { SendAuthContextCapture::markActiveUncacheable(); });
  }

  {
    const std::scoped_lock lock(mutex_);
    httpHeaderState_ = options.headerState;
  }

  options.headerAnnotationProvider = [this](const jsonrpc::Message &message) -> transport::http::HeaderList { return buildModernRequestHeaders(message); };

  auto transport = transport::makeStreamableHttpClientTransport(std::move(options),
                                                                std::move(requestExecutor),
                                                                [this](const jsonrpc::Message &inboundMessage) -> void
                                                                {
                                                                  const ClientOwnedThreadGuard ownedGuard(*this, ClientThreadRole::kTransportInbound);
                                                                  try
                                                                  {
                                                                    handleMessage(jsonrpc::RequestContext(), inboundMessage);
                                                                  }
                                                                  catch (const std::exception &error)
                                                                  {
                                                                    reportError(errorReporter_, "Client::connectHttp::handleMessage", error.what());
                                                                  }
                                                                });

  attachTransport(std::move(transport));
  std::shared_ptr<auth::AccessTokenProvider> previousTokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    previousTokenProvider = std::move(transportTokenProvider_);
    transportTokenProvider_ = std::move(tokenProvider);
  }
}

auto Client::effectiveAuthContext(const lifecycle::session::RequestOptions &options) const -> std::string
{
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    if (options.authContext.has_value() || !transportTokenProvider_)
    {
      return options.authContext.value_or(dynamicAuthContext_.value_or(std::string()));
    }

    tokenProvider = transportTokenProvider_;
  }

  // Caching: "a different access token requires a different cache". The provider names the
  // context of the token the next request carries (never the token), asked at every lookup
  // so a refreshed or rebound token is never served results cached under its predecessor.
  const std::optional<std::string> context = tokenProvider->authorizationContext();
  return makeAuthContextFingerprint("provider:" + context.value_or(std::string()));
}

auto Client::resolveStoreAuthContext(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) const -> std::string
{
  if (!options.authContext.has_value() && capture)
  {
    if (const std::optional<std::string> captured = capture->value(); captured.has_value())
    {
      return *captured;
    }
  }

  return effectiveAuthContext(options);
}

auto Client::canStoreResponseInCache(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) -> bool
{
  return options.authContext.has_value() || !capture || !capture->isUncacheable();
}
auto Client::updateTransportAuthContext(const std::optional<std::string> &bearerToken) -> void
{
  std::optional<std::string> fingerprint = std::nullopt;
  if (bearerToken.has_value() && !bearerToken->empty())
  {
    fingerprint = makeAuthContextFingerprint(*bearerToken);
  }

  const std::scoped_lock lock(mutex_);
  if (fingerprint != dynamicAuthContext_)
  {
    dynamicAuthContext_ = std::move(fingerprint);
    // Transport credentials changed: private cache entries scoped to the
    // previous authorization context must not be served to the new one.
    resultCache_.clearPrivateEntries();
  }
}

auto Client::setInitializeConfiguration(ClientInitializeConfiguration configuration) -> void
{
  ClientProtocolMode resolvedMode = ClientProtocolMode::kLegacy;
  {
    const std::scoped_lock lock(mutex_);
    initializeConfiguration_ = std::move(configuration);
    if (!declaredExtensions_.empty())
    {
      // declareExtension() declarations outlive a configuration change and
      // override the configuration's entry for the same id.
      lifecycle::session::ClientCapabilities capabilities = initializeConfiguration_.capabilities.value_or(lifecycle::session::ClientCapabilities {});
      for (const auto &[extensionId, settings] : declaredExtensions_)
      {
        capabilities.setExtension(extensionId, settings);
      }
      initializeConfiguration_.capabilities = std::move(capabilities);
    }

    if (!protocolModeExplicit_)
    {
      // A configuration whose protocolVersion is the stateless revision
      // selects kStateless unless setProtocolMode overrode it explicitly.
      const bool statelessConfigured = initializeConfiguration_.protocolVersion.has_value() && *initializeConfiguration_.protocolVersion == kStatelessProtocolVersion;
      const ClientProtocolMode nextMode = statelessConfigured ? ClientProtocolMode::kStateless : ClientProtocolMode::kLegacy;
      if (nextMode != protocolMode_)
      {
        protocolMode_ = nextMode;
        activeMode_ = nextMode;
        // Mode switch changes the result shape contract (resultType etc.):
        // cached results from the previous mode must not be replayed.
        resultCache_.clear();
        toolInputSchemas_.clear();
        discoveredServerCapabilities_.reset();
        if (nextMode == ClientProtocolMode::kStateless)
        {
          probeAttempted_ = false;
          activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
        }
      }
    }

    resolvedMode = protocolMode_;
  }

  session_->setStatelessMode(resolvedMode == ClientProtocolMode::kStateless);
}

auto Client::setProtocolMode(ClientProtocolMode mode) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    protocolModeExplicit_ = true;
    if (protocolMode_ == mode)
    {
      return;
    }

    protocolMode_ = mode;
    activeMode_ = mode;
    // Mode switch invalidates cached results (legacy results lack resultType
    // and must not satisfy modern validation).
    resultCache_.clear();
    toolInputSchemas_.clear();
    discoveredServerCapabilities_.reset();
    if (mode == ClientProtocolMode::kStateless)
    {
      // Allow a fresh probe: an earlier fallback may have classified the
      // peer as legacy, and the caller is now opting into stateless again.
      // It starts from the stateless revision, not from a version an earlier
      // -32022 retry selected.
      probeAttempted_ = false;
      activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
    }
  }

  session_->setStatelessMode(mode == ClientProtocolMode::kStateless);
}

auto Client::protocolMode() const noexcept -> ClientProtocolMode
{
  const std::scoped_lock lock(mutex_);
  return protocolMode_;
}

auto Client::activeProtocolMode() const noexcept -> ClientProtocolMode
{
  const std::scoped_lock lock(mutex_);
  return activeMode_;
}

auto Client::selectedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  {
    const std::scoped_lock lock(mutex_);
    if (activeMode_ == ClientProtocolMode::kStateless)
    {
      return std::string_view {activeProtocolVersion_};
    }
  }

  return session_->negotiatedProtocolVersion();
}

auto Client::setMrtrInputFetcher(mrtr::MrtrRoundTrip::InputFetcher fetcher) -> void
{
  mrtr::MrtrRoundTrip::InputFetcher previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(mrtrInputFetcher_);
    mrtrInputFetcher_ = std::move(fetcher);
  }
}
auto Client::applyModernMeta(jsonrpc::Request &request, const lifecycle::session::RequestOptions &options) const -> void
{
  jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  if (!params.is_object())
  {
    params = jsonrpc::JsonValue::object();
  }

  ClientInitializeConfiguration configuration;
  std::string activeVersion;
  {
    const std::scoped_lock lock(mutex_);
    configuration = initializeConfiguration_;
    activeVersion = activeProtocolVersion_;
  }

  jsonrpc::JsonValue meta = jsonrpc::JsonValue::object();
  meta[sdk::kMetaProtocolVersionKey] = activeVersion;
  meta[sdk::kMetaClientCapabilitiesKey] =
    configuration.capabilities.has_value() ? ::mcp::detail::clientCapabilitiesToJson(*configuration.capabilities) : jsonrpc::JsonValue::object();
  meta[sdk::kMetaClientInfoKey] = configuration.clientInfo.has_value()
    ? ::mcp::detail::implementationToJson(*configuration.clientInfo)
    : ::mcp::detail::implementationToJson(lifecycle::session::Implementation {std::string(kDefaultClientName), std::string(kSdkVersion)});
  if (options.logLevel.has_value())
  {
    meta[sdk::kMetaLogLevelKey] = *options.logLevel;
  }
  else if (configuration.logLevel.has_value())
  {
    meta[sdk::kMetaLogLevelKey] = *configuration.logLevel;
  }

  if (params.contains("_meta") && params["_meta"].is_object())
  {
    for (const auto &member : meta.object_range())
    {
      params["_meta"][member.key()] = member.value();
    }
  }
  else
  {
    params["_meta"] = std::move(meta);
  }

  // Last write wins for the version key: the selected protocol version always
  // reflects the current client state (a -32022 retry may have re-selected it
  // after this request was first built).
  params["_meta"][sdk::kMetaProtocolVersionKey] = activeVersion;

  request.params = std::move(params);
}

auto Client::discover(lifecycle::session::RequestOptions options) -> DiscoverResult  // NOLINT(performance-unnecessary-value-param)
{
  try
  {
    return discoverPeer(std::move(options));
  }
  catch (const AuthorizationFailure &failure)
  {
    std::rethrow_exception(failure.cause());
  }
}

[[noreturn]] static auto throwDiscoverFailure(const std::string &requestedVersion, const jsonrpc::Response &response) -> void
{
  const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
  if (errorResponse.error.code == kUnsupportedProtocolVersionErrorCode)
  {
    // Confirmed modern server (recognized modern error) with no mutually
    // supported version: soft unsupported-version outcome. The typed
    // exception distinguishes this from a non-modern probe failure so the
    // caller never falls back to initialize against a modern peer.
    throw UnsupportedProtocolVersionError(requestedVersion, errorSupportedVersions(response));
  }

  std::string failure = "server/discover failed with code " + std::to_string(errorResponse.error.code) + ": " + errorResponse.error.message;
  if (errorResponse.error.data.has_value())
  {
    failure += " (" + quoteErrorData(*errorResponse.error.data) + ")";
  }

  throw std::runtime_error(failure + " (legacy server; fall back to the initialize handshake)");
}

auto Client::sendDiscoverRequest(const lifecycle::session::RequestOptions &options, const std::shared_ptr<transport::http::SharedHeaderState> &headerState)
  -> std::pair<std::string, jsonrpc::Response>
{
  std::string requestedVersion;
  {
    const std::scoped_lock lock(mutex_);
    requestedVersion = activeProtocolVersion_;
  }

  // The probe itself must be a well-formed modern HTTP request, whatever mode
  // the client is in: push the requested version into the shared header state
  // up front so MCP-Protocol-Version and the Mcp-Method routing headers are
  // emitted. Without this a strict modern server rejects the probe at the
  // header layer and the peer is misclassified as legacy.
  if (headerState)
  {
    headerState->setProtocolVersion(requestedVersion);
  }

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::string(kServerDiscoverMethod);
  request.params = jsonrpc::JsonValue::object();
  applyModernMeta(request, options);

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const jsonrpc::RequestId requestId = request.id;
  auto responseFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(request), std::move(outboundOptions));
  if (std::exception_ptr failure = takeAuthorizationFailure(requestId); failure != nullptr)
  {
    throw AuthorizationFailure(std::move(failure));
  }

  return {std::move(requestedVersion), responseFuture.get()};
}

auto Client::adoptDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult
{
  DiscoverResult parsed = parseDiscoverResult(result);

  {
    const std::scoped_lock lock(mutex_);
    activeMode_ = ClientProtocolMode::kStateless;
    probeAttempted_ = true;
    const auto listedVersion = std::find(parsed.supportedVersions.begin(), parsed.supportedVersions.end(), activeProtocolVersion_);
    if (listedVersion == parsed.supportedVersions.end())
    {
      const auto mutual = selectMutualProtocolVersion(parsed.supportedVersions, clientSupportedStatelessProtocolVersions());
      if (mutual.has_value())
      {
        activeProtocolVersion_ = *mutual;
      }
    }
    discoveredServerCapabilities_ = parsed.capabilities;
  }

  syncHttpProtocolVersionHeader();
  session_->setStatelessMode(/*enabled=*/true);
  return parsed;
}

auto Client::discoverPeer(lifecycle::session::RequestOptions options) -> DiscoverResult  // NOLINT(performance-unnecessary-value-param)
{
  std::shared_ptr<transport::http::SharedHeaderState> headerState;
  std::string initialVersion;
  {
    const std::scoped_lock lock(mutex_);
    headerState = httpHeaderState_;
    initialVersion = activeProtocolVersion_;
  }
  const std::optional<std::string> previousHeaderVersion = headerState ? headerState->negotiatedProtocolVersion() : std::nullopt;

  try
  {
    std::pair<std::string, jsonrpc::Response> exchange = sendDiscoverRequest(options, headerState);

    // Modern server, incompatible requested version (-32022): retry with a
    // mutually supported version (soft outcome — no lifecycle state is
    // corrupted). One retry only: a peer that names another version on every
    // answer must not keep the client probing.
    const std::optional<std::string> retryVersion = Client::extractRetryVersion(exchange.second);
    if (retryVersion.has_value() && *retryVersion != exchange.first)
    {
      {
        const std::scoped_lock lock(mutex_);
        activeProtocolVersion_ = *retryVersion;
      }
      exchange = sendDiscoverRequest(options, headerState);
    }

    if (std::holds_alternative<jsonrpc::ErrorResponse>(exchange.second))
    {
      throwDiscoverFailure(exchange.first, exchange.second);
    }

    return adoptDiscoverResult(std::get<jsonrpc::SuccessResponse>(exchange.second).result);
  }
  catch (...)
  {
    // A probe that failed established nothing: a version its retry tried is
    // not kept. A client that is (still) in legacy mode also gets its legacy
    // header state back, so the pushed version does not label later requests.
    bool legacyActive = false;
    {
      const std::scoped_lock lock(mutex_);
      legacyActive = activeMode_ == ClientProtocolMode::kLegacy;
      activeProtocolVersion_ = initialVersion;
    }
    if (headerState)
    {
      headerState->setProtocolVersion(legacyActive ? previousHeaderVersion.value_or(std::string()) : initialVersion);
    }
    throw;
  }
}

auto Client::claimProbeSlot(std::shared_ptr<transport::Transport> &transport, std::shared_ptr<std::promise<void>> &ownProbePromise) -> std::optional<ProbeGateOutcome>
{
  std::shared_ptr<transport::Transport> checkedRunningTransport;
  for (;;)
  {
    std::shared_ptr<transport::Transport> candidateTransport;
    std::shared_future<void> waitFuture;
    {
      const std::scoped_lock lock(mutex_);
      if (protocolMode_ != ClientProtocolMode::kStateless || activeMode_ != ClientProtocolMode::kStateless)
      {
        return ProbeGateOutcome::kProceed;
      }
      if (inFlightProbe_.valid())
      {
        if (inFlightProbeThread_.has_value() && *inFlightProbeThread_ == std::this_thread::get_id())
        {
          return ProbeGateOutcome::kProceed;
        }
        waitFuture = inFlightProbe_;
      }
      else if (probeAttempted_)
      {
        return ProbeGateOutcome::kProceed;
      }
      else if (!transport_)
      {
        return ProbeGateOutcome::kTransportNotAttached;
      }
      else if (checkedRunningTransport == transport_)
      {
        transport = transport_;
        ownProbePromise = std::make_shared<std::promise<void>>();
        inFlightProbe_ = ownProbePromise->get_future().share();
        inFlightProbeThread_ = std::this_thread::get_id();
      }
      else
      {
        candidateTransport = transport_;
      }
    }

    if (waitFuture.valid())
    {
      checkedRunningTransport.reset();
      waitFuture.get();
      continue;
    }

    if (ownProbePromise != nullptr)
    {
      return std::nullopt;
    }

    // Never publish a probe placeholder when the transport is not running
    // (e.g. before start() or after stop()): leave protocol mode intact and
    // let the caller fail with its normal not-running error path.
    if (!candidateTransport->isRunning())
    {
      return ProbeGateOutcome::kTransportNotRunning;
    }

    checkedRunningTransport = std::move(candidateTransport);
  }
}

auto Client::resolveProtocolModeBeforeSend() -> ProbeGateOutcome
{
  // On stdio, a single readerLoop_ thread reads every response from the
  // subprocess. Blocking here for an in-flight probe (or starting discoverPeer)
  // would deadlock readerLoop_ for the full probe timeout and misclassify a
  // modern peer as legacy. Skipping leaves activeMode_/probeAttempted_ untouched
  // so the caller returns and readerLoop_ immediately delivers the probe reply.
  if (hasThreadRoleFor(this, ClientThreadRole::kStdioReader))
  {
    return ProbeGateOutcome::kProceed;
  }

  std::shared_ptr<transport::Transport> transport;
  std::shared_ptr<std::promise<void>> ownProbePromise;
  if (const auto immediate = claimProbeSlot(transport, ownProbePromise); immediate.has_value())
  {
    return *immediate;
  }

  class ProbeFinishGuard
  {
  public:
    ProbeFinishGuard(Client &client, std::shared_ptr<std::promise<void>> promise)
      : client_(client)
      , promise_(std::move(promise))
    {
    }

    ProbeFinishGuard(const ProbeFinishGuard &) = delete;
    auto operator=(const ProbeFinishGuard &) -> ProbeFinishGuard & = delete;
    ProbeFinishGuard(ProbeFinishGuard &&) = delete;
    auto operator=(ProbeFinishGuard &&) -> ProbeFinishGuard & = delete;

    ~ProbeFinishGuard() noexcept
    {
      try
      {
        settle(/*resolved=*/false, std::make_exception_ptr(std::runtime_error("server/discover probe aborted")));
      }
      catch (...)
      {
        suppressException();
      }
    }

    auto settle(bool resolved, std::exception_ptr failure = nullptr) -> void
    {
      if (settled_)
      {
        return;
      }
      settled_ = true;
      {
        const std::scoped_lock lock(client_.mutex_);
        client_.probeAttempted_ = resolved;
        client_.inFlightProbe_ = {};
        client_.inFlightProbeThread_.reset();
      }
      if (failure != nullptr)
      {
        promise_->set_exception(std::move(failure));
        return;
      }
      promise_->set_value();
    }

  private:
    Client &client_;
    std::shared_ptr<std::promise<void>> promise_;
    bool settled_ = false;
  };

  ProbeFinishGuard guard(*this, std::move(ownProbePromise));

  // If the transport stopped between the pre-publish check and publishing
  // inFlightProbe_, settle unresolved so waiting callers re-check and probe
  // themselves if the transport is running.
  if (!transport->isRunning())
  {
    guard.settle(/*resolved=*/false);
    return ProbeGateOutcome::kTransportNotRunning;
  }
  try
  {
    // Bounded probe: a silent legacy peer (no server/discover support) must
    // not hang the caller; the router turns the timeout into an error
    // response, which classifies as non-modern.
    lifecycle::session::RequestOptions probeOptions;
    probeOptions.timeout = kDiscoverProbeTimeout;
    probeOptions.cancelOnTimeout = true;
    static_cast<void>(discoverPeer(probeOptions));
    guard.settle(/*resolved=*/true);
  }
  catch (const AuthorizationFailure &failure)
  {
    // HTTP 401/403 or a token provider error says nothing about the server's
    // era: keep the 2026-07-28 mode and headers, leave the era unresolved so
    // the next request probes again, and report the failure to all waiters.
    guard.settle(/*resolved=*/false, failure.cause());
    std::rethrow_exception(failure.cause());
  }
  catch (const UnsupportedProtocolVersionError &)
  {
    // Confirmed MODERN peer with no mutually supported version: this is a
    // soft unsupported-version outcome, NOT a legacy signal. Stay stateless
    // — a modern server rejects the initialize handshake, so falling back
    // would poison the lifecycle. Individual requests surface -32022 as
    // ordinary error responses.
    session_->setStatelessMode(/*enabled=*/true);
    guard.settle(/*resolved=*/true);
  }
  catch (const std::exception &)
  {
    // If Client::stop() aborted the probe locally, do not misclassify as a
    // legacy peer: leave the era unresolved so callers hit the stopped-transport
    // error path cleanly.
    if (!asyncWorkEnabled_.load())
    {
      guard.settle(/*resolved=*/false);
      return ProbeGateOutcome::kTransportNotRunning;
    }
    // Legacy or unreachable peer: fall back to the initialize handshake
    // without corrupting lifecycle state (soft unsupported-version outcome).
    std::shared_ptr<transport::http::SharedHeaderState> headerState;
    {
      const std::scoped_lock lock(mutex_);
      activeMode_ = ClientProtocolMode::kLegacy;
      activeProtocolVersion_ = std::string(kStatelessProtocolVersion);
      discoveredServerCapabilities_.reset();
      headerState = httpHeaderState_;
    }

    // The failed modern probe seeded MCP-Protocol-Version. Clear it before
    // the legacy initialize request; otherwise the HTTP server classifies the
    // handshake as modern from the header alone.
    if (headerState)
    {
      // Preserve any captured legacy session id while removing only the
      // modern probe version; clear() would discard both pieces of state.
      headerState->setProtocolVersion({});
    }

    // Modern discovery temporarily disabled lifecycle enforcement; restore it
    // before the caller performs the legacy initialize handshake.
    session_->setStatelessMode(/*enabled=*/false);
    guard.settle(/*resolved=*/true);
  }

  return ProbeGateOutcome::kProceed;
}

auto Client::ensureProtocolModeResolvedOrThrow() -> void
{
  const ProbeGateOutcome gate = resolveProtocolModeBeforeSend();
  if (gate == ProbeGateOutcome::kTransportNotAttached)
  {
    throw std::runtime_error("Client transport is not attached");
  }
  if (gate == ProbeGateOutcome::kTransportNotRunning)
  {
    throw std::runtime_error("Client transport must be running before sending messages");
  }
}

auto Client::extractRetryVersion(const jsonrpc::Response &response) -> std::optional<std::string>
{
  return selectMutualProtocolVersion(errorSupportedVersions(response), clientSupportedStatelessProtocolVersions());
}

auto Client::syncHttpProtocolVersionHeader() -> void
{
  std::shared_ptr<transport::http::SharedHeaderState> headerState;
  ClientProtocolMode activeMode = ClientProtocolMode::kLegacy;
  std::string activeVersion;
  {
    const std::scoped_lock lock(mutex_);
    headerState = httpHeaderState_;
    activeMode = activeMode_;
    activeVersion = activeProtocolVersion_;
  }

  if (headerState && activeMode == ClientProtocolMode::kStateless)
  {
    headerState->setProtocolVersion(activeVersion);
  }
}

auto Client::isStatelessActive() const -> bool
{
  const std::scoped_lock lock(mutex_);
  return activeMode_ == ClientProtocolMode::kStateless;
}

auto Client::defaultMrtrInputFetcher() const -> mrtr::MrtrRoundTrip::InputFetcher
{
  mrtr::InputHandlerSet handlers;
  bool statelessActive = false;
  std::optional<lifecycle::session::ClientCapabilities> configuredCapabilities;
  {
    const std::scoped_lock lock(mutex_);
    if (mrtrInputFetcher_)
    {
      return mrtrInputFetcher_;
    }

    statelessActive = (activeMode_ == ClientProtocolMode::kStateless);
    configuredCapabilities = initializeConfiguration_.capabilities;

    // Fulfill modern inputRequests through the client's registered handler
    // surfaces (also used by the legacy server-initiated RPC paths). Kinds
    // without a registered handler or declared capability make the fetcher
    // decline the round.
    if (formElicitationHandler_.has_value())
    {
      handlers.formElicitation = *formElicitationHandler_;
    }

    if (urlElicitationHandler_.has_value())
    {
      handlers.urlElicitation = *urlElicitationHandler_;
    }

    if (samplingCreateMessageHandler_.has_value())
    {
      handlers.sampling = *samplingCreateMessageHandler_;
    }

    if (rootsProvider_.has_value())
    {
      handlers.roots = *rootsProvider_;
    }
  }

  const std::optional<lifecycle::session::ClientCapabilities> effectiveCapabilities = statelessActive ? configuredCapabilities : negotiatedClientCapabilities();
  mrtr::ClientCapabilityKinds declaredCapabilities;
  if (effectiveCapabilities.has_value())
  {
    mrtr::parseClientCapabilityKinds(::mcp::detail::clientCapabilitiesToJson(*effectiveCapabilities), declaredCapabilities);
  }

  return mrtr::makeInputFetcher(std::move(handlers), declaredCapabilities, jsonrpc::RequestContext {});
}

auto Client::recordToolSchemas(const ListToolsResult &result, ToolSchemaUpdateMode mode) -> void
{
  const std::scoped_lock lock(mutex_);
  if (mode == ToolSchemaUpdateMode::kReplace)
  {
    toolInputSchemas_.clear();
  }
  for (const auto &tool : result.tools)
  {
    toolInputSchemas_[tool.name] = tool.inputSchema;
  }
}

auto Client::buildMcpParamHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList
{
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return {};
  }

  const auto &request = std::get<jsonrpc::Request>(message);
  if (!request.params.has_value() || !request.params->is_object())
  {
    return {};
  }

  const auto &params = *request.params;
  const jsonrpc::JsonValue *arguments = &params;
  if (request.method == kToolsCallMethod && params.contains("arguments") && params["arguments"].is_object())
  {
    arguments = &params["arguments"];
  }
  jsonrpc::JsonValue inputSchema;
  {
    const std::scoped_lock lock(mutex_);
    const auto requestSchema = requestInputSchemas_.find(requestSchemaKey(request.id));
    if (requestSchema != requestInputSchemas_.end())
    {
      inputSchema = requestSchema->second;
    }
    else if (request.method == kToolsCallMethod && params.contains("name") && params["name"].is_string())
    {
      const auto toolSchema = toolInputSchemas_.find(params["name"].as<std::string>());
      if (toolSchema == toolInputSchemas_.end())
      {
        return {};
      }
      inputSchema = toolSchema->second;
    }
    else
    {
      return {};
    }
  }

  return transport::http::extractMcpParamHeaders(inputSchema, *arguments);
}

auto Client::registerRequestSendState(const std::string &requestKey,
                                      const std::optional<jsonrpc::JsonValue> &inputSchema,
                                      const std::shared_ptr<SendAuthContextCapture> &authCapture) -> void
{
  if (!inputSchema.has_value() && !authCapture)
  {
    return;
  }

  const std::scoped_lock lock(mutex_);
  if (inputSchema.has_value())
  {
    requestInputSchemas_[requestKey] = *inputSchema;
  }
  if (authCapture)
  {
    requestAuthCaptures_[requestKey] = authCapture;
  }
}

auto Client::clearRequestSendState(const std::string &requestKey) noexcept -> void
{
  try
  {
    const std::scoped_lock lock(mutex_);
    requestInputSchemas_.erase(requestKey);
    requestAuthCaptures_.erase(requestKey);
  }
  catch (...)
  {
    suppressException();
  }
}

auto Client::runModernRound(std::string_view method,
                            jsonrpc::JsonValue params,
                            lifecycle::session::RequestOptions options,  // NOLINT(performance-unnecessary-value-param)
                            bool *didRetry,
                            const std::shared_ptr<SendAuthContextCapture> &authCapture) -> jsonrpc::Response
{
  ensureProtocolModeResolvedOrThrow();

  const jsonrpc::RequestId initialId = nextRequestId();
  mrtr::MrtrRoundTrip round(std::string(method), std::move(params), initialId, initialId, defaultMrtrInputFetcher(), [this]() -> jsonrpc::RequestId { return nextRequestId(); });

  std::size_t attempts = 0;
  while (attempts < mrtr::kMrtrMaxRoundTrips)
  {
    jsonrpc::Request wireRequest = round.buildNextRequest();
    applyModernMeta(wireRequest, options);
    const jsonrpc::Response response = dispatchModernRequest(std::move(wireRequest), options, authCapture).get();
    ++attempts;

    std::string problem;
    switch (round.accept(response, &problem))
    {
      case mrtr::MrtrRoundTrip::Outcome::kRetry:
        continue;
      case mrtr::MrtrRoundTrip::Outcome::kComplete:
        if (didRetry != nullptr)
        {
          *didRetry = attempts > 1;
        }
        return response;
      case mrtr::MrtrRoundTrip::Outcome::kRejected:
        throw std::runtime_error("MRTR round for '" + std::string(method) + "' rejected: " + problem);
    }
  }

  throw std::runtime_error("MRTR round for '" + std::string(method) + "' exceeded " + std::to_string(mrtr::kMrtrMaxRoundTrips) + " attempts");
}

auto Client::dispatchModernRequest(jsonrpc::Request request, lifecycle::session::RequestOptions options, std::shared_ptr<SendAuthContextCapture> authCapture)
  -> std::future<jsonrpc::Response>
{
  class SendStateCleanupGuard
  {
  public:
    SendStateCleanupGuard(Client *client, std::string key) noexcept
      : client_(client)
      , key_(std::move(key))
    {
    }

    ~SendStateCleanupGuard() noexcept { client_->clearRequestSendState(key_); }

    SendStateCleanupGuard(const SendStateCleanupGuard &) = delete;
    auto operator=(const SendStateCleanupGuard &) -> SendStateCleanupGuard & = delete;
    SendStateCleanupGuard(SendStateCleanupGuard &&) = delete;
    auto operator=(SendStateCleanupGuard &&) -> SendStateCleanupGuard & = delete;

  private:
    Client *client_;
    std::string key_;
  };

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const std::string initialKey = requestSchemaKey(request.id);
  registerRequestSendState(initialKey, options.inputSchema, authCapture);
  std::future<jsonrpc::Response> firstFuture;
  {
    const SendStateCleanupGuard sendStateGuard(this, initialKey);
    firstFuture = router_.sendRequest(jsonrpc::RequestContext(), request, std::move(outboundOptions));
  }
  if (std::exception_ptr failure = takeAuthorizationFailure(request.id); failure != nullptr)
  {
    return makeFailedResponseFuture(std::move(failure));
  }
  const auto requestPtr = std::make_shared<jsonrpc::Request>(std::move(request));
  const auto optionsPtr = std::make_shared<lifecycle::session::RequestOptions>(std::move(options));
  const auto firstFuturePtr = std::make_shared<std::future<jsonrpc::Response>>(std::move(firstFuture));
  const auto resultPromise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> resultFuture = resultPromise->get_future();

  const bool posted = postManagedTask(
    [this, requestPtr = requestPtr, optionsPtr = optionsPtr, firstFuturePtr = firstFuturePtr, resultPromise = resultPromise, authCapture = std::move(authCapture)]() mutable -> void
    {
      try
      {
        jsonrpc::Response response = firstFuturePtr->get();

        // Transparent single retry on UnsupportedProtocolVersionError: pick a
        // mutually supported version, re-emit _meta, and resend with a fresh
        // wire id (the original id is already consumed).
        const auto retryVersion = Client::extractRetryVersion(response);
        if (retryVersion.has_value())
        {
          std::string currentVersion;
          {
            const std::scoped_lock lock(mutex_);
            currentVersion = activeProtocolVersion_;
          }

          if (*retryVersion != currentVersion)
          {
            {
              const std::scoped_lock lock(mutex_);
              activeProtocolVersion_ = *retryVersion;
            }

            syncHttpProtocolVersionHeader();

            jsonrpc::Request retryRequest = *requestPtr;
            retryRequest.id = nextRequestId();
            applyModernMeta(retryRequest, *optionsPtr);
            const std::string retryKey = requestSchemaKey(retryRequest.id);
            registerRequestSendState(retryKey, optionsPtr->inputSchema, authCapture);
            jsonrpc::OutboundRequestOptions retryOutbound;
            retryOutbound.timeout = optionsPtr->timeout;
            retryOutbound.cancelOnTimeout = optionsPtr->cancelOnTimeout;
            const jsonrpc::RequestId retryId = retryRequest.id;
            std::future<jsonrpc::Response> retryFuture;
            {
              const SendStateCleanupGuard retrySendStateGuard(this, retryKey);
              retryFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(retryRequest), std::move(retryOutbound));
            }
            if (std::exception_ptr failure = takeAuthorizationFailure(retryId); failure != nullptr)
            {
              resultPromise->set_exception(std::move(failure));
              return;
            }

            jsonrpc::Response retryResponse = retryFuture.get();
            resultPromise->set_value(std::move(retryResponse));
            return;
          }
        }

        resultPromise->set_value(std::move(response));
      }
      catch (...)
      {
        resultPromise->set_exception(std::current_exception());
      }
    });

  if (!posted)
  {
    return std::move(*firstFuturePtr);
  }

  return resultFuture;
}

auto Client::initializeConfiguration() const -> ClientInitializeConfiguration
{
  const std::scoped_lock lock(mutex_);
  return initializeConfiguration_;
}

auto Client::initialize(lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return sendRequest(std::string(kInitializeMethod), jsonrpc::JsonValue::object(), std::move(options));
}

auto Client::listTools(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListToolsResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "tools", kToolsListMethod);

  const bool modern = isStatelessActive();
  const ToolSchemaUpdateMode schemaUpdateMode = cursor.has_value() ? ToolSchemaUpdateMode::kMerge : ToolSchemaUpdateMode::kReplace;

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kToolsListMethod, paramsKey, authContext))
  {
    ListToolsResult cachedResult = parseListToolsPage(cachedPage->resultJson, kToolsListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kToolsListMethod, modern);
    filterToolsWithInvalidHeaderAnnotations(cachedResult, modern);
    recordToolSchemas(cachedResult, schemaUpdateMode);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kToolsListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kToolsListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kToolsListMethod);
  ensureValidResultSchema(result, "ListToolsResult", kToolsListMethod);

  ListToolsResult parsedResult = parseListToolsPage(result, kToolsListMethod, modern);
  applyResultMetadata(parsedResult, result, kToolsListMethod, modern);
  filterToolsWithInvalidHeaderAnnotations(parsedResult, modern);
  recordToolSchemas(parsedResult, schemaUpdateMode);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kToolsListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::callTool(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> server::CallToolResult
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "tools", kToolsCallMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  {
    const std::scoped_lock lock(mutex_);
    const auto schema = toolInputSchemas_.find(name);
    if (schema != toolInputSchemas_.end())
    {
      options.inputSchema = schema->second;
    }
  }

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kToolsCallMethod, std::move(params), options) : sendRequest(std::string(kToolsCallMethod), std::move(params), options).get();
  ToolCallOutcome outcome = parseToolCallResponse(response, modern);
  if (outcome.result.has_value())
  {
    return std::move(*outcome.result);
  }

  // Task-creation handle (io.modelcontextprotocol/tasks): the raw
  // CreateTaskResult is surfaced for callers of the untyped API; use
  // callToolOrTask for a TaskHandle.
  const jsonrpc::JsonValue &result = std::get<jsonrpc::SuccessResponse>(response).result;
  const ModernResultFields fields =
    extractModernResultFields(result, kToolsCallMethod, modern, [this](std::string_view type) -> bool { return isExtensionResultTypeAccepted(kToolsCallMethod, type); });
  server::CallToolResult parsedResult;
  parsedResult.resultType = fields.resultType;
  parsedResult.serverInfo = fields.serverInfo;
  parsedResult.structuredContent = result;
  return parsedResult;
}

/// Base task fields of a CreateTaskResult (validated against the ext-tasks
/// schema beforehand).
static auto taskFromCreateTaskResult(const jsonrpc::JsonValue &result) -> util::Task
{
  util::Task task;
  task.taskId = result["taskId"].as<std::string>();
  task.status = util::taskStatusFromString(result["status"].as<std::string>()).value_or(util::TaskStatus::kWorking);
  if (result.contains("statusMessage") && result["statusMessage"].is_string())
  {
    task.statusMessage = result["statusMessage"].as<std::string>();
  }
  task.createdAt = result["createdAt"].as<std::string>();
  task.lastUpdatedAt = result["lastUpdatedAt"].as<std::string>();
  if (result["ttlMs"].is_int64())
  {
    task.ttl = result["ttlMs"].as<std::int64_t>();
  }
  if (result.contains("pollIntervalMs") && result["pollIntervalMs"].is_int64())
  {
    task.pollInterval = result["pollIntervalMs"].as<std::int64_t>();
  }
  return task;
}

auto Client::parseToolCallResponse(const jsonrpc::Response &response, bool modern) const -> ToolCallOutcome
{
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kToolsCallMethod);

  const ModernResultFields fields =
    extractModernResultFields(result, kToolsCallMethod, modern, [this](std::string_view type) -> bool { return isExtensionResultTypeAccepted(kToolsCallMethod, type); });

  ToolCallOutcome outcome;
  if (fields.resultType == sdk::kResultTypeTask)
  {
    ensureValidTaskResultSchema(result, "CreateTaskResult", kToolsCallMethod);
    TaskHandle handle;
    handle.method = std::string(kToolsCallMethod);
    handle.task = taskFromCreateTaskResult(result);
    outcome.task = std::move(handle);
    return outcome;
  }

  server::CallToolResult parsedResult;
  parsedResult.resultType = fields.resultType;
  parsedResult.serverInfo = fields.serverInfo;

  if (fields.resultType != sdk::kResultTypeComplete && fields.resultType != sdk::kResultTypeInputRequired)
  {
    // An accepted extension resultType (F1-07): the raw result is surfaced
    // for the extension's parsers; there is no tool content.
    parsedResult.structuredContent = result;
    outcome.result = std::move(parsedResult);
    return outcome;
  }

  ensureValidResultSchema(result, "CallToolResult", kToolsCallMethod);
  if (!result.contains("content") || !result["content"].is_array())
  {
    throw std::runtime_error("Invalid tools/call response: content must be an array");
  }

  parsedResult.content = result["content"];

  if (result.contains("structuredContent"))
  {
    parsedResult.structuredContent = result["structuredContent"];
  }

  if (result.contains("isError") && result["isError"].is_bool())
  {
    parsedResult.isError = result["isError"].as<bool>();
  }

  if (result.contains("_meta"))
  {
    parsedResult.metadata = result["_meta"];
  }

  outcome.result = std::move(parsedResult);
  return outcome;
}

auto Client::callToolOrTask(const std::string &name, jsonrpc::JsonValue arguments, lifecycle::session::RequestOptions options) -> ToolCallOutcome
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "tools", kToolsCallMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  {
    const std::scoped_lock lock(mutex_);
    const auto schema = toolInputSchemas_.find(name);
    if (schema != toolInputSchemas_.end())
    {
      options.inputSchema = schema->second;
    }
  }

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kToolsCallMethod, std::move(params), options) : sendRequest(std::string(kToolsCallMethod), std::move(params), options).get();
  return parseToolCallResponse(response, modern);
}

auto Client::listResources(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListResourcesResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "resources", kResourcesListMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kResourcesListMethod, paramsKey, authContext))
  {
    ListResourcesResult cachedResult = parseListResourcesPage(cachedPage->resultJson, kResourcesListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kResourcesListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kResourcesListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesListMethod);
  ensureValidResultSchema(result, "ListResourcesResult", kResourcesListMethod);

  ListResourcesResult parsedResult = parseListResourcesPage(result, kResourcesListMethod, modern);
  applyResultMetadata(parsedResult, result, kResourcesListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::readResource(const std::string &uri, lifecycle::session::RequestOptions options) -> ReadResourceResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "resources", kResourcesReadMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  if (const auto cachedPage = resultCache_.lookup(kResourcesReadMethod, uri, authContext))
  {
    ReadResourceResult cachedResult = parseReadResourcePage(cachedPage->resultJson, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesReadMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["uri"] = uri;
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  bool retried = false;
  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = modern ? runModernRound(kResourcesReadMethod, std::move(params), options, &retried, authCapture)
                                            : sendRequestWithAuthCapture(std::string(kResourcesReadMethod), std::move(params), options, authCapture).get();
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesReadMethod);
  ensureValidResultSchema(result, "ReadResourceResult", kResourcesReadMethod);

  ReadResourceResult parsedResult = parseReadResourcePage(result, modern);
  applyResultMetadata(parsedResult, result, kResourcesReadMethod, modern);
  // Results produced by an MRTR retry (attempts > 1, i.e. the wire request
  // carried inputResponses/requestState) MUST NOT be cached.
  if (!retried && !carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesReadMethod, uri, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::listResourceTemplates(std::optional<std::string> cursor,
                                   lifecycle::session::RequestOptions options)  // NOLINT(performance-unnecessary-value-param)
  -> ListResourceTemplatesResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "resources", kResourcesTemplatesListMethod);
  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kResourcesTemplatesListMethod, paramsKey, authContext))
  {
    ListResourceTemplatesResult cachedResult = parseListResourceTemplatesPage(cachedPage->resultJson, kResourcesTemplatesListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kResourcesTemplatesListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kResourcesTemplatesListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kResourcesTemplatesListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kResourcesTemplatesListMethod);
  ensureValidResultSchema(result, "ListResourceTemplatesResult", kResourcesTemplatesListMethod);

  ListResourceTemplatesResult parsedResult = parseListResourceTemplatesPage(result, kResourcesTemplatesListMethod, modern);
  applyResultMetadata(parsedResult, result, kResourcesTemplatesListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kResourcesTemplatesListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::listPrompts(std::optional<std::string> cursor, lifecycle::session::RequestOptions options) -> ListPromptsResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "prompts", kPromptsListMethod);

  const bool modern = isStatelessActive();

  const std::string authContext = effectiveAuthContext(options);
  const std::string paramsKey = cursor.value_or(std::string());
  if (const auto cachedPage = resultCache_.lookup(kPromptsListMethod, paramsKey, authContext))
  {
    ListPromptsResult cachedResult = parseListPromptsPage(cachedPage->resultJson, kPromptsListMethod, modern);
    applyResultMetadata(cachedResult, cachedPage->resultJson, kPromptsListMethod, modern);
    return cachedResult;
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const bool carriesMrtrState = detail::requestCarriesMrtrState(params);

  const auto authCapture = std::make_shared<SendAuthContextCapture>();
  const jsonrpc::Response response = sendRequestWithAuthCapture(std::string(kPromptsListMethod), std::move(params), options, authCapture).get();
  if (cursor.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    // A failed cursor page indicates the cursor may be invalid: discard all
    // cached pages so the next access re-fetches the list from the beginning.
    resultCache_.invalidateMethod(kPromptsListMethod);
  }

  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kPromptsListMethod);
  ensureValidResultSchema(result, "ListPromptsResult", kPromptsListMethod);

  ListPromptsResult parsedResult = parseListPromptsPage(result, kPromptsListMethod, modern);
  applyResultMetadata(parsedResult, result, kPromptsListMethod, modern);
  if (!carriesMrtrState && !detail::isInputRequiredResult(result) && canStoreResponseInCache(options, authCapture))
  {
    resultCache_.store(kPromptsListMethod, paramsKey, resolveStoreAuthContext(options, authCapture), parsedResult.cacheControl, result);
  }

  return parsedResult;
}

auto Client::getPrompt(const std::string &name,
                       jsonrpc::JsonValue arguments,
                       lifecycle::session::RequestOptions options)  // NOLINT(performance-unnecessary-value-param)
  -> server::PromptGetResult  // NOLINT(performance-unnecessary-value-param)
{
  ensureProtocolModeResolvedOrThrow();
  ensureServerCapabilityAvailable(*this, "prompts", kPromptsGetMethod);

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["name"] = name;
  params["arguments"] = std::move(arguments);

  const bool modern = isStatelessActive();
  const jsonrpc::Response response =
    modern ? runModernRound(kPromptsGetMethod, std::move(params), options) : sendRequest(std::string(kPromptsGetMethod), std::move(params), options).get();
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kPromptsGetMethod);
  ensureValidResultSchema(result, "GetPromptResult", kPromptsGetMethod);

  if (!result.contains("messages") || !result["messages"].is_array())
  {
    throw std::runtime_error("Invalid prompts/get response: messages must be an array");
  }

  server::PromptGetResult parsedResult;
  applyResultMetadata(parsedResult, result, kPromptsGetMethod, modern);

  if (result.contains("description") && result["description"].is_string())
  {
    parsedResult.description = result["description"].as<std::string>();
  }

  parsedResult.messages.reserve(result["messages"].size());
  for (const auto &messageJson : result["messages"].array_range())
  {
    parsedResult.messages.push_back(parsePromptMessage(messageJson));
  }

  if (result.contains("_meta"))
  {
    parsedResult.metadata = result["_meta"];
  }

  return parsedResult;
}

auto Client::setRootsProvider(RootsProvider provider) -> void
{
  std::optional<RootsProvider> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(rootsProvider_);
    rootsProvider_ = std::move(provider);
  }
}

auto Client::clearRootsProvider() -> void
{
  std::optional<RootsProvider> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(rootsProvider_);
    rootsProvider_.reset();
  }
}

auto Client::notifyRootsListChanged() -> bool
{
  const auto negotiatedCapabilities = negotiatedClientCapabilities();
  if (!negotiatedCapabilities.has_value() || !negotiatedCapabilities->roots().has_value() || !negotiatedCapabilities->roots()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(kRootsListChangedNotificationMethod))
  {
    return false;
  }

  sendNotification(std::string(kRootsListChangedNotificationMethod), jsonrpc::JsonValue::object());
  return true;
}

auto Client::setSamplingCreateMessageHandler(SamplingCreateMessageHandler handler) -> void
{
  std::optional<SamplingCreateMessageHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(samplingCreateMessageHandler_);
    samplingCreateMessageHandler_ = std::move(handler);
  }
}

auto Client::clearSamplingCreateMessageHandler() -> void
{
  std::optional<SamplingCreateMessageHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(samplingCreateMessageHandler_);
    samplingCreateMessageHandler_.reset();
  }
}

auto Client::setFormElicitationHandler(FormElicitationHandler handler) -> void
{
  std::optional<FormElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(formElicitationHandler_);
    formElicitationHandler_ = std::move(handler);
  }
}

auto Client::clearFormElicitationHandler() -> void
{
  std::optional<FormElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(formElicitationHandler_);
    formElicitationHandler_.reset();
  }
}

auto Client::setUrlElicitationHandler(UrlElicitationHandler handler) -> void
{
  std::optional<UrlElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationHandler_);
    urlElicitationHandler_ = std::move(handler);
  }
}

auto Client::clearUrlElicitationHandler() -> void
{
  std::optional<UrlElicitationHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationHandler_);
    urlElicitationHandler_.reset();
  }
}

auto Client::setUrlElicitationCompletionHandler(UrlElicitationCompletionHandler handler) -> void
{
  std::optional<UrlElicitationCompletionHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationCompletionHandler_);
    urlElicitationCompletionHandler_ = std::move(handler);
  }
}

auto Client::clearUrlElicitationCompletionHandler() -> void
{
  std::optional<UrlElicitationCompletionHandler> previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(urlElicitationCompletionHandler_);
    urlElicitationCompletionHandler_.reset();
  }
}

auto Client::start() -> void
{
  session_->setRole(lifecycle::session::SessionRole::kClient);
  session_->start();

  std::shared_ptr<transport::Transport> transport;
  {
    const std::scoped_lock lock(mutex_);
    transport = transport_;
  }

  if (transport && !transport->isRunning())
  {
    transport->start();
  }

  // Stateless-configured clients resolve the peer era up front with the
  // server/discover probe (bounded), so activeProtocolMode() and the HTTP
  // version header are settled before the first ordinary request. A legacy
  // peer keeps the initialize handshake requirement (explicit initialize()
  // by the caller, exactly as before).
  static_cast<void>(resolveProtocolModeBeforeSend());
}

auto Client::drainActiveSubscriptionsLocked() -> DrainedSubscriptions
{
  DrainedSubscriptions drained;
  drained.active.reserve(activeSubscriptions_.size());
  for (auto &entry : activeSubscriptions_)
  {
    if (!entry.second)
    {
      continue;
    }
    entry.second->cancelled.store(true);
    if (const auto worker = entry.second->worker.lock())
    {
      worker->cancelled.store(true, std::memory_order_release);
    }
    if (entry.second->timeoutTimer)
    {
      entry.second->timeoutTimer->cancel();
      entry.second->timeoutTimer.reset();
    }
    drained.active.push_back(std::move(entry.second));
  }
  activeSubscriptions_.clear();
  drained.handlers.swap(subscriptionHandlers_);
  return drained;
}

auto Client::cancelSubscriptionsForStop(const std::shared_ptr<transport::Transport> &transport, const std::vector<std::shared_ptr<ActiveSubscription>> &activeSubscriptions) -> void
{
  const bool transportRunning = transport && transport->isRunning();
  for (const std::shared_ptr<ActiveSubscription> &subscription : activeSubscriptions)
  {
    bool sendStarted = false;
    {
      const std::scoped_lock lock(mutex_);
      sendStarted = subscription && subscription->sendStarted;
    }
    if (!sendStarted)
    {
      continue;
    }
    if (transport && transport->closeRequestStream(subscription->id))
    {
      continue;
    }
    {
      const std::scoped_lock lock(mutex_);
      subscription->cancelSentViaNotification = true;
    }
    if (!transportRunning)
    {
      continue;
    }
    try
    {
      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(subscription->id, "Client stopped");
      sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
    }
    catch (...)
    {
      suppressException();
    }
  }
}

auto Client::stop() -> void
{
  if (hasThreadRoleFor(this, ClientThreadRole::kAsyncWorker))
  {
    throw std::logic_error("Client::stop() cannot be called from an internal async worker thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kSubscriptionWorker))
  {
    throw std::logic_error("Client::stop() cannot be called from an internal subscription worker thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kStdioReader))
  {
    throw std::logic_error("Client::stop() cannot be called from the stdio transport reader thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kTransportInbound))
  {
    throw std::logic_error("Client::stop() cannot be called from a transport inbound handler thread");
  }
  if (router_.isCurrentThreadTimeoutWorker())
  {
    throw std::logic_error("Client::stop() cannot be called from the router timeout worker thread");
  }

  const bool calledFromCallbackWorker = hasThreadRoleFor(this, ClientThreadRole::kCallbackWorker);

  // Declare functor-owning locals BEFORE stopLock so stopMutex_ is always
  // released before any user callback, handler, or transport destructor runs.
  DrainedSubscriptions drained;
  std::shared_ptr<transport::Transport> transport;
  std::vector<std::shared_ptr<SubscriptionWorker>> subscriptionWorkers;
  std::unique_ptr<boost::asio::thread_pool> asyncWorkPool;
  std::unique_ptr<boost::asio::thread_pool> callbackDispatchPool;

  {
    // Serialize stop() / ~Client() callers so none returns while another stop()
    // is still joining workers or shutting down the transport. When called from
    // a sendRequestAsync callback worker:
    // - If another stop() already holds stopMutex_, return immediately rather
    //   than blocking (which would deadlock if that stop() joins
    //   callbackDispatchPool_) or running a second partial shutdown.
    // - Otherwise acquire stopMutex_ via try_to_lock so concurrent external
    //   stop() callers wait until everything except the deferred self-join of
    //   callbackDispatchPool_ finishes.
    std::unique_lock<std::mutex> stopLock;
    if (calledFromCallbackWorker)
    {
      stopLock = std::unique_lock<std::mutex>(stopMutex_, std::try_to_lock);
      if (!stopLock.owns_lock())
      {
        return;
      }
    }
    else
    {
      stopLock = std::unique_lock<std::mutex>(stopMutex_);
    }
    {
      const std::scoped_lock lock(mutex_);
      asyncWorkEnabled_.store(false);
      callbackDispatchEnabled_.store(false);
      subscriptionsEnabled_.store(false);
      asyncWorkPool = std::move(asyncWorkPool_);
      if (calledFromCallbackWorker)
      {
        if (callbackDispatchPool_)
        {
          callbackDispatchPool_->stop();
        }
      }
      else
      {
        callbackDispatchPool = std::move(callbackDispatchPool_);
      }
      transport = transport_;
      drained = drainActiveSubscriptionsLocked();
      subscriptionWorkers = std::move(subscriptionWorkers_);
      subscriptionWorkers_.clear();
    }

    cancelSubscriptionsForStop(transport, drained.active);

    // End long-lived HTTP response streams and stop the transport
    // unconditionally BEFORE joining workers so blocked stream sends and
    // reader/listen loops finish before stop() returns.
    if (transport)
    {
      transport->closeStreams();
      transport->stop();
    }

    // Abort any in-flight outbound router requests so workers blocked on router
    // futures wake at once, then stop and join router_'s timeout worker so no
    // timeout handler can call back into this Client after stop() returns.
    abortAllInFlightRequests("Client stopped before response was received.");
    router_.stopTimeoutWorker();

    const std::exception_ptr stopFailure = std::make_exception_ptr(std::runtime_error("subscriptions/listen stopped because the client is stopping"));
    for (const std::shared_ptr<ActiveSubscription> &subscription : drained.active)
    {
      abortRouterRequest(subscription->id, "Client stopped before response was received.");
      subscription->reportEnd(std::nullopt, stopFailure);
    }

    for (const std::shared_ptr<SubscriptionWorker> &worker : subscriptionWorkers)
    {
      if (worker && worker->thread.joinable())
      {
        worker->thread.join();
      }
    }

    if (asyncWorkPool)
    {
      asyncWorkPool->stop();
      asyncWorkPool->join();
    }

    if (callbackDispatchPool)
    {
      callbackDispatchPool->stop();
      callbackDispatchPool->join();
    }

    session_->stop();
  }
  // stopLock is released here before callbackDispatchPool, asyncWorkPool,
  // subscriptionWorkers, transport, and drained (user functors) are destroyed.
}

auto Client::sendRequest(std::string method, jsonrpc::JsonValue params, lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return sendRequestWithAuthCapture(std::move(method), std::move(params), std::move(options), nullptr);
}

auto Client::sendRequestWithAuthCapture(std::string method,
                                        jsonrpc::JsonValue params,
                                        lifecycle::session::RequestOptions options,
                                        std::shared_ptr<SendAuthContextCapture> authCapture) -> std::future<jsonrpc::Response>
{
  const ProbeGateOutcome gate = resolveProtocolModeBeforeSend();

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::move(method);
  request.params = std::move(params);

  const bool isInitializeRequest = request.method == kInitializeMethod;

  bool stateless = false;
  {
    const std::scoped_lock lock(mutex_);
    stateless = activeMode_ == ClientProtocolMode::kStateless;
  }

  if (stateless)
  {
    if (gate != ProbeGateOutcome::kProceed)
    {
      const std::string reason = gate == ProbeGateOutcome::kTransportNotAttached ? "Client transport is not attached" : "Client transport must be running before sending messages";
      std::promise<jsonrpc::Response> errorPromise;
      errorPromise.set_value(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(jsonrpc::JsonValue(reason), "Failed to send outbound request."), request.id));
      return errorPromise.get_future();
    }
    applyModernMeta(request, options);
    return dispatchModernRequest(std::move(request), std::move(options), std::move(authCapture));
  }
  if (isInitializeRequest)
  {
    applyInitializeDefaults(request);
  }

  const jsonrpc::JsonValue lifecycleParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  session_->enforceOutboundRequestLifecycle(request.method, lifecycleParams, options);

  const std::string requestKey = requestSchemaKey(request.id);
  {
    const std::scoped_lock lock(mutex_);
    if (isInitializeRequest)
    {
      pendingInitializeRequestId_ = request.id;
    }
    if (authCapture)
    {
      requestAuthCaptures_[requestKey] = std::move(authCapture);
    }
  }

  class LegacySendStateCleanupGuard
  {
  public:
    LegacySendStateCleanupGuard(Client *client, std::string key) noexcept
      : client_(client)
      , key_(std::move(key))
    {
    }

    ~LegacySendStateCleanupGuard() noexcept { client_->clearRequestSendState(key_); }

    LegacySendStateCleanupGuard(const LegacySendStateCleanupGuard &) = delete;
    auto operator=(const LegacySendStateCleanupGuard &) -> LegacySendStateCleanupGuard & = delete;
    LegacySendStateCleanupGuard(LegacySendStateCleanupGuard &&) = delete;
    auto operator=(LegacySendStateCleanupGuard &&) -> LegacySendStateCleanupGuard & = delete;

  private:
    Client *client_;
    std::string key_;
  };

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const jsonrpc::RequestId requestId = request.id;
  std::future<jsonrpc::Response> responseFuture;
  {
    const LegacySendStateCleanupGuard cleanupGuard(this, requestKey);
    responseFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(request), std::move(outboundOptions));
  }
  // names the cause (HTTP status or the provider's message).
  static_cast<void>(takeAuthorizationFailure(requestId));

  if (isInitializeRequest)
  {
    const auto status = responseFuture.wait_for(std::chrono::milliseconds {0});
    if (status == std::future_status::ready)
    {
      bool initializeResponseWasAlreadyHandled = false;
      {
        const std::scoped_lock lock(mutex_);
        initializeResponseWasAlreadyHandled = !pendingInitializeRequestId_.has_value();
      }

      if (!initializeResponseWasAlreadyHandled)
      {
        jsonrpc::Response response = responseFuture.get();

        {
          const std::scoped_lock lock(mutex_);
          pendingInitializeRequestId_.reset();
        }

        try
        {
          session_->handleInitializeResponse(response);
        }
        catch (const lifecycle::session::LifecycleError &error)
        {
          reportError(errorReporter_, "Client::sendRequest::handleInitializeResponse", error.what());
        }

        return makeReadyResponseFuture(std::move(response));
      }
    }
  }

  return responseFuture;
}

auto Client::sendRequestAsync(std::string method, jsonrpc::JsonValue params, const lifecycle::session::ResponseCallback &callback, lifecycle::session::RequestOptions options)
  -> void
{
  auto responseFuture = sendRequest(std::move(method), std::move(params), std::move(options));
  const auto responseFuturePtr = std::make_shared<std::future<jsonrpc::Response>>(std::move(responseFuture));

  static_cast<void>(postManagedTask(
    [this, callback, responseFuturePtr = responseFuturePtr]() mutable -> void
    {
      while (asyncWorkEnabled_.load())
      {
        const auto status = responseFuturePtr->wait_for(kAsyncCallbackPollInterval);
        if (status != std::future_status::ready)
        {
          continue;
        }

        if (!asyncWorkEnabled_.load())
        {
          return;
        }

        jsonrpc::Response response;
        try
        {
          response = responseFuturePtr->get();
        }
        catch (const std::exception &error)
        {
          reportError(errorReporter_, "Client::sendRequestAsync::getResponse", error.what());
          return;
        }

        static_cast<void>(postCallbackTask(
          [callback, response = std::move(response), errorReporter = errorReporter_]() mutable -> void
          {
            try
            {
              callback(response);
            }
            catch (const std::exception &error)
            {
              reportError(errorReporter, "Client::sendRequestAsync::callback", error.what());
            }
          }));

        return;
      }
    }));
}

auto Client::sendNotification(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  ensureProtocolModeResolvedOrThrow();
  sendNotificationWithoutProbe(std::move(method), std::move(params));
}

auto Client::sendNotificationWithoutProbe(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  if (!isStatelessActive())
  {
    session_->sendNotification(std::move(method), std::move(params));
    return;
  }

  jsonrpc::Request metadataCarrier;
  metadataCarrier.method = method;
  metadataCarrier.params = params.has_value() ? std::move(*params) : jsonrpc::JsonValue::object();
  applyModernMeta(metadataCarrier, {});
  session_->sendNotification(std::move(method), std::move(metadataCarrier.params));
}
auto Client::getTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  return sendRequest(std::string(kTasksGetMethod), std::move(params), std::move(options)).get();
}

auto Client::updateTask(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  jsonrpc::JsonValue responses = jsonrpc::JsonValue::object();
  for (auto &[key, value] : inputResponses)
  {
    responses[key] = std::move(value);
  }

  params["inputResponses"] = std::move(responses);
  return sendRequest(std::string(kTasksUpdateMethod), std::move(params), std::move(options)).get();
}

auto Client::cancelTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> jsonrpc::Response
{
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["taskId"] = taskId;
  return sendRequest(std::string(kTasksCancelMethod), std::move(params), std::move(options)).get();
}

/// A task method's empty acknowledgement must be a `complete` result.
static auto ensureTaskAcknowledgement(const jsonrpc::Response &response, std::string_view method) -> void
{
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, method);
  ensureValidTaskResultSchema(result, "UpdateTaskResult", method);
  if (!result[sdk::kResultTypeKey].is_string() || result[sdk::kResultTypeKey].as_string_view() != sdk::kResultTypeComplete)
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: resultType must be \"complete\"");
  }
}

auto Client::fetchTask(const std::string &taskId, lifecycle::session::RequestOptions options) -> util::Task
{
  const jsonrpc::Response response = getTask(taskId, std::move(options));
  const jsonrpc::JsonValue &result = responseToResultOrThrow(response, kTasksGetMethod);
  ensureValidTaskResultSchema(result, "GetTaskResult", kTasksGetMethod);
  if (result[sdk::kResultTypeKey].as_string_view() != sdk::kResultTypeComplete)
  {
    throw std::runtime_error("Invalid 'tasks/get' response: resultType must be \"complete\"");
  }

  std::optional<util::Task> task = util::parseDetailedTask(result);
  if (!task.has_value() || task->taskId != taskId)
  {
    throw std::runtime_error("Invalid 'tasks/get' response: not the detailed state of task '" + taskId + "'");
  }
  return std::move(*task);
}

auto Client::provideTaskInput(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options) -> void
{
  ensureTaskAcknowledgement(updateTask(taskId, std::move(inputResponses), std::move(options)), kTasksUpdateMethod);
}

auto Client::requestTaskCancellation(const std::string &taskId, lifecycle::session::RequestOptions options) -> void
{
  ensureTaskAcknowledgement(cancelTask(taskId, std::move(options)), kTasksCancelMethod);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - One polling loop with input fulfilment.
auto Client::waitForTask(TaskHandle &handle, TaskWaitOptions options) -> util::Task
{
  ensureProtocolModeResolvedOrThrow();
  const auto now = [&options]() -> std::chrono::steady_clock::time_point { return options.clock ? options.clock() : std::chrono::steady_clock::now(); };
  const auto sleep = [&options](std::chrono::milliseconds interval) -> void
  {
    if (options.sleep)
    {
      options.sleep(interval);
      return;
    }
    std::this_thread::sleep_for(interval);
  };
  // A timeout too large for the clock means no deadline (no overflow).
  std::optional<std::chrono::steady_clock::time_point> deadline;
  if (options.timeout.has_value())
  {
    const std::chrono::steady_clock::time_point start = now();
    if (*options.timeout < std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - start))
    {
      deadline = start + *options.timeout;
    }
  }
  const mrtr::MrtrRoundTrip::InputFetcher inputFetcher = options.inputFetcher ? options.inputFetcher : defaultMrtrInputFetcher();

  while (true)
  {
    util::Task task = fetchTask(handle.taskId(), options.requestOptions);
    handle.task = task;
    handle.task.inputRequests.reset();
    handle.task.result.reset();
    handle.task.error.reset();
    if (options.onStatus)
    {
      options.onStatus(task);
    }

    if (util::isTerminalTaskStatus(task.status))
    {
      return task;
    }

    if (task.status == util::TaskStatus::kInputRequired && options.fulfilInput && task.inputRequests.has_value() && task.inputRequests->is_object())
    {
      // Keys are unique for the task's lifetime: answer each one once, even
      // when later polls still list it (tasks.md "Task Update Requests").
      mrtr::InputRequiredResult pending;
      pending.inputRequests = mrtr::InputRequests {};
      for (const auto &entry : task.inputRequests->object_range())
      {
        const std::string key(entry.key());
        if (handle.answeredInputKeys.count(key) == 0)
        {
          pending.inputRequests->emplace(key, entry.value());
        }
      }

      if (!pending.inputRequests->empty())
      {
        std::optional<mrtr::InputResponses> responses = inputFetcher ? inputFetcher(pending) : std::nullopt;
        if (!responses.has_value())
        {
          throw std::runtime_error("Task '" + handle.taskId() + "' requires input the client declined to provide");
        }

        std::vector<std::string> answeredKeys;
        for (const auto &[key, value] : *responses)
        {
          static_cast<void>(value);
          if (pending.inputRequests->count(key) != 0)
          {
            answeredKeys.push_back(key);
          }
        }

        provideTaskInput(handle.taskId(), std::move(*responses), options.requestOptions);
        handle.answeredInputKeys.insert(answeredKeys.begin(), answeredKeys.end());
        continue;
      }
    }

    // Respect the server's suggested interval (it MAY change per poll), up to
    // maxPollInterval, and never past the deadline: the last poll happens
    // at the deadline itself.
    const std::int64_t cap = options.maxPollInterval.count() > 0 ? options.maxPollInterval.count() : std::numeric_limits<std::int64_t>::max();
    std::chrono::milliseconds interval = task.pollInterval.has_value() && *task.pollInterval > 0 ? std::chrono::milliseconds(std::min(*task.pollInterval, cap))
                                                                                                 : std::min(options.defaultPollInterval, std::chrono::milliseconds(cap));
    if (deadline.has_value())
    {
      const std::chrono::steady_clock::time_point current = now();
      if (current >= *deadline)
      {
        throw std::runtime_error("Timed out waiting for task '" + handle.taskId() + "' to finish");
      }
      interval = std::min(interval, std::chrono::ceil<std::chrono::milliseconds>(*deadline - current));
    }
    sleep(interval);
  }
}

auto Client::listenTasks(std::vector<std::string> taskIds, std::function<void(const util::Task &)> handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  server::SubscriptionFilter filter;
  filter.taskIds = std::move(taskIds);
  return listen(
    filter,
    [handler = std::move(handler)](const jsonrpc::RequestContext &, const jsonrpc::Notification &notification) -> void
    {
      if (notification.method != util::kModernTasksStatusNotificationMethod || !notification.params.has_value() || !handler)
      {
        return;
      }

      const std::optional<util::Task> task = util::parseDetailedTask(*notification.params);
      if (task.has_value())
      {
        handler(*task);
      }
    },
    std::move(options));
}

namespace
{

/// How long Client::listen waits for the acknowledgment when the request
/// options set no timeout.
constexpr std::chrono::milliseconds kListenAcknowledgmentTimeout {30000};

/// Shared between Client::listen, its notification handler and the report
/// of how the stream ended.
struct ListenStartState  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  std::mutex mutex;
  std::condition_variable condition;
  bool acknowledged = false;
  bool finished = false;
  std::optional<server::SubscriptionFilter> acknowledgedFilter;
  std::optional<jsonrpc::Response> finalResponse;
  std::optional<std::string> failure;
};

}  // namespace

auto Client::setMaxConcurrentSubscriptions(std::size_t limit) -> void
{
  if (limit == 0U)
  {
    throw std::invalid_argument("Client maximum concurrent subscriptions limit must be positive");
  }

  const std::scoped_lock lock(mutex_);
  maxConcurrentSubscriptions_ = limit;
}

auto Client::maxConcurrentSubscriptions() const noexcept -> std::size_t
{
  const std::scoped_lock lock(mutex_);
  return maxConcurrentSubscriptions_;
}

auto Client::reapFinishedSubscriptionWorkers() -> void
{
  std::vector<std::shared_ptr<SubscriptionWorker>> finished;
  {
    const std::scoped_lock lock(mutex_);
    auto next = subscriptionWorkers_.begin();
    while (next != subscriptionWorkers_.end())
    {
      if (*next && (*next)->done.load(std::memory_order_acquire))
      {
        finished.push_back(std::move(*next));
        next = subscriptionWorkers_.erase(next);
      }
      else
      {
        ++next;
      }
    }
  }

  for (const std::shared_ptr<SubscriptionWorker> &worker : finished)
  {
    if (worker && worker->thread.joinable())
    {
      worker->thread.join();
    }
  }
}

auto Client::finishSubscription(const std::string &idKey, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void
{
  std::shared_ptr<ActiveSubscription> active;
  jsonrpc::NotificationHandler removedHandler;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = activeSubscriptions_.find(idKey);
    if (it == activeSubscriptions_.end())
    {
      return;
    }
    active = std::move(it->second);
    activeSubscriptions_.erase(it);
    if (active)
    {
      if (const auto worker = active->worker.lock())
      {
        worker->cancelled.store(true, std::memory_order_release);
      }
      if (active->timeoutTimer)
      {
        active->timeoutTimer->cancel();
        active->timeoutTimer.reset();
      }
    }
    const auto handlerIt = subscriptionHandlers_.find(idKey);
    if (handlerIt != subscriptionHandlers_.end())
    {
      removedHandler = std::move(handlerIt->second);
      subscriptionHandlers_.erase(handlerIt);
    }
  }

  if (active)
  {
    active->reportEnd(std::move(response), failure);
  }
}

auto Client::abortRouterRequest(const jsonrpc::RequestId &requestId, std::string_view reason) -> void
{
  static_cast<void>(router_.abortInFlightRequest(requestId, reason));
}

auto Client::abortAllInFlightRequests(std::string_view reason) -> void
{
  static_cast<void>(router_.abortAllInFlightRequests(reason));
}

auto Client::handleTransportDisconnected(std::string_view reason) -> void
{
  DrainedSubscriptions drained;
  {
    const std::scoped_lock lock(mutex_);
    drained = drainActiveSubscriptionsLocked();
  }

  abortAllInFlightRequests(reason);
  const std::exception_ptr disconnectError = std::make_exception_ptr(std::runtime_error(std::string(reason)));
  for (const std::shared_ptr<ActiveSubscription> &subscription : drained.active)
  {
    abortRouterRequest(subscription->id, reason);
    subscription->reportEnd(std::nullopt, disconnectError);
  }
  // drained.handlers and drained.active are destroyed here, outside mutex_.
}

auto Client::dispatchSubscriptionListen(jsonrpc::JsonValue params,
                                        lifecycle::session::RequestOptions options,  // NOLINT(performance-unnecessary-value-param)
                                        jsonrpc::NotificationHandler handler) -> std::pair<jsonrpc::RequestId, std::future<jsonrpc::Response>>
{
  const auto resultPromise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> resultFuture = resultPromise->get_future();
  jsonrpc::RequestId id = startSubscriptionListen(std::move(params),
                                                  options,
                                                  std::move(handler),
                                                  [resultPromise](const jsonrpc::RequestId &, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void
                                                  {
                                                    if (failure != nullptr)
                                                    {
                                                      resultPromise->set_exception(failure);
                                                      return;
                                                    }

                                                    resultPromise->set_value(std::move(*response));
                                                  });
  return {std::move(id), std::move(resultFuture)};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Subscription registration, send launch, and optional timeout wiring.
auto Client::startSubscriptionListen(jsonrpc::JsonValue params,
                                     const lifecycle::session::RequestOptions &options,
                                     jsonrpc::NotificationHandler handler,
                                     SubscriptionStreamEnd onStreamEnd) -> jsonrpc::RequestId
{
  ensureProtocolModeResolvedOrThrow();

  if (!isStatelessActive())
  {
    throw std::runtime_error("subscriptions/listen requires stateless protocol mode (2026-07-28 and later)");
  }

  reapFinishedSubscriptionWorkers();

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::string(kSubscriptionsListenMethod);
  request.params = std::move(params);
  applyModernMeta(request, options);

  const jsonrpc::RequestId requestId = request.id;
  const std::string idKey = subscriptionIdKey(requestId);
  const auto active = std::make_shared<ActiveSubscription>(requestId, idKey, std::move(onStreamEnd), options.cancelOnTimeout);
  const auto requestPtr = std::make_shared<jsonrpc::Request>(std::move(request));
  const auto worker = std::make_shared<SubscriptionWorker>();
  active->worker = worker;
  SubscriptionWorker *rawWorker = worker.get();

  // Dispatch on a managed (joined) thread outside asyncWorkPool_ so long-lived
  // blocking transports (Streamable HTTP live SSE) never starve ordinary
  // request workers. For non-blocking transports (stdio, in-process), send()
  // returns immediately and the thread exits at once; stream end is driven by
  // handleResponse(), cancelSubscription(), disconnect, timer, or stop().
  jsonrpc::NotificationHandler cleanupHandler;
  bool started = false;
  {
    const std::scoped_lock lock(mutex_);
    if (subscriptionsEnabled_.load() && asyncWorkEnabled_.load())
    {
      std::size_t activeWorkerCount = 0U;
      for (const std::shared_ptr<SubscriptionWorker> &existing : subscriptionWorkers_)
      {
        if (existing && !existing->done.load(std::memory_order_acquire) && !existing->cancelled.load(std::memory_order_acquire))
        {
          ++activeWorkerCount;
        }
      }

      if (activeSubscriptions_.size() >= maxConcurrentSubscriptions_ || activeWorkerCount >= maxConcurrentSubscriptions_)
      {
        // Suppress ~ActiveSubscription() end-report on synchronous rejection.
        active->reported.store(true);
        throw std::runtime_error("Maximum concurrent subscriptions limit (" + std::to_string(maxConcurrentSubscriptions_) + ") reached");
      }

      // Reserve before spawning the thread so push_back cannot throw after
      // worker->thread starts.
      subscriptionWorkers_.reserve(subscriptionWorkers_.size() + 1U);

      if (handler)
      {
        subscriptionHandlers_[idKey] = std::move(handler);
      }
      activeSubscriptions_[idKey] = active;
      try
      {
        // Create and arm timeoutTimer entirely while holding mutex_ so
        // Client::stop() cannot destroy asyncWorkPool_ before async_wait()
        // binds and completes registration, and no timer handle survives
        // outside active->timeoutTimer.
        if (options.timeout.count() > 0 && asyncWorkPool_)
        {
          active->timeoutTimer = std::make_shared<boost::asio::steady_timer>(asyncWorkPool_->get_executor());
          active->timeoutTimer->expires_after(options.timeout);
          active->timeoutTimer->async_wait(
            [this, idKey, requestId, cancelOnTimeout = options.cancelOnTimeout](const boost::system::error_code &errorCode) noexcept -> void
            {
              const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kAsyncWorker);
              std::shared_ptr<ActiveSubscription> timedOut;
              jsonrpc::NotificationHandler removedHandler;
              try
              {
                if (errorCode)
                {
                  return;
                }

                std::shared_ptr<transport::Transport> transport;
                bool wasSendStarted = false;
                {
                  const std::scoped_lock timerLock(mutex_);
                  const auto it = activeSubscriptions_.find(idKey);
                  if (it == activeSubscriptions_.end())
                  {
                    return;
                  }
                  timedOut = std::move(it->second);
                  activeSubscriptions_.erase(it);
                  if (timedOut)
                  {
                    // Mark cancelled BEFORE unlocking so any pending worker
                    // cannot send subscriptions/listen after timeout and the
                    // cap slot is freed immediately.
                    timedOut->cancelled.store(true);
                    if (const auto worker = timedOut->worker.lock())
                    {
                      worker->cancelled.store(true, std::memory_order_release);
                    }
                    wasSendStarted = timedOut->sendStarted;
                    if (timedOut->timeoutTimer)
                    {
                      timedOut->timeoutTimer->cancel();
                      timedOut->timeoutTimer.reset();
                    }
                  }
                  const auto handlerIt = subscriptionHandlers_.find(idKey);
                  if (handlerIt != subscriptionHandlers_.end())
                  {
                    removedHandler = std::move(handlerIt->second);
                    subscriptionHandlers_.erase(handlerIt);
                  }
                  transport = transport_;
                }

                if (cancelOnTimeout && wasSendStarted)
                {
                  if (!transport || !transport->closeRequestStream(requestId))
                  {
                    if (timedOut)
                    {
                      const std::scoped_lock timerLock(mutex_);
                      timedOut->cancelSentViaNotification = true;
                    }
                    if (transport && transport->isRunning())
                    {
                      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(requestId, "Request timed out.");
                      sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
                    }
                  }
                }

                if (wasSendStarted)
                {
                  abortRouterRequest(requestId, "Request timed out.");
                }
                if (timedOut)
                {
                  timedOut->reportEnd(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Request timed out."), requestId), nullptr);
                }
              }
              catch (...)
              {
                suppressException();
              }
              // Destroy removedHandler and timedOut (and any user callbacks)
              // while ClientOwnedThreadGuard is still active.
              removedHandler = nullptr;
              timedOut.reset();
            });
        }

        worker->thread = std::thread(
          [this, requestPtr = requestPtr, active = active, rawWorker]() mutable noexcept -> void
          {
            const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kSubscriptionWorker);
            try
            {
              if (active->cancelled.load() || !subscriptionsEnabled_.load())
              {
                finishSubscription(active->idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was cancelled")));
              }
              else
              {
                jsonrpc::OutboundRequestOptions outboundOptions;
                outboundOptions.timeout = std::chrono::milliseconds {0};
                outboundOptions.cancelOnTimeout = false;
                auto listenFuture = router_.sendRequest(jsonrpc::RequestContext(), *requestPtr, std::move(outboundOptions));
                if (const std::exception_ptr failure = takeAuthorizationFailure(requestPtr->id); failure != nullptr)
                {
                  finishSubscription(active->idKey, std::nullopt, failure);
                }
                else if (listenFuture.wait_for(std::chrono::seconds::zero()) == std::future_status::ready)
                {
                  try
                  {
                    finishSubscription(active->idKey, listenFuture.get(), nullptr);
                  }
                  catch (...)
                  {
                    finishSubscription(active->idKey, std::nullopt, std::current_exception());
                  }
                }
              }
            }
            catch (...)
            {
              finishSubscription(active->idKey, std::nullopt, std::current_exception());
            }

            // Release captures and post background reaping while
            // ClientOwnedThreadGuard is still active, then mark done as the
            // worker's very last action so it never touches this Client again
            // once a concurrent reap can remove it from subscriptionWorkers_.
            active.reset();
            requestPtr.reset();
            static_cast<void>(postManagedTask([this]() -> void { reapFinishedSubscriptionWorkers(); }));
            rawWorker->done.store(true, std::memory_order_release);
          });
      }
      catch (...)
      {
        active->cancelled.store(true);
        active->reported.store(true);
        if (active->timeoutTimer)
        {
          active->timeoutTimer->cancel();
          active->timeoutTimer.reset();
        }
        activeSubscriptions_.erase(idKey);
        const auto handlerIt = subscriptionHandlers_.find(idKey);
        if (handlerIt != subscriptionHandlers_.end())
        {
          cleanupHandler = std::move(handlerIt->second);
          subscriptionHandlers_.erase(handlerIt);
        }
        throw;
      }

      subscriptionWorkers_.push_back(worker);
      started = true;
    }
  }

  if (!started)
  {
    active->reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("subscriptions/listen was dropped because the client is stopping")));
    return requestId;
  }

  return requestId;
}

auto Client::cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void
{
  // 2026-07-28 "Transport-Specific Cancellation": on Streamable HTTP closing
  // the listen request's response stream is the cancellation; stdio sends
  // notifications/cancelled (and the server writes no final response for a
  // client-cancelled subscription).
  const std::string idKey = subscriptionIdKey(subscriptionId);
  std::shared_ptr<transport::Transport> transport;
  std::shared_ptr<ActiveSubscription> active;
  jsonrpc::NotificationHandler removedHandler;
  bool wasSendStarted = false;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = activeSubscriptions_.find(idKey);
    if (it == activeSubscriptions_.end() || !it->second)
    {
      // Inactive or already-ended subscription: do not record a stale id in
      // StreamableHttpClient::pendingClosedRequestIds or emit a cancel.
      return;
    }
    if (it->second->cancelled.exchange(true))
    {
      return;
    }
    if (const auto worker = it->second->worker.lock())
    {
      worker->cancelled.store(true, std::memory_order_release);
    }
    wasSendStarted = it->second->sendStarted;
    transport = transport_;
    if (!wasSendStarted)
    {
      active = std::move(it->second);
      activeSubscriptions_.erase(it);
      if (active->timeoutTimer)
      {
        active->timeoutTimer->cancel();
        active->timeoutTimer.reset();
      }
      const auto handlerIt = subscriptionHandlers_.find(idKey);
      if (handlerIt != subscriptionHandlers_.end())
      {
        removedHandler = std::move(handlerIt->second);
        subscriptionHandlers_.erase(handlerIt);
      }
    }
    else
    {
      active = it->second;
    }
  }

  if (!wasSendStarted)
  {
    // Worker has not started sending yet and will see the subscription absent
    // in dispatchOutboundMessage() before transport->send(); report cancel now
    // without calling closeRequestStream() or sending notifications/cancelled.
    active->reportEnd(std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
    return;
  }

  if (transport && transport->closeRequestStream(subscriptionId))
  {
    // HTTP stream-close cancellation was accepted: free the active slot and
    // settle the subscription immediately so an immediate listen() at the cap
    // succeeds without waiting for the unwinding worker thread.
    abortRouterRequest(subscriptionId, "Subscription cancelled");
    finishSubscription(idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
    return;
  }

  {
    const std::scoped_lock lock(mutex_);
    active->cancelSentViaNotification = true;
  }

  if (transport && transport->isRunning())
  {
    jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(subscriptionId, "Subscription cancelled");
    sendNotificationWithoutProbe(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
  }

  abortRouterRequest(subscriptionId, "Subscription cancelled");
  finishSubscription(idKey, std::nullopt, std::make_exception_ptr(std::runtime_error("Subscription cancelled")));
}

auto Client::registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void
{
  jsonrpc::NotificationHandler previous;
  {
    const std::scoped_lock lock(mutex_);
    auto &slot = subscriptionHandlers_[std::move(subscriptionId)];
    previous = std::move(slot);
    slot = std::move(handler);
  }
}

auto Client::unregisterSubscriptionHandler(const std::string &subscriptionId) -> void
{
  jsonrpc::NotificationHandler removed;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = subscriptionHandlers_.find(subscriptionId);
    if (it != subscriptionHandlers_.end())
    {
      removed = std::move(it->second);
      subscriptionHandlers_.erase(it);
    }
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) - Dispatch, acknowledgment wait and error mapping of one request.
auto Client::listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options)
  -> std::shared_ptr<ClientSubscription>
{
  ensureProtocolModeResolvedOrThrow();

  if (!isStatelessActive())
  {
    throw std::runtime_error("Client::listen requires stateless protocol mode (2026-07-28 and later)");
  }

  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params["notifications"] = server::subscriptionFilterToJson(filter);
  // filter the server agreed to honor (2026-07-28 subscriptions).
  const auto start = std::make_shared<ListenStartState>();
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks) - std::function owns the lambda; the analyzer loses track through the move.
  jsonrpc::NotificationHandler demuxHandler = [start, handler = std::move(handler)](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
  {
    if (notification.method == server::kSubscriptionsAcknowledgedNotificationMethod)
    {
      std::optional<server::SubscriptionFilter> agreed;
      if (notification.params.has_value() && notification.params->is_object() && notification.params->contains("notifications"))
      {
        std::string parseError;
        agreed = server::parseSubscriptionFilter((*notification.params)["notifications"], parseError);
      }

      {
        const std::scoped_lock lock(start->mutex);
        if (!start->acknowledged)
        {
          start->acknowledged = true;
          start->acknowledgedFilter = agreed.value_or(server::SubscriptionFilter {});
        }
      }
      start->condition.notify_all();
    }

    if (handler)
    {
      handler(context, notification);
    }
  };

  const std::chrono::milliseconds acknowledgmentTimeout = options.timeout.count() > 0 ? options.timeout : kListenAcknowledgmentTimeout;

  auto subscription = std::make_shared<ClientSubscription>();

  // When the stream ends: reap the demux entry so long-lived clients do not
  // accumulate entries, record why the stream ended, and wake listen() when
  // the server refused the subscription before acknowledging it. The stream
  // ends on server close, transport teardown, or request timeout.
  SubscriptionStreamEnd onStreamEnd = [this, weakSubscription = std::weak_ptr<ClientSubscription>(subscription), start](
                                        const jsonrpc::RequestId &endedId, std::optional<jsonrpc::Response> finalResponse, const std::exception_ptr &streamFailure) -> void
  {
    std::optional<std::string> failure;
    if (streamFailure != nullptr)
    {
      try
      {
        std::rethrow_exception(streamFailure);
      }
      catch (const std::exception &exception)
      {
        failure = std::string("subscriptions/listen stream failed: ") + exception.what();
      }
      catch (...)
      {
        failure = std::string("subscriptions/listen stream failed");
      }
    }
    else if (finalResponse.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(*finalResponse))
    {
      const auto &error = std::get<jsonrpc::ErrorResponse>(*finalResponse).error;
      failure = "subscriptions/listen failed with code " + std::to_string(error.code) + ": " + error.message;
    }

    unregisterSubscriptionHandler(subscriptionIdKey(endedId));

    const std::shared_ptr<ClientSubscription> endedSubscription = weakSubscription.lock();
    if (endedSubscription)
    {
      {
        const std::scoped_lock lock(endedSubscription->stateMutex_);
        // A stream that cancel() ended did not fail.
        if (!endedSubscription->closed_.load())
        {
          endedSubscription->error_ = failure;
        }
      }
      endedSubscription->closed_.store(true);
    }

    {
      const std::scoped_lock lock(start->mutex);
      start->finished = true;
      start->finalResponse = std::move(finalResponse);
      start->failure = std::move(failure);
    }
    start->condition.notify_all();
  };
  lifecycle::session::RequestOptions streamOptions = std::move(options);
  streamOptions.timeout = std::chrono::milliseconds {0};
  const jsonrpc::RequestId id = startSubscriptionListen(std::move(params), streamOptions, std::move(demuxHandler), std::move(onStreamEnd));
  const std::string idKey = subscriptionIdKey(id);
  subscription->id_ = id;

  std::weak_ptr<Client> weakClient;
  try
  {
    weakClient = shared_from_this();
  }
  catch (const std::bad_weak_ptr &)
  {
    // Stack-allocated Client (no shared owner): cancellation degrades to a
    // no-op rather than throwing.
  }

  subscription->transportCancelFn_ = [weakClient, id, idKey]() -> void
  {
    const std::shared_ptr<Client> client = weakClient.lock();
    if (!client)
    {
      return;
    }
    // Reap the demux entry immediately; cancelSubscription ends the stream,
    // which cancelling code does not wait on.
    client->unregisterSubscriptionHandler(idKey);
    client->cancelSubscription(id);
  };

  std::unique_lock<std::mutex> lock(start->mutex);
  const bool settled = start->condition.wait_for(lock, acknowledgmentTimeout, [&start]() -> bool { return start->acknowledged || start->finished; });
  if (settled && start->acknowledged)
  {
    const std::scoped_lock stateLock(subscription->stateMutex_);
    subscription->acknowledged_ = start->acknowledgedFilter;
    return subscription;
  }

  if (!settled)
  {
    lock.unlock();
    subscription->cancel();
    throw std::runtime_error("subscriptions/listen was not acknowledged within " + std::to_string(acknowledgmentTimeout.count()) + " ms");
  }

  // The stream ended without an acknowledgment: surface the server's error.
  if (start->finalResponse.has_value() && std::holds_alternative<jsonrpc::ErrorResponse>(*start->finalResponse))
  {
    const jsonrpc::Response refusal = *start->finalResponse;
    lock.unlock();
    static_cast<void>(responseToResultOrThrow(refusal, kSubscriptionsListenMethod));
  }

  throw std::runtime_error(start->failure.value_or(std::string("subscriptions/listen stream closed before it was acknowledged")));
}

auto ClientSubscription::acknowledgedFilter() const -> std::optional<server::SubscriptionFilter>
{
  const std::scoped_lock lock(stateMutex_);
  return acknowledged_;
}

auto ClientSubscription::error() const -> std::optional<std::string>
{
  const std::scoped_lock lock(stateMutex_);
  return error_;
}

auto ClientSubscription::cancel() -> void
{
  if (closed_.exchange(true))
  {
    return;
  }

  if (transportCancelFn_)
  {
    transportCancelFn_();
  }
}

auto ClientSubscription::isActive() const noexcept -> bool
{
  return !closed_.load();
}

auto ClientSubscription::subscriptionId() const noexcept -> const jsonrpc::RequestId &
{
  return id_;
}

auto Client::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  router_.registerRequestHandler(std::move(method), std::move(handler));
}

auto Client::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  router_.registerNotificationHandler(std::move(method), std::move(handler));
}

auto Client::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  return router_.dispatchRequest(context, request);
}

auto Client::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  // Modern subscriptions demux: notifications carrying
  // io.modelcontextprotocol/subscriptionId belong to an active
  // subscriptions/listen stream and bypass the router.
  if (notification.params.has_value() && (*notification.params).is_object())
  {
    const auto &params = *notification.params;
    if (params.contains("_meta") && params["_meta"].is_object() && params["_meta"].contains(sdk::kMetaSubscriptionIdKey))
    {
      const auto &idValue = params["_meta"][sdk::kMetaSubscriptionIdKey];
      std::optional<std::string> subscriptionId;
      if (idValue.is_string())
      {
        subscriptionId = idValue.as<std::string>();
      }
      else if (idValue.is_int64())
      {
        subscriptionId = std::to_string(idValue.as<std::int64_t>());
      }

      if (subscriptionId.has_value())
      {
        jsonrpc::NotificationHandler handler;
        {
          const std::scoped_lock lock(mutex_);
          const auto it = subscriptionHandlers_.find(*subscriptionId);
          if (it != subscriptionHandlers_.end())
          {
            handler = it->second;
          }
        }

        if (handler)
        {
          handler(context, notification);
          return;
        }
      }
    }
  }

  if (notification.method == kInitializedNotificationMethod)
  {
    session_->handleInitializedNotification();
  }

  // List-changed notifications are immediate invalidation signals: a server
  // that advertises listChanged and provides ttlMs invalidates cached list
  // pages (and the resources notification covers the templates list too).
  if (notification.method == kToolsListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kToolsListMethod);
  }
  else if (notification.method == kPromptsListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kPromptsListMethod);
  }
  else if (notification.method == kResourcesListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kResourcesListMethod);
    resultCache_.invalidateMethod(kResourcesTemplatesListMethod);
  }

  router_.dispatchNotification(context, notification);
}

auto Client::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  const std::optional<jsonrpc::RequestId> responseId = extractResponseId(response);
  const bool initializeResponse = isPendingInitializeResponse(response);
  if (initializeResponse)
  {
    const std::scoped_lock lock(mutex_);
    pendingInitializeRequestId_.reset();
  }

  if (initializeResponse && std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    try
    {
      session_->handleInitializeResponse(response);
    }
    catch (const lifecycle::session::LifecycleError &error)
    {
      reportError(errorReporter_, "Client::handleResponse::handleInitializeResponse", error.what());
      const bool dispatched = router_.dispatchResponse(context, response);
      static_cast<void>(dispatched);
      throw;
    }

    return router_.dispatchResponse(context, response);
  }

  const bool dispatched = router_.dispatchResponse(context, response);
  if (responseId.has_value())
  {
    finishSubscription(subscriptionIdKey(*responseId), response, nullptr);
  }

  if (initializeResponse)
  {
    session_->handleInitializeResponse(response);
  }

  return dispatched;
}

auto Client::handleMessage(const jsonrpc::RequestContext &context, const jsonrpc::Message &message) -> void
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    const auto &request = std::get<jsonrpc::Request>(message);
    const jsonrpc::Response response = handleRequest(context, request).get();
    // Explicit alternative dispatch (std::visit trips clang-tidy's vararg
    // checks through its internal implementation).
    if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
    {
      dispatchOutboundMessage(jsonrpc::Message {std::get<jsonrpc::SuccessResponse>(response)});
    }
    else
    {
      dispatchOutboundMessage(jsonrpc::Message {std::get<jsonrpc::ErrorResponse>(response)});
    }

    return;
  }

  if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    handleNotification(context, std::get<jsonrpc::Notification>(message));
    return;
  }

  if (std::holds_alternative<jsonrpc::SuccessResponse>(message))
  {
    static_cast<void>(handleResponse(context, jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}));
    return;
  }

  static_cast<void>(handleResponse(context, jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)}));
}

auto Client::negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>
{
  return session_->negotiatedProtocolVersion();
}

auto Client::negotiatedParameters() const -> std::optional<lifecycle::session::NegotiatedParameters>
{
  const auto &negotiated = session_->negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated;
}

auto Client::negotiatedClientCapabilities() const -> std::optional<lifecycle::session::ClientCapabilities>
{
  const auto negotiated = negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated->clientCapabilities();
}

auto Client::negotiatedServerCapabilities() const -> std::optional<lifecycle::session::ServerCapabilities>
{
  {
    const std::scoped_lock lock(mutex_);
    if (activeMode_ == ClientProtocolMode::kStateless && discoveredServerCapabilities_.has_value())
    {
      return discoveredServerCapabilities_;
    }
  }

  const auto negotiated = negotiatedParameters();
  if (!negotiated.has_value())
  {
    return std::nullopt;
  }

  return negotiated->serverCapabilities();
}

auto Client::supportedProtocolVersions() const -> std::vector<std::string>
{
  return session_->supportedProtocolVersions();
}

auto Client::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Client::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Client::declareExtension(std::string extensionId, jsoncons::json settings) -> void
{
  const std::scoped_lock lock(mutex_);
  lifecycle::session::ClientCapabilities capabilities = initializeConfiguration_.capabilities.value_or(lifecycle::session::ClientCapabilities {});
  // setExtension validates the id and settings before anything is recorded.
  capabilities.setExtension(extensionId, settings);
  initializeConfiguration_.capabilities = std::move(capabilities);
  declaredExtensions_.insert_or_assign(std::move(extensionId), std::move(settings));
}

auto Client::withdrawExtension(std::string_view extensionId) -> bool
{
  const std::scoped_lock lock(mutex_);
  const auto declared = declaredExtensions_.find(extensionId);
  if (declared != declaredExtensions_.end())
  {
    declaredExtensions_.erase(declared);
  }

  return initializeConfiguration_.capabilities.has_value() && initializeConfiguration_.capabilities->removeExtension(extensionId);
}

auto Client::serverExtensions() const -> sdk::ExtensionsMap
{
  const std::optional<lifecycle::session::ServerCapabilities> capabilities = negotiatedServerCapabilities();
  if (!capabilities.has_value() || !capabilities->extensions().has_value())
  {
    return {};
  }

  return extensionRegistry_.acceptPeerExtensions(*capabilities->extensions());
}

auto Client::serverExtensionSettings(std::string_view extensionId) const -> std::optional<jsoncons::json>
{
  const sdk::ExtensionsMap extensions = serverExtensions();
  const auto entry = extensions.find(extensionId);
  if (entry == extensions.end())
  {
    return std::nullopt;
  }

  return entry->second;
}

auto Client::serverSupportsExtension(std::string_view extensionId) const -> bool
{
  return serverExtensionSettings(extensionId).has_value();
}

auto Client::validateResultType(std::string_view method, const jsonrpc::JsonValue &result) const -> std::string
{
  return extractModernResultFields(result, method, isStatelessActive(), [this, method](std::string_view type) -> bool { return isExtensionResultTypeAccepted(method, type); })
    .resultType;
}

auto Client::isExtensionResultTypeAccepted(std::string_view method, std::string_view resultType) const -> bool
{
  const std::optional<std::string> extensionId = extensionRegistry_.resultTypeExtension(method, resultType);
  if (!extensionId.has_value())
  {
    return false;
  }

  bool declared = false;
  {
    const std::scoped_lock lock(mutex_);
    declared = initializeConfiguration_.capabilities.has_value() && initializeConfiguration_.capabilities->hasExtension(*extensionId);
  }

  return declared && serverSupportsExtension(*extensionId);
}

auto Client::buildModernRequestHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList
{
  transport::http::HeaderList headers = buildMcpParamHeaders(message);
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return headers;
  }

  // F1-04: extension methods with a registered Mcp-Name mapping.
  const auto &request = std::get<jsonrpc::Request>(message);
  const std::optional<std::string> paramsField = extensionRegistry_.mcpNameField(request.method);
  if (paramsField.has_value() && request.params.has_value() && request.params->is_object() && request.params->contains(*paramsField) && (*request.params)[*paramsField].is_string())
  {
    headers.push_back(
      transport::http::Header {std::string(transport::http::kHeaderMcpName), transport::http::encodeMcpHeaderValue((*request.params)[*paramsField].as<std::string>())});
  }

  return headers;
}

auto Client::nextRequestId() -> jsonrpc::RequestId
{
  const std::scoped_lock lock(mutex_);
  return jsonrpc::RequestId {nextRequestId_++};
}

auto Client::applyInitializeDefaults(jsonrpc::Request &request) const -> void
{
  jsonrpc::JsonValue params = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  if (!params.is_object())
  {
    params = jsonrpc::JsonValue::object();
  }

  ClientInitializeConfiguration initializeConfiguration;
  {
    const std::scoped_lock lock(mutex_);
    initializeConfiguration = initializeConfiguration_;
  }

  if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string())
  {
    if (initializeConfiguration.protocolVersion.has_value())
    {
      params["protocolVersion"] = *initializeConfiguration.protocolVersion;
    }
    else
    {
      params["protocolVersion"] = latestLegacySupportedVersion(session_->supportedProtocolVersions());
    }
  }

  if (!params.contains("capabilities") || !params["capabilities"].is_object())
  {
    if (initializeConfiguration.capabilities.has_value())
    {
      params["capabilities"] = ::mcp::detail::clientCapabilitiesToJson(*initializeConfiguration.capabilities);
    }
    else
    {
      params["capabilities"] = jsonrpc::JsonValue::object();
    }
  }

  if (!params.contains("clientInfo") || !params["clientInfo"].is_object())
  {
    if (initializeConfiguration.clientInfo.has_value())
    {
      params["clientInfo"] = ::mcp::detail::implementationToJson(*initializeConfiguration.clientInfo);
    }
    else
    {
      const lifecycle::session::Implementation clientInfo {std::string(kDefaultClientName), std::string(kSdkVersion)};
      params["clientInfo"] = ::mcp::detail::implementationToJson(clientInfo);
    }
  }

  request.params = std::move(params);
}

auto Client::requestSchemaKey(const jsonrpc::RequestId &id) -> std::string
{
  if (std::holds_alternative<std::int64_t>(id))
  {
    return "i:" + std::to_string(std::get<std::int64_t>(id));
  }
  return "s:" + std::get<std::string>(id);
}

static auto maybeSendFollowUpListenCancel(bool sendFollowUpCancel,
                                          bool transportRunning,
                                          const std::optional<jsonrpc::RequestId> &listenRequestId,
                                          const std::function<void(std::string, std::optional<jsonrpc::JsonValue>)> &sender) noexcept -> std::exception_ptr
{
  if (!sendFollowUpCancel)
  {
    return nullptr;
  }

  if (transportRunning && listenRequestId.has_value())
  {
    try
    {
      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(*listenRequestId, "Subscription cancelled");
      sender(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
    }
    catch (...)
    {
      suppressException();
    }
  }

  return std::make_exception_ptr(std::runtime_error("subscriptions/listen was cancelled"));
}

static auto performTransportSend(const std::shared_ptr<transport::Transport> &transport, jsonrpc::Message message, bool &authorizationFailure) noexcept -> std::exception_ptr
{
  try
  {
    transport->send(std::move(message));
    return nullptr;
  }
  catch (const AuthorizationFailure &marked)
  {
    authorizationFailure = true;
    return marked.cause();
  }
  catch (const transport::http::HttpStatusError &error)
  {
    authorizationFailure = error.isAuthorizationFailure();
    return std::current_exception();
  }
  catch (...)
  {
    return std::current_exception();
  }
}

auto Client::dispatchOutboundMessage(jsonrpc::Message message) -> void
{
  std::shared_ptr<transport::Transport> transport;
  std::optional<std::string> requestKey;
  std::optional<jsonrpc::RequestId> listenRequestId;
  std::shared_ptr<ActiveSubscription> listenSubscription;
  std::shared_ptr<SendAuthContextCapture> authCapture;
  {
    const std::scoped_lock lock(mutex_);
    transport = transport_;
    if (std::holds_alternative<jsonrpc::Request>(message))
    {
      const auto &request = std::get<jsonrpc::Request>(message);
      const jsonrpc::RequestId &requestId = request.id;
      requestKey = requestSchemaKey(requestId);
      const auto captureIt = requestAuthCaptures_.find(*requestKey);
      if (captureIt != requestAuthCaptures_.end())
      {
        authCapture = std::move(captureIt->second);
        requestAuthCaptures_.erase(captureIt);
      }

      if (request.method == kSubscriptionsListenMethod)
      {
        const std::string idKey = subscriptionIdKey(requestId);
        const auto subIt = activeSubscriptions_.find(idKey);
        if (subIt == activeSubscriptions_.end() || !subIt->second || subIt->second->cancelled.load() || !subscriptionsEnabled_.load())
        {
          requestInputSchemas_.erase(*requestKey);
          throw std::runtime_error("subscriptions/listen was cancelled");
        }
        subIt->second->sendStarted = true;
        listenRequestId = requestId;
        listenSubscription = subIt->second;
      }
    }
  }

  if (!transport || !transport->isRunning())
  {
    if (requestKey.has_value())
    {
      clearRequestSendState(*requestKey);
    }
    throw std::runtime_error(!transport ? "Client transport is not attached" : "Client transport must be running before sending messages");
  }

  // An authorization failure (HTTP 401/403, or an exception of the token
  // provider) is recorded for the request, so the caller of
  // router_.sendRequest() can report it as is; the router itself gets the
  // original exception, as for any other failed send.
  bool authorizationFailure = false;
  std::exception_ptr failure;
  {
    const SendAuthContextCapture::Scope authCaptureScope(authCapture.get());
    const ActiveListenCancelScope listenCancelScope(listenSubscription ? &listenSubscription->cancelled : nullptr);
    failure = performTransportSend(transport, std::move(message), authorizationFailure);
  }
  if (listenSubscription != nullptr && failure == nullptr)
  {
    bool sendFollowUpCancel = false;
    {
      const std::scoped_lock lock(mutex_);
      listenSubscription->sendCompleted = true;
      sendFollowUpCancel = listenSubscription->cancelled.load() && listenSubscription->cancelSentViaNotification;
    }
    failure = maybeSendFollowUpListenCancel(sendFollowUpCancel,
                                            transport->isRunning(),
                                            listenRequestId,
                                            [this](std::string method, std::optional<jsonrpc::JsonValue> params) -> void
                                            { sendNotificationWithoutProbe(std::move(method), std::move(params)); });
  }
  if (requestKey.has_value())
  {
    const std::scoped_lock lock(mutex_);
    requestInputSchemas_.erase(*requestKey);
    if (authorizationFailure)
    {
      authorizationFailures_[*requestKey] = failure;
    }
  }

  if (failure != nullptr)
  {
    std::rethrow_exception(failure);
  }
}

auto Client::takeAuthorizationFailure(const jsonrpc::RequestId &id) -> std::exception_ptr
{
  const std::scoped_lock lock(mutex_);
  const auto recorded = authorizationFailures_.find(requestSchemaKey(id));
  if (recorded == authorizationFailures_.end())
  {
    return nullptr;
  }

  std::exception_ptr failure = std::move(recorded->second);
  authorizationFailures_.erase(recorded);
  return failure;
}

auto Client::isPendingInitializeResponse(const jsonrpc::Response &response) const -> bool
{
  const auto responseId = extractResponseId(response);
  if (!responseId.has_value())
  {
    return false;
  }

  const std::scoped_lock lock(mutex_);
  return pendingInitializeRequestId_.has_value() && *pendingInitializeRequestId_ == *responseId;
}

auto Client::postManagedTask(std::function<void()> task) -> bool
{
  const std::scoped_lock lock(mutex_);
  if (!asyncWorkEnabled_.load() || !asyncWorkPool_)
  {
    return false;
  }

  ErrorReporter reporter = errorReporter_;
  try
  {
    boost::asio::post(*asyncWorkPool_,
                      [this, task = std::move(task), reporter = std::move(reporter)]() mutable noexcept -> void
                      {
                        const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kAsyncWorker);
                        try
                        {
                          if (task)
                          {
                            task();
                          }
                        }
                        catch (const std::exception &error)
                        {
                          reportError(reporter, "Client::asyncWorkPool", error.what());
                        }
                        catch (...)
                        {
                          reportError(reporter, "Client::asyncWorkPool", "Unknown exception");
                        }
                        // Destroy user task captures while ClientOwnedThreadGuard is active.
                        try
                        {
                          task = nullptr;
                        }
                        catch (...)
                        {
                          suppressException();
                        }
                      });
  }
  catch (const std::exception &error)
  {
    reportError(reporter, "Client::asyncWorkPool::post", error.what());
    return false;
  }
  catch (...)
  {
    reportError(reporter, "Client::asyncWorkPool::post", "Unknown exception");
    return false;
  }

  return true;
}

auto Client::postCallbackTask(std::function<void()> task) -> bool
{
  const std::scoped_lock lock(mutex_);
  if (!callbackDispatchEnabled_.load() || !callbackDispatchPool_)
  {
    return false;
  }

  ErrorReporter reporter = errorReporter_;
  try
  {
    boost::asio::post(*callbackDispatchPool_,
                      [this, task = std::move(task), reporter = std::move(reporter)]() mutable noexcept -> void
                      {
                        const ClientOwnedThreadGuard threadGuard(*this, ClientThreadRole::kCallbackWorker);
                        try
                        {
                          if (task)
                          {
                            task();
                          }
                        }
                        catch (const std::exception &error)
                        {
                          reportError(reporter, "Client::callbackDispatchPool", error.what());
                        }
                        catch (...)
                        {
                          reportError(reporter, "Client::callbackDispatchPool", "Unknown exception");
                        }
                        // Destroy user callback captures while ClientOwnedThreadGuard is active.
                        try
                        {
                          task = nullptr;
                        }
                        catch (...)
                        {
                          suppressException();
                        }
                      });
  }
  catch (const std::exception &error)
  {
    reportError(reporter, "Client::callbackDispatchPool::post", error.what());
    return false;
  }
  catch (...)
  {
    reportError(reporter, "Client::callbackDispatchPool::post", "Unknown exception");
    return false;
  }

  return true;
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

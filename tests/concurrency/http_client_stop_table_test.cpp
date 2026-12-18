// Stop table of the HTTP client: a client is stopped from every place where the SDK calls the
// application, while another such call is in progress
// (.mydocs/plans/plan-concurrency-model.md, sections 6.5, 6.8 and 13, "Lessons become gates").
//
// The teardown matrix (teardown_matrix/) crosses pending protocol states with the handlers and
// callbacks of a client. This table crosses the calls into the application with each other, the
// hooks of the HTTP transport included: the checks of gate M3 found their defects there.
//
// Object. A mcp::client::Client with a session over Streamable HTTP (2025-11-25): initialize
// with MCP-Session-Id, the GET listen exchange, the DELETE of stop(). The peer is a loopback
// ScriptedPeer. Every cell has a runtime of its own.
// - builtin: Client::connectHttp(HttpClientOptions), the SDK's own exchanges. The endpoint is a
//   host name, so every exchange asks dnsResolver and then addressFilter. The peer leaves the
//   GET unanswered.
// - executor: Client::connectHttp(StreamableHttpClientOptions, executor) with
//   serializeExecutorCalls = false. The executor is the application's: it makes the exchange
//   with an HttpClientRuntime of its own, on the calling thread. The peer leaves the GET
//   unanswered.
// - executor-turns: the same with serializeExecutorCalls = true, the default. The calls of the
//   executor take turns, so a GET that stays open would keep every other exchange out: the peer
//   answers it with 405, and there is no listen loop.
//
// A cell is (wiring, pending, origin, action); its id is `wiring/pending/origin/action`.
//
// Calls into the application, where the SDK makes them, and what the cell does to get one:
// - request-handler: the handler of the request cm/act, on the handler executor. The cell
//   sends cm/carrier; the peer answers with an event stream that carries cm/act before the
//   response.
// - notification-handler: the handler of the notification cm/note, in the ordered callback
//   queue. The same carrier.
// - response-callback: the callback of sendRequestAsync("cm/async"), in the ordered queue.
// - session-reporter: SessionOptions::errorReporter, in the ordered queue. The carrier delivers
//   the notification cm/throw, whose handler throws.
// - transport-reporter: the errorReporter of the HTTP options, on the handler executor. The
//   peer closes the connection of the GET listen exchange: the listen loop reports the failure.
// - reconnect-delay: reconnectDelay of the HTTP options, on the blocking executor. The same
//   failure: the loop asks how long to pause.
// - token-pair, token-provider: accessTokenWithContext() and then accessToken() of the access
//   token provider, on the blocking executor, for the request cm/token (or for whatever
//   exchange asks first). The provider has no pair to give, so the client asks for both.
// - dns-resolver, address-filter (builtin): on the blocking executor, for the request
//   cm/address.
// - request-executor (executor wirings): the application's RequestExecutor, on the blocking
//   executor, for the request cm/exec. The call is held, or stops the client, before it makes
//   the exchange.
// - wait-before-reconnect (executor wirings): waitBeforeReconnect, on the blocking executor.
//   The peer answers the request cm/resume with an event stream that ends without the
//   response; the client asks for the rest with GET once the hook has returned.
//
// pending:
// - idle: nothing besides the session.
// - request-pending: sendRequest("cm/silent"), which the peer does not answer.
// - handler-sending: the handler of the request cm/send is inside
//   Client::sendNotification("cm/blocked"), whose exchange the peer does not answer.
// - held-<call>: a call of that kind has started and does not return until the cell lets it.
// - session-end-held-<call>: the call of that kind which the session DELETE of this very stop
//   needs does not return until the cell lets it, after the stop has returned.
//
// origin: `external` (a thread of the cell), `in-<call>` (a call of that kind performs the
// action and then returns), or two of them joined by `+`: both call stop() at the same time.
//
// action: `stop` (Client::stop()), `stop-timeout` (Client::stop(kStopTimeout)), `drop` (the
// last std::shared_ptr<Client> is released; the cell's own code uses a raw pointer).
//
// What a cell requires (client.hpp, Client::stop(); streamable_http_client_transport.hpp):
// (w) stop() and the destructor wait for a call into the application that is running: the
//     action does not return while a held-<call> has not, and stop(timeout) returns false at
//     its timeout. With handler-sending the stop ends the send, and the handler has returned
//     when the action returns.
// (b) Without a held call, and once the cell has let it return, the action returns within
//     kStopBound; so does the stop() that follows a stop(timeout) which gave up. A stop that
//     cannot send the session DELETE gives it up after sessionTerminationTimeout, which is
//     added to the bound: with session-end-held-<call>, and for a stop that the RequestExecutor
//     makes while its calls take turns (streamable_http_client_options.hpp).
// (a) Every future the cell got from sendRequest() before is ready when the action returns,
//     also when stop(timeout) returns false. Of two stops, when the last one returns.
// (c) No call into the application starts once the client has stopped: after the action
//     returned (of two stops, the last one), or after the stop() that follows a stop(timeout)
//     which gave up. Every hook counts its calls; the count must not move while the peer
//     answers late and the cell waits kQuiesceWindow. A call that had started before goes on
//     and is not counted again: the call of session-end-held-<call> is let go only now, and
//     nothing may follow it.
// (s) The DELETE that ends the session reaches the peer exactly once. Not at all in the two
//     cases of (b) that give it up; when one of two stops is made by a RequestExecutor whose
//     calls take turns, once or not at all.
//
// Not applicable:
// - two callbacks of the ordered queue (notification-handler, response-callback,
//   session-reporter): the queue runs one at a time, so the second cannot start while the first
//   is held or is stopping;
// - reconnect-delay held, or stopping, with a second call of the listen loop (reconnect-delay,
//   transport-reporter): there is one loop, and no GET is in flight while it asks for its
//   pause. One failure makes one report and one question, so those two can stop together;
// - executor-turns: two calls of the RequestExecutor at once, and the executor call of the
//   session DELETE while the executor is making the call that stops the client;
// - handler-sending with drop: a handler that is inside a call on the client must hold a
//   handle for it, so the last handle cannot be dropped meanwhile.
//
// Not covered: 2026-07-28 (no session; subscriptions/listen), the legacy HTTP+SSE fallback,
// Runtime::manual(), TLS, the calls of a task-augmented request, a held call together with two
// stops, and more than one pending state at a time.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/access_token_provider.hpp>
#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/client/client.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/runtime/runtime_options.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>
#include <mcp/transport/http/streamable_http_client.hpp>
#include <mcp/transport/http/streamable_http_client_options.hpp>

#include "cm_http_peer.hpp"
#include "cm_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace mcp_http = mcp::transport::http;
using cm_http::eventually;
using cm_http::initializeResult;
using cm_http::jsonRpcResultBody;
using cm_http::kPeerSafety;
using cm_http::Latch;
using cm_http::PeerRequest;
using cm_http::rawJsonRpcResult;
using cm_http::rawResponse;
using cm_http::resultFor;
using cm_http::ScriptedPeer;
using mcp::client::Client;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Response;
using Clock = std::chrono::steady_clock;

/// Bound for each step that sets a cell up.
constexpr std::chrono::milliseconds kSetupBound {5000};
/// A wait that lasts this long is a hang: the cell abandons the process.
constexpr std::chrono::milliseconds kHangLimit {10000};
/// Requirement (b).
constexpr std::chrono::milliseconds kStopBound {2000};
/// How long the cell watches that the action does not return while a call is held.
constexpr std::chrono::milliseconds kHeldWindow {120};
/// The timeout of the action `stop-timeout`.
constexpr std::chrono::milliseconds kStopTimeout {300};
/// Requirement (c).
constexpr std::chrono::milliseconds kQuiesceWindow {120};
/// sessionTerminationTimeout of every cell.
constexpr std::chrono::milliseconds kTermination {400};
/// How long a call that cannot be seen from outside (one that waits for the turn of the
/// executor) is given to get there, after the last step that can be seen.
constexpr std::chrono::milliseconds kSettle {40};

constexpr std::string_view kActMethod = "cm/act";
constexpr std::string_view kSendMethod = "cm/send";
constexpr std::string_view kNoteMethod = "cm/note";
constexpr std::string_view kThrowMethod = "cm/throw";
constexpr std::string_view kCarrierMethod = "cm/carrier";
constexpr std::string_view kSilentMethod = "cm/silent";
constexpr std::string_view kBlockedMethod = "cm/blocked";
constexpr std::string_view kAsyncMethod = "cm/async";
constexpr std::string_view kTokenMethod = "cm/token";
constexpr std::string_view kAddressMethod = "cm/address";
constexpr std::string_view kExecMethod = "cm/exec";
constexpr std::string_view kResumeMethod = "cm/resume";
constexpr std::string_view kResumeEventPrefix = "resume-";

// ---------------------------------------------------------------------------
// Axes
// ---------------------------------------------------------------------------

enum class Wiring : std::uint8_t
{
  kBuiltin,
  kExecutor,
  kExecutorTurns,
};

constexpr std::array<Wiring, 3> kWirings {Wiring::kBuiltin, Wiring::kExecutor, Wiring::kExecutorTurns};

/// A call into the application.
enum class Call : std::uint8_t
{
  kRequestHandler,
  kNotificationHandler,
  kResponseCallback,
  kSessionReporter,
  kTransportReporter,
  kReconnectDelay,
  kTokenPair,
  kTokenProvider,
  kDnsResolver,
  kAddressFilter,
  kRequestExecutor,
  kWaitBeforeReconnect,
};

constexpr std::size_t kCallCount = 12;

enum class Pending : std::uint8_t
{
  kIdle,
  kRequestPending,
  kHandlerSending,
  kCallHeld,
  kSessionEndHeld,
};

enum class Action : std::uint8_t
{
  kStop,
  kStopWithTimeout,
  kDrop,
};

constexpr std::array<Action, 3> kActions {Action::kStop, Action::kStopWithTimeout, Action::kDrop};

auto nameOf(Wiring wiring) -> std::string_view
{
  switch (wiring)
  {
    case Wiring::kBuiltin:
      return "builtin";
    case Wiring::kExecutor:
      return "executor";
    case Wiring::kExecutorTurns:
      return "executor-turns";
  }
  return "unknown";
}

auto nameOf(Call call) -> std::string_view
{
  switch (call)
  {
    case Call::kRequestHandler:
      return "request-handler";
    case Call::kNotificationHandler:
      return "notification-handler";
    case Call::kResponseCallback:
      return "response-callback";
    case Call::kSessionReporter:
      return "session-reporter";
    case Call::kTransportReporter:
      return "transport-reporter";
    case Call::kReconnectDelay:
      return "reconnect-delay";
    case Call::kTokenPair:
      return "token-pair";
    case Call::kTokenProvider:
      return "token-provider";
    case Call::kDnsResolver:
      return "dns-resolver";
    case Call::kAddressFilter:
      return "address-filter";
    case Call::kRequestExecutor:
      return "request-executor";
    case Call::kWaitBeforeReconnect:
      return "wait-before-reconnect";
  }
  return "unknown";
}

auto nameOf(Action action) -> std::string_view
{
  switch (action)
  {
    case Action::kStop:
      return "stop";
    case Action::kStopWithTimeout:
      return "stop-timeout";
    case Action::kDrop:
      return "drop";
  }
  return "unknown";
}

/// The calls into the application that a client of the wiring can make.
auto callsOf(Wiring wiring) -> std::vector<Call>
{
  switch (wiring)
  {
    case Wiring::kBuiltin:
      return {Call::kRequestHandler,
              Call::kNotificationHandler,
              Call::kResponseCallback,
              Call::kSessionReporter,
              Call::kTransportReporter,
              Call::kReconnectDelay,
              Call::kTokenPair,
              Call::kTokenProvider,
              Call::kDnsResolver,
              Call::kAddressFilter};
    case Wiring::kExecutor:
      return {Call::kRequestHandler,
              Call::kNotificationHandler,
              Call::kResponseCallback,
              Call::kSessionReporter,
              Call::kTransportReporter,
              Call::kReconnectDelay,
              Call::kTokenPair,
              Call::kTokenProvider,
              Call::kRequestExecutor,
              Call::kWaitBeforeReconnect};
    case Wiring::kExecutorTurns:
      return {Call::kRequestHandler,
              Call::kNotificationHandler,
              Call::kResponseCallback,
              Call::kSessionReporter,
              Call::kTokenPair,
              Call::kTokenProvider,
              Call::kRequestExecutor,
              Call::kWaitBeforeReconnect};
  }
  return {};
}

/// The calls into the application that the session DELETE of a stop makes. A client that is
/// stopping asks for the token with accessToken() alone.
auto sessionEndCallsOf(Wiring wiring) -> std::vector<Call>
{
  if (wiring == Wiring::kBuiltin)
  {
    return {Call::kTokenProvider, Call::kDnsResolver, Call::kAddressFilter};
  }
  return {Call::kTokenProvider, Call::kRequestExecutor};
}

/// Who performs the action: a thread of the cell, or a call of kind `call`.
struct Actor
{
  bool external = true;
  Call call = Call::kRequestHandler;

  [[nodiscard]] auto name() const -> std::string { return external ? std::string("external") : "in-" + std::string(nameOf(call)); }
  [[nodiscard]] auto isIn(Call kind) const -> bool { return !external && call == kind; }
};

struct Cell
{
  Wiring wiring = Wiring::kBuiltin;
  Pending pending = Pending::kIdle;
  /// The call that is held; meaningful with kCallHeld and kSessionEndHeld.
  Call held = Call::kRequestHandler;
  Actor origin;
  /// True: `second` stops at the same time as `origin`.
  bool two = false;
  Actor second;
  Action action = Action::kStop;

  [[nodiscard]] auto id() const -> std::string
  {
    std::string text(nameOf(wiring));
    text += '/';
    switch (pending)
    {
      case Pending::kIdle:
        text += "idle";
        break;
      case Pending::kRequestPending:
        text += "request-pending";
        break;
      case Pending::kHandlerSending:
        text += "handler-sending";
        break;
      case Pending::kCallHeld:
        text += "held-";
        text += nameOf(held);
        break;
      case Pending::kSessionEndHeld:
        text += "session-end-held-";
        text += nameOf(held);
        break;
    }
    text += '/';
    text += origin.name();
    if (two)
    {
      text += '+';
      text += second.name();
    }
    text += '/';
    text += nameOf(action);
    return text;
  }

  [[nodiscard]] auto actors() const -> std::vector<Actor> { return two ? std::vector<Actor> {origin, second} : std::vector<Actor> {origin}; }

  /// True when one of the stops is made by a call of kind @p kind.
  [[nodiscard]] auto stopsIn(Call kind) const -> bool { return origin.isIn(kind) || (two && second.isIn(kind)); }
};

auto allCells() -> std::vector<Cell>
{
  std::vector<Cell> cells;
  for (const Wiring wiring : kWirings)
  {
    const std::vector<Call> calls = callsOf(wiring);

    std::vector<Cell> pendings;
    pendings.push_back(Cell {wiring, Pending::kIdle});
    pendings.push_back(Cell {wiring, Pending::kRequestPending});
    pendings.push_back(Cell {wiring, Pending::kHandlerSending});
    for (const Call call : calls)
    {
      pendings.push_back(Cell {wiring, Pending::kCallHeld, call});
    }
    for (const Call call : sessionEndCallsOf(wiring))
    {
      pendings.push_back(Cell {wiring, Pending::kSessionEndHeld, call});
    }

    std::vector<Actor> origins;
    origins.push_back(Actor {});
    for (const Call call : calls)
    {
      origins.push_back(Actor {false, call});
    }

    for (const Cell &pending : pendings)
    {
      for (const Actor &origin : origins)
      {
        for (const Action action : kActions)
        {
          Cell cell = pending;
          cell.origin = origin;
          cell.action = action;
          cells.push_back(cell);
        }
      }
    }

    // Two stops at once: every pair of origins, the two calls of one kind included.
    for (std::size_t first = 0; first < origins.size(); ++first)
    {
      for (std::size_t second = std::max<std::size_t>(first, 1); second < origins.size(); ++second)
      {
        Cell cell {wiring, Pending::kIdle};
        cell.origin = origins.at(first);
        cell.two = true;
        cell.second = origins.at(second);
        cells.push_back(cell);
      }
    }
  }
  return cells;
}

auto runsInOrderedQueue(Call call) -> bool
{
  return call == Call::kNotificationHandler || call == Call::kResponseCallback || call == Call::kSessionReporter;
}

auto belongsToListenLoop(Call call) -> bool
{
  return call == Call::kReconnectDelay || call == Call::kTransportReporter;
}

constexpr std::string_view kOneAtATime = "the ordered callback queue runs one callback at a time: the two cannot run at once";
constexpr std::string_view kOneLoop = "there is one listen loop, and no GET is in flight while it asks reconnectDelay";
constexpr std::string_view kTurns = "the calls of the RequestExecutor take turns: the two cannot be made at once";

/// Why two calls of these kinds cannot be in progress at once; empty when they can.
auto cannotOverlap(Wiring wiring, Call first, Call second) -> std::optional<std::string>
{
  if (runsInOrderedQueue(first) && runsInOrderedQueue(second))
  {
    return std::string(kOneAtATime);
  }
  if (first == Call::kReconnectDelay && second == Call::kReconnectDelay)
  {
    return std::string(kOneLoop);
  }
  if (wiring == Wiring::kExecutorTurns && first == Call::kRequestExecutor && second == Call::kRequestExecutor)
  {
    return std::string(kTurns);
  }
  return std::nullopt;
}

/// Why the cell cannot exist; empty when it can.
auto notApplicable(const Cell &cell) -> std::optional<std::string>
{
  if (cell.two)
  {
    return cell.origin.external ? std::nullopt : cannotOverlap(cell.wiring, cell.origin.call, cell.second.call);
  }
  if (cell.pending == Pending::kHandlerSending && cell.action == Action::kDrop)
  {
    return "a handler that is inside a call on the client must hold a handle for it: no last handle can be dropped meanwhile";
  }
  if (cell.origin.external)
  {
    return std::nullopt;
  }
  if (cell.pending == Pending::kCallHeld)
  {
    if (cell.held == Call::kReconnectDelay && belongsToListenLoop(cell.origin.call))
    {
      return std::string(kOneLoop);
    }
    return cannotOverlap(cell.wiring, cell.held, cell.origin.call);
  }
  if (cell.pending == Pending::kSessionEndHeld && cell.wiring == Wiring::kExecutorTurns && cell.held == Call::kRequestExecutor && cell.origin.call == Call::kRequestExecutor)
  {
    return "the session DELETE cannot enter the RequestExecutor while the call that stops the client is in it";
  }
  return std::nullopt;
}

/// True when the pending state of the cell keeps the turn of the RequestExecutor, so that no
/// other exchange of the client gets anywhere while it lasts.
auto keepsTheTurn(const Cell &cell) -> bool
{
  if (cell.wiring != Wiring::kExecutorTurns)
  {
    return false;
  }
  return cell.pending == Pending::kRequestPending || cell.pending == Pending::kHandlerSending || (cell.pending == Pending::kCallHeld && cell.held == Call::kRequestExecutor);
}

/// True when the stop cannot send the session DELETE and gives it up (requirements (b), (s)).
auto givesTheSessionEndUp(const Cell &cell) -> bool
{
  return cell.pending == Pending::kSessionEndHeld || (cell.wiring == Wiring::kExecutorTurns && !cell.two && cell.origin.isIn(Call::kRequestExecutor));
}

// ---------------------------------------------------------------------------
// The hooks: what the application gives the client, instrumented
// ---------------------------------------------------------------------------

struct Slot
{
  Latch entered;
  Latch release;
  Latch returned;
};

/// Shared by every callable the cell hands to the client, by value: the SDK may call late.
class Hooks
{
public:
  /// Called first by every call into the application that the table names. What the next call
  /// of a kind does is set by armHold() and armAction(): wait until the cell lets it, or
  /// perform the action of the cell. Otherwise it returns at once.
  auto enter(Call call) -> void
  {
    count(call);
    Arms &arms = arms_.at(static_cast<std::size_t>(call));
    if (arms.hold.exchange(false))
    {
      held.entered.open();
      static_cast<void>(held.release.waitFor(kPeerSafety));
      held.returned.open();
      return;
    }

    std::uint32_t armed = arms.act.load();
    while (armed > 0 && !arms.act.compare_exchange_weak(armed, armed - 1))
    {
    }
    if (armed == 0)
    {
      return;
    }

    const std::size_t actor = actors_.fetch_add(1);
    Slot &slot = acting.at(actor);
    slot.entered.open();
    static_cast<void>(slot.release.waitFor(kPeerSafety));
    std::function<void(std::size_t)> action;
    {
      const std::scoped_lock lock(mutex_);
      action = action_;
    }
    if (action)
    {
      action(actor);
    }
    slot.returned.open();
  }

  /// A call into the application that the cell neither holds nor acts in.
  auto count(Call call) -> void
  {
    entries_.at(static_cast<std::size_t>(call)).fetch_add(1);
    if (frozen_.load())
    {
      const std::scoped_lock lock(mutex_);
      late_.emplace_back(nameOf(call));
    }
  }

  auto armHold(Call call) -> void { arms_.at(static_cast<std::size_t>(call)).hold.store(true); }
  auto armAction(Call call) -> void { arms_.at(static_cast<std::size_t>(call)).act.fetch_add(1); }

  auto setAction(std::function<void(std::size_t)> action) -> void
  {
    const std::scoped_lock lock(mutex_);
    action_ = std::move(action);
  }

  [[nodiscard]] auto entriesOf(Call call) const -> std::uint64_t { return entries_.at(static_cast<std::size_t>(call)).load(); }

  /// The client has stopped: a call that starts from now on breaks requirement (c).
  auto freeze() -> void { frozen_.store(true); }

  [[nodiscard]] auto late() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return late_;
  }

  /// The held call, and the calls that perform the action, in the order in which they started.
  Slot held;
  std::array<Slot, 2> acting;

private:
  struct Arms
  {
    std::atomic<bool> hold {false};
    std::atomic<std::uint32_t> act {0};
  };

  std::array<Arms, kCallCount> arms_;
  std::array<std::atomic<std::uint64_t>, kCallCount> entries_ {};
  std::atomic<std::size_t> actors_ {0};
  std::atomic<bool> frozen_ {false};
  mutable std::mutex mutex_;
  std::function<void(std::size_t)> action_;
  std::vector<std::string> late_;
};

/// An access token provider that has no (token, context) pair to give: the client asks
/// accessTokenWithContext() first and then accessToken() and authorizationContext().
class TableProvider final : public mcp::auth::AccessTokenProvider
{
public:
  explicit TableProvider(std::shared_ptr<Hooks> hooks)
    : hooks_(std::move(hooks))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    hooks_->enter(Call::kTokenProvider);
    return std::string("table-token");
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    hooks_->enter(Call::kTokenPair);
    return std::nullopt;
  }

  auto handleUnauthorized(const mcp::auth::AccessTokenRejection & /*rejection*/) -> void override { hooks_->count(Call::kTokenProvider); }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override
  {
    hooks_->count(Call::kTokenProvider);
    return std::nullopt;
  }

private:
  std::shared_ptr<Hooks> hooks_;
};

// ---------------------------------------------------------------------------
// The peer
// ---------------------------------------------------------------------------

struct PeerState
{
  auto notePost(const std::string &method) -> void
  {
    {
      const std::scoped_lock lock(mutex);
      ++posts[method];
    }
    changed.notify_all();
  }

  [[nodiscard]] auto waitForPost(const std::string &method, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, limit, [this, &method]() -> bool { return posts[method] > 0; });
  }

  [[nodiscard]] auto waitForListenGet(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, limit, [this]() -> bool { return listenGets > 0; });
  }

  /// The GET listen exchange that is open ends without an answer.
  auto failListen() -> void
  {
    {
      const std::scoped_lock lock(mutex);
      ++listenFailures;
    }
    changed.notify_all();
  }

  /// The end of the cell: everything the peer holds is answered or let go.
  auto release() -> void
  {
    {
      const std::scoped_lock lock(mutex);
      released = true;
    }
    changed.notify_all();
  }

  [[nodiscard]] auto deleteCount() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return deletes;
  }

  /// False: the peer answers the GET listen exchange with 405. Set before the client starts.
  bool listenOffered = true;

  std::mutex mutex;
  std::condition_variable changed;
  bool released = false;
  std::size_t listenGets = 0;
  std::size_t listenFailures = 0;
  std::size_t deletes = 0;
  std::size_t inboundRequests = 0;
  std::map<std::string, std::size_t> posts;
  /// The requests cm/resume whose response the peer still owes, by the id of their event.
  std::map<std::string, JsonValue> resumable;
};

auto eventOf(const std::string &json) -> std::string
{
  return "event: message\ndata: " + json + "\n\n";
}

/// The event stream that answers cm/carrier: the message its params ask for, then the response.
auto carrierBody(const PeerRequest &request, const std::shared_ptr<PeerState> &state) -> std::string
{
  std::string deliver;
  try
  {
    const JsonValue document = JsonValue::parse(request.body);
    deliver = document.at("params").at("deliver").as<std::string>();
  }
  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - an unreadable carrier delivers the notification that throws
  {
  }

  JsonValue inbound = JsonValue::object();
  inbound["jsonrpc"] = "2.0";
  inbound["params"] = JsonValue::object();
  if (deliver == "request" || deliver == "sending")
  {
    std::size_t number = 0;
    {
      const std::scoped_lock lock(state->mutex);
      number = ++state->inboundRequests;
    }
    inbound["id"] = "peer-" + std::to_string(number);
    inbound["method"] = std::string(deliver == "request" ? kActMethod : kSendMethod);
  }
  else if (deliver == "notification")
  {
    inbound["method"] = std::string(kNoteMethod);
  }
  else
  {
    inbound["method"] = std::string(kThrowMethod);
  }

  return eventOf(inbound.to_string()) + eventOf(jsonRpcResultBody(request.rpcId.value_or(JsonValue::object()), JsonValue::object()));
}

/// The value of the Last-Event-ID header of @p request; empty when it has none.
auto lastEventIdOf(const PeerRequest &request) -> std::string
{
  std::string lowered = request.head;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char character) -> char { return static_cast<char>(std::tolower(character)); });
  const std::string_view name = "\r\nlast-event-id:";
  const std::size_t found = lowered.find(name);
  if (found == std::string::npos)
  {
    return {};
  }
  const std::size_t begin = found + name.size();
  const std::size_t end = std::min(request.head.find("\r\n", begin), request.head.size());
  std::string value = request.head.substr(begin, end - begin);
  value.erase(0, value.find_first_not_of(" \t"));
  value.erase(value.find_last_not_of(" \t") + 1);
  return value;
}

auto peerScript(const std::shared_ptr<PeerState> &state) -> ScriptedPeer::Script
{
  return [state](const PeerRequest &request, const ScriptedPeer::Writer &write) -> void
  {
    if (request.method == "GET")
    {
      const std::string lastEventId = lastEventIdOf(request);
      if (lastEventId.rfind(kResumeEventPrefix, 0) == 0)
      {
        // The rest of the response stream of a cm/resume: its response.
        std::optional<JsonValue> id;
        {
          const std::scoped_lock lock(state->mutex);
          if (const auto owed = state->resumable.find(lastEventId); owed != state->resumable.end())
          {
            id = owed->second;
            state->resumable.erase(owed);
          }
        }
        if (id.has_value())
        {
          static_cast<void>(write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", eventOf(jsonRpcResultBody(*id, JsonValue::object())))));
        }
        return;
      }

      std::unique_lock lock(state->mutex);
      ++state->listenGets;
      state->changed.notify_all();
      if (!state->listenOffered)
      {
        lock.unlock();
        static_cast<void>(write(rawResponse(405, "Method Not Allowed")));
        return;
      }
      // The listen exchange: left unanswered until the cell fails it or ends.
      static_cast<void>(state->changed.wait_for(lock, kPeerSafety, [&state]() -> bool { return state->released || state->listenFailures > 0; }));
      if (state->listenFailures > 0)
      {
        --state->listenFailures;
      }
      return;
    }
    if (request.method == "DELETE")
    {
      {
        const std::scoped_lock lock(state->mutex);
        ++state->deletes;
      }
      static_cast<void>(write(rawResponse(200, "OK")));
      return;
    }
    if (request.method != "POST")
    {
      static_cast<void>(write(rawResponse(405, "Method Not Allowed")));
      return;
    }
    if (request.isPost("initialize"))
    {
      static_cast<void>(write(rawJsonRpcResult(request, initializeResult(), "Mcp-Session-Id: stop-table-session\r\n")));
      return;
    }

    state->notePost(request.rpcMethod);
    if (request.rpcMethod == kBlockedMethod)
    {
      std::unique_lock lock(state->mutex);
      static_cast<void>(state->changed.wait_for(lock, kPeerSafety, [&state]() -> bool { return state->released; }));
      lock.unlock();
      static_cast<void>(write(rawResponse(202, "Accepted")));
      return;
    }
    if (!request.rpcId.has_value() || request.rpcMethod.empty())
    {
      // A notification, or the client's answer to a request of the peer.
      static_cast<void>(write(rawResponse(202, "Accepted")));
      return;
    }
    if (request.rpcMethod == kSilentMethod)
    {
      std::unique_lock lock(state->mutex);
      static_cast<void>(state->changed.wait_for(lock, kPeerSafety, [&state]() -> bool { return state->released; }));
      lock.unlock();
      static_cast<void>(write(rawJsonRpcResult(request, JsonValue::object())));
      return;
    }
    if (request.rpcMethod == kCarrierMethod)
    {
      static_cast<void>(write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", carrierBody(request, state))));
      return;
    }
    if (request.rpcMethod == kResumeMethod)
    {
      // A stream that names its place and ends without the response: the client asks for the
      // rest with GET and Last-Event-ID, after waitBeforeReconnect.
      std::string eventId;
      {
        const std::scoped_lock lock(state->mutex);
        eventId = std::string(kResumeEventPrefix) + std::to_string(state->posts[std::string(kResumeMethod)]);
        state->resumable[eventId] = *request.rpcId;
      }
      static_cast<void>(write(rawResponse(200, "OK", "Content-Type: text/event-stream\r\n", "id: " + eventId + "\nretry: 5\ndata:\n\n")));
      return;
    }
    static_cast<void>(write(rawJsonRpcResult(request, resultFor(request.rpcMethod))));
  };
}

// ---------------------------------------------------------------------------
// The rig of one cell
// ---------------------------------------------------------------------------

/// The last owning handle of the client. The cell's code uses a raw pointer.
struct OwnerSlot
{
  std::mutex mutex;
  std::shared_ptr<Client> client;
};

/// The futures the cell got from sendRequest().
class Futures
{
public:
  auto keep(std::string label, std::future<Response> future) -> void
  {
    const std::scoped_lock lock(mutex_);
    futures_.emplace_back(std::move(label), future.share());
  }

  [[nodiscard]] auto notReady() const -> std::vector<std::string>
  {
    std::vector<std::string> labels;
    const std::scoped_lock lock(mutex_);
    for (const auto &[label, future] : futures_)
    {
      if (future.wait_for(std::chrono::seconds {0}) != std::future_status::ready)
      {
        labels.push_back(label);
      }
    }
    return labels;
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::pair<std::string, std::shared_future<Response>>> futures_;
};

/// What one stop of the cell did. Written by the thread that performs it before `returned` opens.
struct ActionRecord
{
  Latch returned;
  bool gaveUp = false;
  /// handler-sending: whether the handler had returned when the action did.
  bool sendingHandlerReturned = false;
  std::string error;
  std::vector<std::string> unready;
  Clock::time_point begun;
  Clock::time_point ended;
};

using Records = std::array<std::shared_ptr<ActionRecord>, 2>;

struct Rig
{
  explicit Rig(Wiring wiring)
    : peer(peerScript(peerState))
  {
    {
      const std::scoped_lock lock(peerState->mutex);
      peerState->listenOffered = wiring != Wiring::kExecutorTurns;
    }
    mcp::runtime::RuntimeOptions options;
    options.ioThreads = 2;
    options.handlerThreads = 4;
    options.blockingThreads = 6;
    runtime = mcp::runtime::Runtime::create(options);
  }

  std::shared_ptr<Hooks> hooks = std::make_shared<Hooks>();
  std::shared_ptr<PeerState> peerState = std::make_shared<PeerState>();
  std::shared_ptr<OwnerSlot> owner = std::make_shared<OwnerSlot>();
  std::shared_ptr<Futures> futures = std::make_shared<Futures>();
  /// The handler of cm/send: entered, let go into its send, returned.
  std::shared_ptr<Slot> sending = std::make_shared<Slot>();
  ScriptedPeer peer;
  std::shared_ptr<mcp::runtime::Runtime> runtime;
  Client *client = nullptr;
};

auto readyAnswer(const mcp::jsonrpc::Request &request) -> std::future<Response>
{
  mcp::jsonrpc::SuccessResponse answer;
  answer.id = request.id;
  answer.result = JsonValue::object();
  std::promise<Response> ready;
  ready.set_value(Response {std::move(answer)});
  return ready.get_future();
}

auto registerHandlers(Client &client, const std::shared_ptr<Hooks> &hooks, const std::shared_ptr<Slot> &sending) -> void
{
  client.registerRequestHandler(std::string(kActMethod),
                                [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<Response>
                                {
                                  hooks->enter(Call::kRequestHandler);
                                  return readyAnswer(request);
                                });
  // The handler keeps no handle of the client: the cell stops it before the client is released.
  client.registerRequestHandler(std::string(kSendMethod),
                                [hooks, sending, raw = &client](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Request &request) -> std::future<Response>
                                {
                                  hooks->count(Call::kRequestHandler);
                                  sending->entered.open();
                                  static_cast<void>(sending->release.waitFor(kPeerSafety));
                                  try
                                  {
                                    raw->sendNotification(std::string(kBlockedMethod));
                                  }
                                  catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a stop ends the send with an error
                                  {
                                  }
                                  sending->returned.open();
                                  return readyAnswer(request);
                                });
  client.registerNotificationHandler(std::string(kNoteMethod),
                                     [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { hooks->enter(Call::kNotificationHandler); });
  client.registerNotificationHandler(std::string(kThrowMethod),
                                     [hooks](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void
                                     {
                                       hooks->count(Call::kNotificationHandler);
                                       throw std::runtime_error("stop table: reported on purpose");
                                     });
}

auto connect(Rig &rig, Wiring wiring) -> void
{
  const std::shared_ptr<Hooks> hooks = rig.hooks;

  mcp::lifecycle::session::SessionOptions sessionOptions;
  sessionOptions.runtime = rig.runtime;
  sessionOptions.errorReporter = [hooks](const mcp::ErrorEvent &) -> void { hooks->enter(Call::kSessionReporter); };
  std::shared_ptr<Client> client = Client::create(std::move(sessionOptions));
  registerHandlers(*client, hooks, rig.sending);

  const mcp::ErrorReporter transportReporter = [hooks](const mcp::ErrorEvent &) -> void { hooks->enter(Call::kTransportReporter); };
  const std::function<std::chrono::milliseconds(std::uint32_t)> reconnectDelay = [hooks](std::uint32_t) -> std::chrono::milliseconds
  {
    hooks->enter(Call::kReconnectDelay);
    return std::chrono::milliseconds {1};
  };

  if (wiring == Wiring::kBuiltin)
  {
    std::string endpointUrl = rig.peer.endpointUrl();
    const std::string literal = "127.0.0.1";
    endpointUrl.replace(endpointUrl.find(literal), literal.size(), "stop-table.test");

    mcp_http::HttpClientOptions options;
    options.endpointUrl = endpointUrl;
    options.sessionTerminationTimeout = kTermination;
    options.accessTokenProvider = std::make_shared<TableProvider>(hooks);
    options.errorReporter = transportReporter;
    options.reconnectDelay = reconnectDelay;
    options.dnsResolver = [hooks](std::string_view) -> std::vector<std::string>
    {
      hooks->enter(Call::kDnsResolver);
      return {"127.0.0.1"};
    };
    options.addressFilter = [hooks](std::string_view) -> bool
    {
      hooks->enter(Call::kAddressFilter);
      return true;
    };
    client->connectHttp(options);
  }
  else
  {
    // The application's executor: an exchange on the calling thread, with a runtime of its own.
    mcp_http::HttpClientOptions exchangeOptions;
    exchangeOptions.endpointUrl = rig.peer.endpointUrl();
    const auto exchanges = std::make_shared<mcp_http::HttpClientRuntime>(std::move(exchangeOptions));

    mcp_http::StreamableHttpClientOptions options;
    options.endpointUrl = rig.peer.endpointUrl();
    options.serializeExecutorCalls = wiring == Wiring::kExecutorTurns;
    options.sessionTerminationTimeout = kTermination;
    options.defaultRetryMilliseconds = 5;
    options.accessTokenProvider = std::make_shared<TableProvider>(hooks);
    options.errorReporter = transportReporter;
    options.reconnectDelay = reconnectDelay;
    options.waitBeforeReconnect = [hooks](std::uint32_t) -> void { hooks->enter(Call::kWaitBeforeReconnect); };
    client->connectHttp(std::move(options),
                        [hooks, exchanges](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
                        {
                          hooks->enter(Call::kRequestExecutor);
                          return exchanges->execute(request);
                        });
  }

  client->start();
  rig.client = client.get();
  const std::scoped_lock lock(rig.owner->mutex);
  rig.owner->client = std::move(client);
}

auto carry(Rig &rig, std::string_view deliver) -> void
{
  JsonValue params = JsonValue::object();
  params["deliver"] = std::string(deliver);
  rig.futures->keep(std::string(kCarrierMethod) + " (" + std::string(deliver) + ")", rig.client->sendRequest(std::string(kCarrierMethod), std::move(params)));
}

auto sendPlain(Rig &rig, std::string_view method) -> void
{
  rig.futures->keep(std::string(method), rig.client->sendRequest(std::string(method), JsonValue::object()));
}

/// Makes the client make a call of kind @p call.
auto trigger(Rig &rig, Call call) -> void
{
  switch (call)
  {
    case Call::kRequestHandler:
      carry(rig, "request");
      return;
    case Call::kNotificationHandler:
      carry(rig, "notification");
      return;
    case Call::kSessionReporter:
      carry(rig, "throwing");
      return;
    case Call::kResponseCallback:
      rig.client->sendRequestAsync(std::string(kAsyncMethod), JsonValue::object(), [hooks = rig.hooks](const Response &) -> void { hooks->enter(Call::kResponseCallback); });
      return;
    case Call::kTransportReporter:
    case Call::kReconnectDelay:
      rig.peerState->failListen();
      return;
    case Call::kTokenPair:
    case Call::kTokenProvider:
      sendPlain(rig, kTokenMethod);
      return;
    case Call::kDnsResolver:
    case Call::kAddressFilter:
      sendPlain(rig, kAddressMethod);
      return;
    case Call::kRequestExecutor:
      sendPlain(rig, kExecMethod);
      return;
    case Call::kWaitBeforeReconnect:
      sendPlain(rig, kResumeMethod);
      return;
  }
}

/// What the stops of a cell share: how many there are, and how many have returned.
struct Verdict
{
  explicit Verdict(std::size_t stops)
    : expected(stops)
  {
  }

  std::size_t expected;
  std::atomic<std::size_t> returned {0};
};

/// The action of the cell, for whatever thread performs it; the argument says which stop it is.
auto makeAction(const Rig &rig, Action action, const Records &records, const std::shared_ptr<Verdict> &verdict) -> std::function<void(std::size_t)>
{
  // The hooks hold this function: a raw pointer, or the two would own each other.
  return [client = rig.client, owner = rig.owner, futures = rig.futures, sending = rig.sending, hooks = rig.hooks.get(), action, records, verdict](std::size_t actor) -> void
  {
    ActionRecord &record = *records.at(actor);
    record.begun = Clock::now();
    bool stopped = true;
    try
    {
      switch (action)
      {
        case Action::kStop:
          client->stop();
          break;
        case Action::kStopWithTimeout:
          stopped = client->stop(kStopTimeout);
          break;
        case Action::kDrop:
        {
          std::shared_ptr<Client> last;
          {
            const std::scoped_lock lock(owner->mutex);
            last = std::move(owner->client);
          }
          last.reset();
          break;
        }
      }
    }
    catch (const std::exception &error)
    {
      record.error = error.what();
    }
    catch (...)
    {
      record.error = "an exception that is no std::exception";
    }
    record.ended = Clock::now();
    // Of two stops only the last one says that the client has stopped: one that a hook of
    // the transport makes does not wait for the other (client.hpp).
    const bool last = verdict->returned.fetch_add(1) + 1 == verdict->expected;
    if (stopped && last)
    {
      hooks->freeze();
    }
    record.gaveUp = !stopped;
    record.sendingHandlerReturned = sending->returned.isOpen();
    if (last)
    {
      record.unready = futures->notReady();
    }
    record.returned.open();
  };
}

struct CellResult
{
  std::vector<std::string> problems;
  std::chrono::milliseconds took {0};
  std::size_t deletes = 0;
};

[[noreturn]] auto abandon(const Cell &cell, std::string_view what) -> void
{
  std::cout << "CM-STOP-CELL " << cell.id() << " result=timeout | " << what << '\n';
  cm_support::failAndAbandon("stop table cell " + cell.id() + ": " + std::string(what));
}

auto toMilliseconds(Clock::duration duration) -> std::chrono::milliseconds
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
}

auto joined(const std::vector<std::string> &items) -> std::string
{
  std::string text;
  for (const std::string &item : items)
  {
    text += text.empty() ? "" : ", ";
    text += item;
  }
  return text;
}

/// Waits until a send that the cell cannot see any further has asked for its token, and gives
/// it kSettle to get to the turn of the executor it waits for.
auto waitUntilAskedForToken(const Hooks &hooks, std::uint64_t before) -> bool
{
  if (!eventually([&hooks, before]() -> bool { return hooks.entriesOf(Call::kTokenProvider) > before; }, kSetupBound))
  {
    return false;
  }
  std::this_thread::sleep_for(kSettle);
  return true;
}

auto runCell(const Cell &cell) -> CellResult
{
  CellResult result;
  std::vector<std::string> &problems = result.problems;
  Rig rig(cell.wiring);
  const std::shared_ptr<Hooks> hooks = rig.hooks;
  const std::vector<Actor> actors = cell.actors();
  const Records records {std::make_shared<ActionRecord>(), std::make_shared<ActionRecord>()};
  const auto verdict = std::make_shared<Verdict>(actors.size());
  const bool callHeld = cell.pending == Pending::kCallHeld;
  const bool sessionEndHeld = cell.pending == Pending::kSessionEndHeld;
  const bool stopsInTurn = cell.wiring == Wiring::kExecutorTurns && cell.stopsIn(Call::kRequestExecutor);
  // The stop is made inside the executor and the pending send needs the executor: that send
  // waits for its turn and does not reach the peer.
  const bool pendingReachesPeer = !(keepsTheTurn(cell) && stopsInTurn);
  // An origin that needs an exchange has to start before the pending state takes the turn.
  const bool originFirst = keepsTheTurn(cell) && cell.pending != Pending::kHandlerSending;
  std::vector<std::thread> externalThreads;
  std::size_t callsThatAct = 0;
  bool actionStarted = false;
  bool ready = true;
  const auto setupFailed = [&ready, &problems](std::string what) -> void
  {
    ready = false;
    problems.push_back("setup: " + std::move(what));
  };

  // -- the session
  connect(rig, cell.wiring);
  {
    std::future<Response> initialized = rig.client->initialize();
    if (initialized.wait_for(kSetupBound) != std::future_status::ready || !std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initialized.get()))
    {
      setupFailed("initialize did not succeed");
    }
  }
  if (ready && !rig.peerState->waitForListenGet(kSetupBound))
  {
    setupFailed("the GET listen exchange did not reach the peer");
  }
  hooks->setAction(makeAction(rig, cell.action, records, verdict));

  const auto setUpPending = [&cell, &rig, &hooks, &setupFailed, pendingReachesPeer]() -> void
  {
    if (cell.pending == Pending::kRequestPending)
    {
      const std::uint64_t tokenCalls = hooks->entriesOf(Call::kTokenProvider);
      sendPlain(rig, kSilentMethod);
      if (pendingReachesPeer ? !rig.peerState->waitForPost(std::string(kSilentMethod), kSetupBound) : !waitUntilAskedForToken(*hooks, tokenCalls))
      {
        setupFailed("the pending request did not get as far as planned");
      }
    }
    else if (cell.pending == Pending::kCallHeld)
    {
      hooks->armHold(cell.held);
      trigger(rig, cell.held);
      if (!hooks->held.entered.waitFor(kSetupBound))
      {
        setupFailed("the call that was to be held did not start");
      }
    }
  };

  const auto startOrigins = [&rig, &hooks, &actors, &setupFailed, &callsThatAct]() -> void
  {
    std::vector<Call> calls;
    for (const Actor &actor : actors)
    {
      if (!actor.external)
      {
        calls.push_back(actor.call);
      }
    }
    // A call of the executor keeps its turn while it waits to act: it starts last.
    static_cast<void>(std::stable_partition(calls.begin(), calls.end(), [](Call call) -> bool { return call != Call::kRequestExecutor; }));

    // One failure of the listen exchange makes the report and the question.
    if (calls.size() == 2 && calls.front() != calls.back() && belongsToListenLoop(calls.front()) && belongsToListenLoop(calls.back()))
    {
      hooks->armAction(calls.front());
      hooks->armAction(calls.back());
      trigger(rig, calls.front());
    }
    else
    {
      // One after the other, each armed only once the one before it has started: the
      // exchange that leads to the first must not be taken for the second.
      for (std::size_t index = 0; index < calls.size(); ++index)
      {
        hooks->armAction(calls.at(index));
        trigger(rig, calls.at(index));
        if (!hooks->acting.at(index).entered.waitFor(kSetupBound))
        {
          setupFailed("a call that was to perform the action did not start");
          return;
        }
      }
    }
    for (std::size_t index = 0; index < calls.size(); ++index)
    {
      if (!hooks->acting.at(index).entered.waitFor(kSetupBound))
      {
        setupFailed("a call that was to perform the action did not start");
        return;
      }
    }
    callsThatAct = calls.size();
  };

  // -- the pending state, and the calls that will perform the action
  if (ready && cell.pending == Pending::kHandlerSending)
  {
    carry(rig, "sending");
    if (!rig.sending->entered.waitFor(kSetupBound))
    {
      setupFailed("the handler that was to send did not start");
    }
  }
  if (ready && !originFirst)
  {
    setUpPending();
  }
  if (ready)
  {
    startOrigins();
  }
  if (ready && originFirst)
  {
    setUpPending();
  }
  if (ready && cell.pending == Pending::kHandlerSending)
  {
    const std::uint64_t tokenCalls = hooks->entriesOf(Call::kTokenProvider);
    rig.sending->release.open();
    if (pendingReachesPeer ? !rig.peerState->waitForPost(std::string(kBlockedMethod), kSetupBound) : !waitUntilAskedForToken(*hooks, tokenCalls))
    {
      setupFailed("the send of the handler did not get as far as planned");
    }
  }
  if (ready && sessionEndHeld)
  {
    // From here on the next call of this kind is the one the session DELETE makes.
    hooks->armHold(cell.held);
  }

  // -- the action
  if (ready)
  {
    for (std::size_t actor = callsThatAct; actor < actors.size(); ++actor)
    {
      externalThreads.emplace_back([action = makeAction(rig, cell.action, records, verdict), actor]() -> void { action(actor); });
    }
    for (std::size_t actor = 0; actor < callsThatAct; ++actor)
    {
      hooks->acting.at(actor).release.open();
    }
    actionStarted = true;
  }
  const std::chrono::milliseconds stopBound = givesTheSessionEndUp(cell) || (cell.two && stopsInTurn) ? kStopBound + kTermination : kStopBound;
  const ActionRecord &first = *records.at(0);

  // -- (w): the action waits for the held call
  Clock::time_point measuredFrom {};
  bool measureFromRelease = false;
  if (actionStarted && callHeld)
  {
    if (cell.action == Action::kStopWithTimeout)
    {
      if (!first.returned.waitFor(kStopTimeout + kStopBound))
      {
        problems.emplace_back("(w) stop(timeout) had not returned " + std::to_string(kStopBound.count()) + " ms after its timeout while a call was held");
      }
      else
      {
        if (!first.gaveUp)
        {
          problems.emplace_back("(w) stop(timeout) returned true while the held call was still running");
        }
        if (first.ended - first.begun < kStopTimeout - std::chrono::milliseconds {20})
        {
          problems.emplace_back("(w) stop(timeout) returned after " + std::to_string(toMilliseconds(first.ended - first.begun).count()) + " ms, before its timeout");
        }
      }
    }
    else if (first.returned.waitFor(kHeldWindow))
    {
      problems.emplace_back("(w) the action returned while the held call was still running");
    }
    else
    {
      measureFromRelease = true;
    }
  }

  // -- the held call returns
  if (callHeld)
  {
    measuredFrom = Clock::now();
    hooks->held.release.open();
    if (hooks->held.entered.isOpen() && !hooks->held.returned.waitFor(kHangLimit))
    {
      abandon(cell, "the held call did not return after the cell had let it");
    }
  }

  // -- (b), (a): the action returns
  bool gaveUp = false;
  if (actionStarted)
  {
    for (std::size_t actor = 0; actor < actors.size(); ++actor)
    {
      const ActionRecord &record = *records.at(actor);
      if (!record.returned.waitFor(kHangLimit))
      {
        abandon(cell, actors.size() == 1 ? "the action did not return" : "one of the two stops did not return");
      }
      const Clock::duration took = measureFromRelease ? record.ended - measuredFrom : record.ended - record.begun;
      result.took = std::max(result.took, toMilliseconds(took));
      const std::chrono::milliseconds bound = (callHeld && cell.action == Action::kStopWithTimeout) ? kStopTimeout + kStopBound : stopBound;
      if (took > bound)
      {
        problems.emplace_back("(b) the action took " + std::to_string(toMilliseconds(took).count()) + " ms");
      }
      if (!record.error.empty())
      {
        problems.emplace_back("the action threw: " + record.error);
      }
      if (record.gaveUp && !(callHeld && cell.action == Action::kStopWithTimeout))
      {
        problems.emplace_back("stop(timeout) returned false although no call into the application was held");
      }
      if (!record.unready.empty())
      {
        problems.emplace_back("(a) not ready when the action returned: " + joined(record.unready));
      }
      if (cell.pending == Pending::kHandlerSending && !record.gaveUp && !record.sendingHandlerReturned)
      {
        problems.emplace_back("(w) the action returned while the handler that was sending had not returned");
      }
      gaveUp = gaveUp || record.gaveUp;
    }
  }
  for (std::thread &thread : externalThreads)
  {
    thread.join();
  }
  for (std::size_t actor = 0; actionStarted && actor < callsThatAct; ++actor)
  {
    if (!hooks->acting.at(actor).returned.waitFor(kHangLimit))
    {
      abandon(cell, "a call that performed the action did not return");
    }
  }

  // Whatever did not get as far as planned must not wait for the cell any longer.
  for (Slot &slot : hooks->acting)
  {
    slot.release.open();
  }
  rig.sending->release.open();

  // A stop() of the cell's own: the one that follows a stop(timeout) which gave up, which is
  // judged, or the one that cleans up after every other action, which is not.
  const auto stopRemaining = [&cell, &rig, &problems, &hooks](bool judged) -> void
  {
    Client *remaining = nullptr;
    {
      const std::scoped_lock lock(rig.owner->mutex);
      remaining = rig.owner->client.get();
    }
    if (remaining == nullptr)
    {
      return;
    }

    const auto finalStop = std::make_shared<ActionRecord>();
    const bool returned = cm_support::completesWithin(kHangLimit,
                                                      [remaining, raw = hooks.get(), futures = rig.futures, finalStop]() -> void
                                                      {
                                                        finalStop->begun = Clock::now();
                                                        remaining->stop();
                                                        finalStop->ended = Clock::now();
                                                        raw->freeze();
                                                        finalStop->unready = futures->notReady();
                                                      });
    if (!returned)
    {
      abandon(cell, judged ? "the stop() after a stop(timeout) that gave up did not return" : "the stop() that cleans the cell up did not return");
    }
    if (!judged)
    {
      return;
    }
    if (finalStop->ended - finalStop->begun > kStopBound)
    {
      problems.emplace_back("(b) the stop() after the stop(timeout) that gave up took " + std::to_string(toMilliseconds(finalStop->ended - finalStop->begun).count()) + " ms");
    }
    if (!finalStop->unready.empty())
    {
      problems.emplace_back("(a) not ready when the stop() after the stop(timeout) that gave up returned: " + joined(finalStop->unready));
    }
  };
  // -- the call that the session DELETE was waiting for returns: nothing may follow it
  if (sessionEndHeld)
  {
    if (actionStarted && !hooks->held.entered.isOpen())
    {
      problems.emplace_back("the session DELETE of the stop did not call " + std::string(nameOf(cell.held)));
    }
    hooks->held.release.open();
    if (hooks->held.entered.isOpen() && !hooks->held.returned.waitFor(kHangLimit))
    {
      abandon(cell, "the call for the session DELETE did not return after the cell had let it");
    }
  }
  if (gaveUp)
  {
    stopRemaining(true);
  }

  // -- (c): nothing starts once the client has stopped
  rig.peerState->release();
  if (actionStarted)
  {
    std::this_thread::sleep_for(kQuiesceWindow);
    if (const std::vector<std::string> late = hooks->late(); !late.empty())
    {
      problems.emplace_back("(c) called after the client had stopped: " + joined(late));
    }
  }
  if (cell.pending == Pending::kHandlerSending && rig.sending->entered.isOpen() && !rig.sending->returned.waitFor(kHangLimit))
  {
    abandon(cell, "the handler that was sending did not return");
  }
  if (!gaveUp)
  {
    // Not judged, and after (c): a stop() of the application is a call of its own.
    stopRemaining(false);
  }

  // -- (s): the session was ended once
  result.deletes = rig.peerState->deleteCount();
  if (actionStarted)
  {
    // A stop that the executor makes in its turn sends no DELETE; one that gave up before it
    // got that far leaves the DELETE to the stop() that follows.
    const bool onceOrNever = stopsInTurn && (cell.two || (callHeld && cell.action == Action::kStopWithTimeout));
    const std::size_t expected = givesTheSessionEndUp(cell) || stopsInTurn ? 0 : 1;
    if (onceOrNever ? result.deletes > 1 : result.deletes != expected)
    {
      problems.emplace_back("(s) the session DELETE reached the peer " + std::to_string(result.deletes) + " times");
    }
  }

  // -- everything is released
  hooks->setAction({});
  const bool released = cm_support::completesWithin(kHangLimit,
                                                    [&rig]() -> void
                                                    {
                                                      std::shared_ptr<Client> last;
                                                      {
                                                        const std::scoped_lock lock(rig.owner->mutex);
                                                        last = std::move(rig.owner->client);
                                                      }
                                                      last.reset();
                                                      rig.runtime->shutdown();
                                                      rig.peer.stop();
                                                    });
  if (!released)
  {
    abandon(cell, "the client, its runtime or the peer did not shut down");
  }
  return result;
}

auto report(const Cell &cell, const CellResult &result) -> void
{
  std::cout << "CM-STOP-CELL " << cell.id() << " result=" << (result.problems.empty() ? "pass" : "fail") << " took=" << result.took.count() << "ms deletes=" << result.deletes;
  for (const std::string &problem : result.problems)
  {
    std::cout << " | " << problem;
  }
  std::cout << '\n';
}

/// One part of the table: the cells of a wiring with one stop and the action @p action, or
/// those with two stops.
auto runCells(Wiring wiring, bool two, Action action) -> void
{
  std::size_t ran = 0;
  for (const Cell &cell : allCells())
  {
    if (cell.wiring != wiring || cell.two != two || cell.action != action || notApplicable(cell).has_value())
    {
      continue;
    }
    const CellResult result = runCell(cell);
    report(cell, result);
    ++ran;
    for (const std::string &problem : result.problems)
    {
      FAIL_CHECK(cell.id() << ": " << problem);
    }
  }
  CHECK(ran > 0);
}

}  // namespace

TEST_CASE("http client stop table: every cell has an id of its own", "[concurrency][cm][stop-table]")
{
  const std::vector<Cell> cells = allCells();
  std::set<std::string> ids;
  std::map<std::string, std::size_t> applicable;
  for (const Cell &cell : cells)
  {
    ids.insert(cell.id());
    applicable[std::string(nameOf(cell.wiring))] += notApplicable(cell).has_value() ? 0U : 1U;
  }
  CHECK(ids.size() == cells.size());
  for (const auto &[wiring, count] : applicable)
  {
    std::cout << "CM-STOP-TABLE " << wiring << ": " << count << " cells\n";
  }
}

TEST_CASE("http client stop table: built-in exchanges, stop", "[.][stop-table-builtin-stop][CM-P-110]")
{
  runCells(Wiring::kBuiltin, false, Action::kStop);
}

TEST_CASE("http client stop table: built-in exchanges, stop with a timeout", "[.][stop-table-builtin-timeout][CM-P-111]")
{
  runCells(Wiring::kBuiltin, false, Action::kStopWithTimeout);
}

TEST_CASE("http client stop table: built-in exchanges, drop", "[.][stop-table-builtin-drop][CM-P-112]")
{
  runCells(Wiring::kBuiltin, false, Action::kDrop);
}

TEST_CASE("http client stop table: built-in exchanges, two stops at once", "[.][stop-table-builtin-two][CM-P-113]")
{
  runCells(Wiring::kBuiltin, true, Action::kStop);
}

TEST_CASE("http client stop table: RequestExecutor, stop", "[.][stop-table-executor-stop][CM-P-114]")
{
  runCells(Wiring::kExecutor, false, Action::kStop);
}

TEST_CASE("http client stop table: RequestExecutor, stop with a timeout", "[.][stop-table-executor-timeout][CM-P-115]")
{
  runCells(Wiring::kExecutor, false, Action::kStopWithTimeout);
}

TEST_CASE("http client stop table: RequestExecutor, drop", "[.][stop-table-executor-drop][CM-P-116]")
{
  runCells(Wiring::kExecutor, false, Action::kDrop);
}

TEST_CASE("http client stop table: RequestExecutor, two stops at once", "[.][stop-table-executor-two][CM-P-117]")
{
  runCells(Wiring::kExecutor, true, Action::kStop);
}

TEST_CASE("http client stop table: RequestExecutor whose calls take turns, stop", "[.][stop-table-turns-stop][CM-P-118]")
{
  runCells(Wiring::kExecutorTurns, false, Action::kStop);
}

TEST_CASE("http client stop table: RequestExecutor whose calls take turns, stop with a timeout", "[.][stop-table-turns-timeout][CM-P-119]")
{
  runCells(Wiring::kExecutorTurns, false, Action::kStopWithTimeout);
}

TEST_CASE("http client stop table: RequestExecutor whose calls take turns, drop", "[.][stop-table-turns-drop][CM-P-120]")
{
  runCells(Wiring::kExecutorTurns, false, Action::kDrop);
}

TEST_CASE("http client stop table: RequestExecutor whose calls take turns, two stops at once", "[.][stop-table-turns-two][CM-P-121]")
{
  runCells(Wiring::kExecutorTurns, true, Action::kStop);
}

TEST_CASE("http client stop table: one cell", "[.][cm-stop-cell]")
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe) - read once, before any thread of the cell exists
  const char *wanted = std::getenv("MCP_CM_STOP_CELL");
  REQUIRE(wanted != nullptr);
  bool found = false;
  for (const Cell &cell : allCells())
  {
    if (cell.id() != wanted)
    {
      continue;
    }
    found = true;
    const std::optional<std::string> reason = notApplicable(cell);
    if (reason.has_value())
    {
      std::cout << "CM-STOP-CELL " << cell.id() << " result=na | " << *reason << '\n';
      continue;
    }
    const CellResult result = runCell(cell);
    report(cell, result);
    for (const std::string &problem : result.problems)
    {
      FAIL_CHECK(cell.id() << ": " << problem);
    }
  }
  REQUIRE(found);
}

TEST_CASE("http client stop table: list of the cells", "[.][cm-stop-list]")
{
  for (const Cell &cell : allCells())
  {
    if (!notApplicable(cell).has_value())
    {
      std::cout << "CM-STOP-LIST " << cell.id() << '\n';
    }
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

#pragma once

// Teardown matrix framework (.mydocs/plans/plan-concurrency-model.md, section 9.2).
//
// A cell is (object, pending state, stop origin, action). An object file
// (matrix_router.cpp, matrix_client.cpp, matrix_server.cpp) registers each object
// it owns with registerObject() and runs its cells with a CellProbe, which records
// the three effects of plan section 9.2. README.md describes the contract.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>

#include "cm_support.hpp"

namespace cm_matrix
{

// ------------------------------------------------------------------ axes

inline constexpr std::string_view kObjectClientStdio = "client-stdio";
inline constexpr std::string_view kObjectClientHttpStateless = "client-http-stateless";
inline constexpr std::string_view kObjectClientHttpLegacy = "client-http-legacy";
inline constexpr std::string_view kObjectServerStdio = "server-stdio";
inline constexpr std::string_view kObjectRunnerStateful = "runner-stateful";
inline constexpr std::string_view kObjectRunnerStateless = "runner-stateless";
inline constexpr std::string_view kObjectRouter = "router";

inline constexpr std::string_view kStateIdle = "idle";
inline constexpr std::string_view kStateRequestInFlight = "request-in-flight";
inline constexpr std::string_view kStateRequestInFlightWithTimeout = "request-in-flight-with-timeout";
inline constexpr std::string_view kStateSubscriptionOpen = "subscription-open";
inline constexpr std::string_view kStateLiveSseOpen = "live-sse-open";
inline constexpr std::string_view kStateGetListenBackoff = "get-listen-backoff";
inline constexpr std::string_view kStateDiscoverProbePending = "discover-probe-pending";
inline constexpr std::string_view kStateDeferredTokenVerificationPending = "deferred-token-verification-pending";
inline constexpr std::string_view kStateTaskRunning = "task-running";
inline constexpr std::string_view kStateTaskAwaitingInput = "task-awaiting-input";
inline constexpr std::string_view kStateLegacyHandlerFuturePending = "legacy-handler-future-pending";

inline constexpr std::string_view kOriginExternalThread = "external-thread";
inline constexpr std::string_view kOriginRequestHandler = "request-handler";
inline constexpr std::string_view kOriginNotificationHandler = "notification-handler";
inline constexpr std::string_view kOriginProgressCallback = "progress-callback";
inline constexpr std::string_view kOriginResponseCallback = "response-callback";
inline constexpr std::string_view kOriginSubscriptionCallback = "subscription-callback";
inline constexpr std::string_view kOriginTokenProviderOrVerifier = "token-provider-or-verifier";
inline constexpr std::string_view kOriginTaskWorkFunction = "task-work-function";
inline constexpr std::string_view kOriginTwoOriginsAtOnce = "two-origins-at-once";

inline constexpr std::string_view kActionStop = "stop";
inline constexpr std::string_view kActionDrop = "drop";

inline constexpr std::array<std::string_view, 7> kObjects = {
  kObjectClientStdio,
  kObjectClientHttpStateless,
  kObjectClientHttpLegacy,
  kObjectServerStdio,
  kObjectRunnerStateful,
  kObjectRunnerStateless,
  kObjectRouter,
};

inline constexpr std::array<std::string_view, 11> kStates = {
  kStateIdle,
  kStateRequestInFlight,
  kStateRequestInFlightWithTimeout,
  kStateSubscriptionOpen,
  kStateLiveSseOpen,
  kStateGetListenBackoff,
  kStateDiscoverProbePending,
  kStateDeferredTokenVerificationPending,
  kStateTaskRunning,
  kStateTaskAwaitingInput,
  kStateLegacyHandlerFuturePending,
};

inline constexpr std::array<std::string_view, 9> kOrigins = {
  kOriginExternalThread,
  kOriginRequestHandler,
  kOriginNotificationHandler,
  kOriginProgressCallback,
  kOriginResponseCallback,
  kOriginSubscriptionCallback,
  kOriginTokenProviderOrVerifier,
  kOriginTaskWorkFunction,
  kOriginTwoOriginsAtOnce,
};

inline constexpr std::array<std::string_view, 2> kActions = {
  kActionStop,
  kActionDrop,
};

// ------------------------------------------------------------------ bounds

/// Effect (b): a stop or drop must return within this bound when no user callback is running.
inline constexpr std::chrono::milliseconds kStopBound {2000};
/// A stop, drop or dispatch still running after this long is a hang: the cell abandons the process.
inline constexpr std::chrono::milliseconds kHangLimit {10000};
/// The timeout armed by the state request-in-flight-with-timeout. The stop comes well before it,
/// also when a loaded machine takes its time to set up the stop origin after the request.
inline constexpr std::chrono::milliseconds kArmedTimeout {1000};
/// Effect (c): the time the object is given to quiesce after the stop returned (a time window, see README.md).
inline constexpr std::chrono::milliseconds kQuiesceWindow {200};
/// Effect (a) for a future the stopping frame itself owns: bounded wait after that frame returned.
inline constexpr std::chrono::milliseconds kEventualReadyBound {2000};

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline auto elapsedSince(Clock::time_point started) -> std::chrono::milliseconds
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
}

// ------------------------------------------------------------------ cells

struct Cell
{
  std::string object;
  std::string state;
  std::string origin;
  std::string action;

  /// Stable id `object/state/origin/action`; the cell tables and run_cells.py use it.
  [[nodiscard]] auto id() const -> std::string { return object + '/' + state + '/' + origin + '/' + action; }

  /// True for "drop": the last handle is released instead of calling stop().
  [[nodiscard]] auto drops() const -> bool { return action == kActionDrop; }
};

template<std::size_t Size>
[[nodiscard]] inline auto isAxisValue(const std::array<std::string_view, Size> &axis, std::string_view value) -> bool
{
  return std::find(axis.begin(), axis.end(), value) != axis.end();
}

/// Parses `object/state/origin/action`; std::nullopt when the id is malformed or names an unknown axis value.
[[nodiscard]] inline auto parseCellId(std::string_view id) -> std::optional<Cell>
{
  std::vector<std::string> parts;
  std::size_t begin = 0;
  while (true)
  {
    const std::size_t slash = id.find('/', begin);
    parts.emplace_back(id.substr(begin, slash == std::string_view::npos ? std::string_view::npos : slash - begin));
    if (slash == std::string_view::npos)
    {
      break;
    }
    begin = slash + 1;
  }

  if (parts.size() != 4 || !isAxisValue(kObjects, parts[0]) || !isAxisValue(kStates, parts[1]) || !isAxisValue(kOrigins, parts[2]) || !isAxisValue(kActions, parts[3]))
  {
    return std::nullopt;
  }

  return Cell {parts[0], parts[1], parts[2], parts[3]};
}

/// The cells of one object, in table order: state, then origin, then action.
[[nodiscard]] inline auto cellsOf(std::string_view object) -> std::vector<Cell>
{
  std::vector<Cell> cells;
  cells.reserve(kStates.size() * kOrigins.size() * kActions.size());
  for (const std::string_view state : kStates)
  {
    for (const std::string_view origin : kOrigins)
    {
      for (const std::string_view action : kActions)
      {
        cells.push_back(Cell {std::string(object), std::string(state), std::string(origin), std::string(action)});
      }
    }
  }
  return cells;
}

/// The product of the axes: every cell of plan section 9.2.
[[nodiscard]] inline auto allCells() -> std::vector<Cell>
{
  std::vector<Cell> cells;
  for (const std::string_view object : kObjects)
  {
    std::vector<Cell> objectCells = cellsOf(object);
    cells.insert(cells.end(), std::make_move_iterator(objectCells.begin()), std::make_move_iterator(objectCells.end()));
  }
  return cells;
}

// ------------------------------------------------------------------ cell tables

enum class CellStatus
{
  kPass,
  kPrefix,
  kNotApplicable,
  kUnimplemented,
};

[[nodiscard]] inline auto parseStatus(std::string_view text) -> std::optional<CellStatus>
{
  if (text == "pass")
  {
    return CellStatus::kPass;
  }
  if (text == "prefix")
  {
    return CellStatus::kPrefix;
  }
  if (text == "na")
  {
    return CellStatus::kNotApplicable;
  }
  if (text == "unimplemented")
  {
    return CellStatus::kUnimplemented;
  }
  return std::nullopt;
}

struct TableEntry
{
  std::string id;
  CellStatus status = CellStatus::kUnimplemented;
  std::string reason;
  std::string observed;
  /// Set on a prefix cell whose defect only this sanitizer ("address" or "thread") shows deterministically;
  /// other builds do not judge the cell (run_cells.py --check ignores a pass there).
  std::string sanitizer;
  /// Set on a prefix cell whose result varies from run to run today; the text names what makes it vary.
  /// run_cells.py --check accepts either result for it, and --write-observed leaves its hand-written text alone.
  std::string intermittent;
};

struct CellTable
{
  std::string file;
  std::vector<std::string> objects;
  std::vector<TableEntry> entries;
};

/// The three table files; each owns the cells of the objects it lists.
inline constexpr std::array<std::string_view, 3> kTableFiles = {
  "cells_router.json",
  "cells_client.json",
  "cells_server.json",
};

[[nodiscard]] inline auto tableDirectory() -> std::string
{
  return MCP_TEST_CM_MATRIX_DIR;
}

[[nodiscard]] inline auto optionalString(const jsoncons::json &object, std::string_view key, const std::string &where) -> std::string
{
  if (!object.contains(key))
  {
    return {};
  }
  const jsoncons::json &value = object.at(key);
  if (!value.is_string())
  {
    throw std::runtime_error(where + ": \"" + std::string(key) + "\" must be a string");
  }
  return value.as<std::string>();
}

/// Loads one table; throws std::runtime_error when the file is missing or malformed.
[[nodiscard]] inline auto loadTable(std::string_view file) -> CellTable
{
  const std::string path = tableDirectory() + "/" + std::string(file);
  std::ifstream input(path);
  if (!input)
  {
    throw std::runtime_error(path + ": cannot open");
  }

  jsoncons::json document;
  try
  {
    document = jsoncons::json::parse(input);
  }
  catch (const std::exception &error)
  {
    throw std::runtime_error(path + ": " + error.what());
  }

  if (!document.is_object() || !document.contains("objects") || !document.at("objects").is_array() || !document.contains("cells") || !document.at("cells").is_array())
  {
    throw std::runtime_error(path + ": expected {\"objects\": [...], \"cells\": [...]}");
  }

  CellTable table;
  table.file = std::string(file);
  for (const auto &object : document.at("objects").array_range())
  {
    if (!object.is_string())
    {
      throw std::runtime_error(path + ": \"objects\" must hold strings");
    }
    table.objects.push_back(object.as<std::string>());
  }

  std::size_t index = 0;
  for (const auto &cell : document.at("cells").array_range())
  {
    const std::string where = path + ": cells[" + std::to_string(index++) + "]";
    if (!cell.is_object() || !cell.contains("id") || !cell.at("id").is_string() || !cell.contains("status") || !cell.at("status").is_string())
    {
      throw std::runtime_error(where + ": needs string \"id\" and \"status\"");
    }

    TableEntry entry;
    entry.id = cell.at("id").as<std::string>();
    const std::optional<CellStatus> status = parseStatus(cell.at("status").as<std::string>());
    if (!status.has_value())
    {
      throw std::runtime_error(where + ": unknown status \"" + cell.at("status").as<std::string>() + "\" (pass, prefix, na, unimplemented)");
    }
    entry.status = *status;
    entry.reason = optionalString(cell, "reason", where);
    entry.observed = optionalString(cell, "observed", where);
    entry.sanitizer = optionalString(cell, "sanitizer", where);
    entry.intermittent = optionalString(cell, "intermittent", where);
    table.entries.push_back(std::move(entry));
  }

  return table;
}

[[nodiscard]] inline auto loadAllTables() -> std::vector<CellTable>
{
  std::vector<CellTable> tables;
  tables.reserve(kTableFiles.size());
  for (const std::string_view file : kTableFiles)
  {
    tables.push_back(loadTable(file));
  }
  return tables;
}

// ------------------------------------------------------------------ outcome

struct FutureReadiness
{
  std::string label;
  /// The stop origin whose return was checked; empty for a future checked after the stopping frame returned.
  std::string checkedAt;
  bool ready = false;
};

struct StopReturn
{
  std::string origin;
  std::chrono::milliseconds duration {0};
};

/// What one run of a cell observed. CellProbe fills it; effectFailures() judges it.
struct CellOutcome
{
  std::string cellId;
  bool implemented = true;
  std::string unimplementedReason;
  /// The pending state or the origin was not reached as the cell describes; the cell fails.
  std::vector<std::string> setupProblems;

  /// Set for a pure-drop cell (CellProbe::markPureDrop): under safe ownership a drop does not
  /// settle the client (it may keep processing), so effectFailures() skips effect (a) and
  /// effect (c) here; a pure drop is judged on safety instead (no crash, no leak, teardown
  /// completes within bound). Effect (b) still applies.
  bool dropMayKeepProcessing = false;

  /// Effect (a): every future obtained before the stop, checked at once when each stop returned.
  std::vector<FutureReadiness> readyAtStop;
  /// Effect (a): futures owned by the stopping frame itself, checked with a bounded wait after it returned.
  std::vector<FutureReadiness> readyAfterFrame;

  /// Effect (b).
  std::size_t expectedStops = 1;
  std::chrono::milliseconds stopBound = kStopBound;
  std::vector<StopReturn> stopReturns;

  /// Effect (c): the callback counter when the first stop returned, after the quiesce window, and after everything was released.
  bool fenced = false;
  std::uint64_t counterAtStop = 0;
  std::uint64_t counterAfterQuiesce = 0;
  std::uint64_t counterAfterRelease = 0;
  std::vector<std::string> lateCallbacks;

  std::vector<std::string> notes;
};

[[nodiscard]] inline auto notImplemented(const Cell &cell, std::string reason) -> CellOutcome
{
  CellOutcome outcome;
  outcome.cellId = cell.id();
  outcome.implemented = false;
  outcome.unimplementedReason = std::move(reason);
  return outcome;
}

/// The failed effects of an outcome; empty when the cell passes.
[[nodiscard]] inline auto effectFailures(const CellOutcome &outcome) -> std::vector<std::string>
{
  std::vector<std::string> failures;
  if (!outcome.implemented)
  {
    failures.push_back("not implemented: " + outcome.unimplementedReason);
    return failures;
  }

  for (const std::string &problem : outcome.setupProblems)
  {
    failures.push_back("setup: " + problem);
  }

  for (const FutureReadiness &future : outcome.readyAtStop)
  {
    if (!future.ready && !outcome.dropMayKeepProcessing)
    {
      failures.push_back("(a) the future of the " + future.label + " was not ready when the stop on " + future.checkedAt + " returned");
    }
  }
  for (const FutureReadiness &future : outcome.readyAfterFrame)
  {
    if (!future.ready && !outcome.dropMayKeepProcessing)
    {
      failures.push_back("(a) the future of the " + future.label + " was not ready " + std::to_string(kEventualReadyBound.count()) + " ms after the stopping frame returned");
    }
  }

  if (outcome.stopReturns.size() < outcome.expectedStops)
  {
    failures.push_back("(b) " + std::to_string(outcome.stopReturns.size()) + " of " + std::to_string(outcome.expectedStops) + " stops returned");
  }
  for (const StopReturn &stop : outcome.stopReturns)
  {
    if (stop.duration > outcome.stopBound)
    {
      failures.push_back("(b) the " + std::string(outcome.cellId.find("/drop") != std::string::npos ? "drop" : "stop") + " on " + stop.origin + " took "
                         + std::to_string(stop.duration.count()) + " ms (bound " + std::to_string(outcome.stopBound.count()) + " ms)");
    }
  }

  if (!outcome.fenced && !outcome.dropMayKeepProcessing)
  {
    failures.push_back("(c) no stop returned, so the callback counter was never fenced");
  }
  else if ((outcome.counterAfterQuiesce != outcome.counterAtStop || outcome.counterAfterRelease != outcome.counterAtStop || !outcome.lateCallbacks.empty())
           && !outcome.dropMayKeepProcessing)
  {
    std::string late;
    for (const std::string &name : outcome.lateCallbacks)
    {
      late += (late.empty() ? "" : ", ") + name;
    }
    failures.push_back("(c) the callback counter moved after the stop returned: " + std::to_string(outcome.counterAtStop) + " -> " + std::to_string(outcome.counterAfterQuiesce)
                       + " (quiesced) -> " + std::to_string(outcome.counterAfterRelease) + " (released); late callbacks: " + late);
  }

  return failures;
}

/// One-line account of the three effects.
[[nodiscard]] inline auto describeEffects(const CellOutcome &outcome) -> std::string
{
  if (!outcome.implemented)
  {
    return "not implemented: " + outcome.unimplementedReason;
  }

  const auto countReady = [](const std::vector<FutureReadiness> &futures) -> std::size_t
  { return static_cast<std::size_t>(std::count_if(futures.begin(), futures.end(), [](const FutureReadiness &future) -> bool { return future.ready; })); };

  std::ostringstream text;
  text << "(a) " << countReady(outcome.readyAtStop) << "/" << outcome.readyAtStop.size() << " ready at stop, " << countReady(outcome.readyAfterFrame) << "/"
       << outcome.readyAfterFrame.size() << " after the frame; (b)";
  if (outcome.stopReturns.empty())
  {
    text << " no stop returned";
  }
  for (const StopReturn &stop : outcome.stopReturns)
  {
    text << " " << stop.origin << " " << stop.duration.count() << " ms";
  }
  text << "; (c) counter " << outcome.counterAtStop << " -> " << outcome.counterAfterQuiesce << " -> " << outcome.counterAfterRelease;
  for (const std::string &note : outcome.notes)
  {
    text << "; note: " << note;
  }
  return text.str();
}

/// Prints `CM-MATRIX-CELL <id> result=pass|fail <effects>` and one `CM-MATRIX-EFFECT` line per failure; returns the failures.
inline auto reportCell(const Cell &cell, const CellOutcome &outcome) -> std::vector<std::string>
{
  std::vector<std::string> failures = effectFailures(outcome);
  std::cout << "CM-MATRIX-CELL " << cell.id() << " result=" << (failures.empty() ? "pass" : "fail") << " " << describeEffects(outcome) << '\n';
  for (const std::string &failure : failures)
  {
    std::cout << "CM-MATRIX-EFFECT " << cell.id() << " " << failure << '\n';
  }
  std::cout.flush();
  return failures;
}

/// A stop, drop or dispatch of the cell did not return within kHangLimit. Records the hang and ends the
/// process without unwinding (cm_support::failAndAbandon): the stuck thread still uses the cell's objects.
[[noreturn]] inline auto abandonHang(const Cell &cell, std::string_view what) noexcept -> void
{
  try
  {
    std::cout << "CM-MATRIX-CELL " << cell.id() << " result=timeout " << what << '\n';
    std::cout.flush();
    cm_support::failAndAbandon("hang in teardown matrix cell " + cell.id() + ": " + std::string(what));
  }
  catch (...)
  {
    cm_support::failAndAbandon("hang in a teardown matrix cell");
  }
}

// ------------------------------------------------------------------ probe

/// Counts every user callback. fence() marks the moment the first stop returned; hits after it are late.
class CallbackCounter
{
public:
  auto hit(std::string_view name) -> void
  {
    const std::scoped_lock lock(mutex_);
    ++count_;
    if (fenced_)
    {
      late_.emplace_back(name);
    }
  }

  auto fence() -> void
  {
    const std::scoped_lock lock(mutex_);
    if (!fenced_)
    {
      fenced_ = true;
      atFence_ = count_;
    }
  }

  [[nodiscard]] auto count() const -> std::uint64_t
  {
    const std::scoped_lock lock(mutex_);
    return count_;
  }

  [[nodiscard]] auto fenced() const -> bool
  {
    const std::scoped_lock lock(mutex_);
    return fenced_;
  }

  [[nodiscard]] auto atFence() const -> std::uint64_t
  {
    const std::scoped_lock lock(mutex_);
    return atFence_;
  }

  [[nodiscard]] auto late() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return late_;
  }

private:
  mutable std::mutex mutex_;
  std::uint64_t count_ = 0;
  bool fenced_ = false;
  std::uint64_t atFence_ = 0;
  std::vector<std::string> late_;
};

/// When the effects (a) and the fence of (c) are judged if a cell has more than one stop origin.
enum class StopJudgement
{
  /// At every return: each stop() promises the effects when it returns, even while another stop() runs.
  kEachReturn,
  /// At the last return only: each origin releases one of several handles, and only the last release
  /// destroys the object (two-origins-at-once with "drop"); an earlier release leaves a live object.
  kLastReturn,
};

/// Records the three effects of one cell. A cheap handle: copies share one state, so user callbacks
/// may capture a copy and outlive the cell's stack frame (detached SDK threads may call them late).
class CellProbe
{
public:
  explicit CellProbe(const Cell &cell, std::size_t expectedStops = 1, StopJudgement judgement = StopJudgement::kEachReturn)
    : state_(std::make_shared<State>())
  {
    state_->outcome.cellId = cell.id();
    state_->outcome.expectedStops = expectedStops;
    state_->judgement = judgement;
  }

  /// The counter every user callback of the cell increments on entry. Capture the shared_ptr, never a reference.
  [[nodiscard]] auto counter() const -> std::shared_ptr<CallbackCounter> { return state_->counter; }

  /// Effect (a): a future obtained before the stop; it must be ready the moment each stop returns.
  template<typename Value>
  auto expectReadyAtStop(std::string label, std::shared_future<Value> future) const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->atStop.push_back(Watched {std::move(label), [future]() -> bool { return future.wait_for(std::chrono::seconds {0}) == std::future_status::ready; }});
  }

  /// Effect (a): a future owned by the stopping frame itself (it cannot be completed before that frame
  /// returns); finish() waits for it up to kEventualReadyBound.
  template<typename Value>
  auto expectReadyAfterFrame(std::string label, std::shared_future<Value> future) const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->afterFrame.push_back(Watched {std::move(label), [future]() -> bool { return future.wait_for(kEventualReadyBound) == std::future_status::ready; }});
  }

  /// Call on the stopping thread right after stop() returned or a handle was released. Records the
  /// duration; when this return is judged (see StopJudgement) it fences the callback counter (first
  /// fence only) and checks the pre-stop futures at once.
  auto stopReturned(std::string_view origin, Clock::time_point started) const -> void
  {
    const std::chrono::milliseconds duration = elapsedSince(started);
    std::size_t returned = 0;
    {
      const std::scoped_lock lock(state_->mutex);
      returned = ++state_->returned;
    }

    std::vector<FutureReadiness> readiness;
    if (state_->judgement == StopJudgement::kEachReturn || returned == state_->outcome.expectedStops)
    {
      state_->counter->fence();
      std::vector<Watched> watched;
      {
        const std::scoped_lock lock(state_->mutex);
        watched = state_->atStop;
      }
      readiness.reserve(watched.size());
      for (const Watched &future : watched)
      {
        readiness.push_back(FutureReadiness {future.label, std::string(origin), future.check()});
      }
    }

    {
      const std::scoped_lock lock(state_->mutex);
      state_->outcome.stopReturns.push_back(StopReturn {std::string(origin), duration});
      state_->outcome.readyAtStop.insert(state_->outcome.readyAtStop.end(), readiness.begin(), readiness.end());
    }
    state_->stopsChanged.notify_all();
  }

  /// Waits until every expected stop called stopReturned(); false after `limit` (the caller then calls abandonHang()).
  [[nodiscard]] auto waitForStops(std::chrono::milliseconds limit) const -> bool
  {
    std::unique_lock lock(state_->mutex);
    return state_->stopsChanged.wait_for(lock, limit, [this]() -> bool { return state_->outcome.stopReturns.size() >= state_->outcome.expectedStops; });
  }

  /// Effect (c): gives the object time to quiesce (at least kQuiesceWindow, and until `until`), then records the counter.
  /// This is a time window, not a quiescence point: see README.md.
  auto quiesceUntil(Clock::time_point until) const -> void
  {
    const Clock::time_point earliest = Clock::now() + kQuiesceWindow;
    std::this_thread::sleep_until(std::max(until, earliest));
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.counterAfterQuiesce = state_->counter->count();
  }

  /// Effect (c): call after every handle, latch and peer of the cell was released.
  auto released() const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.counterAfterRelease = state_->counter->count();
  }

  /// The pending state or the origin was not reached as the cell describes; the cell fails with this text.
  auto setupProblem(std::string problem) const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.setupProblems.push_back(std::move(problem));
  }

  auto note(std::string text) const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.notes.push_back(std::move(text));
  }

  /// Widens the bound of effect (b) for an object whose stop legitimately needs longer; the reason is printed with the cell.
  auto widenStopBound(std::chrono::milliseconds bound, std::string reason) const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.stopBound = bound;
    state_->outcome.notes.push_back("stop bound " + std::to_string(bound.count()) + " ms: " + std::move(reason));
  }

  /// Marks this cell as a pure drop under safe ownership: the drop does not settle the
  /// client (it may keep processing: callbacks continue, in-flight calls stay pending until
  /// settle/stop/peer), so effect (a) and effect (c) are not judged. The cell is judged on
  /// safety instead (no crash, no leak, teardown completes within bound). Effect (b) still
  /// applies. The client runner sets this for every cells.drops() cell.
  auto markPureDrop() const -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->outcome.dropMayKeepProcessing = true;
  }

  /// Checks the frame-owned futures (bounded wait) and returns the outcome. Call once, at the end of run().
  [[nodiscard]] auto finish() const -> CellOutcome
  {
    std::vector<Watched> afterFrame;
    {
      const std::scoped_lock lock(state_->mutex);
      afterFrame = state_->afterFrame;
    }

    std::vector<FutureReadiness> readiness;
    readiness.reserve(afterFrame.size());
    for (const Watched &future : afterFrame)
    {
      readiness.push_back(FutureReadiness {future.label, std::string(), future.check()});
    }

    const std::scoped_lock lock(state_->mutex);
    CellOutcome outcome = state_->outcome;
    outcome.readyAfterFrame = std::move(readiness);
    outcome.fenced = state_->counter->fenced();
    outcome.counterAtStop = state_->counter->atFence();
    outcome.lateCallbacks = state_->counter->late();
    return outcome;
  }

private:
  struct Watched
  {
    std::string label;
    std::function<bool()> check;
  };

  struct State
  {
    std::mutex mutex;
    std::condition_variable stopsChanged;
    std::shared_ptr<CallbackCounter> counter = std::make_shared<CallbackCounter>();
    std::vector<Watched> atStop;
    std::vector<Watched> afterFrame;
    StopJudgement judgement = StopJudgement::kEachReturn;
    std::size_t returned = 0;
    CellOutcome outcome;
  };

  std::shared_ptr<State> state_;
};

/// Releases N parties at once (two-origins-at-once). Bounded: false when not every party arrived within `limit`.
class Rendezvous
{
public:
  explicit Rendezvous(std::size_t parties)
    : parties_(parties)
  {
  }

  [[nodiscard]] auto arriveAndWait(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    ++arrived_;
    changed_.notify_all();
    return changed_.wait_for(lock, limit, [this]() -> bool { return arrived_ >= parties_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t parties_;
  std::size_t arrived_ = 0;
};

// ------------------------------------------------------------------ object registry

/// Returns the reason when the cell cannot exist for the object (status "na"); std::nullopt otherwise.
using Applicability = std::function<std::optional<std::string>(const Cell &)>;
/// Runs one cell on real threads and returns what it observed (notImplemented() for a cell not written yet).
using CellRunner = std::function<CellOutcome(const Cell &)>;

struct ObjectEntry
{
  std::string name;
  Applicability applicability;
  CellRunner run;
};

[[nodiscard]] inline auto objectRegistry() -> std::vector<ObjectEntry> &
{
  static std::vector<ObjectEntry> entries;
  return entries;
}

/// Registers an object at static-initialisation time:
/// `[[maybe_unused]] const bool kRegistered = cm_matrix::registerObject("router", &applicability, &run);`
inline auto registerObject(std::string name, Applicability applicability, CellRunner run) -> bool
{
  objectRegistry().push_back(ObjectEntry {std::move(name), std::move(applicability), std::move(run)});
  return true;
}

[[nodiscard]] inline auto findObject(std::string_view name) -> std::optional<ObjectEntry>
{
  for (const ObjectEntry &entry : objectRegistry())
  {
    if (entry.name == name)
    {
      return entry;
    }
  }
  return std::nullopt;
}

/// Runs one cell through its object's runner. Exceptions escaping the runner become a setup problem.
[[nodiscard]] inline auto runCell(const Cell &cell) -> CellOutcome
{
  const std::optional<ObjectEntry> object = findObject(cell.object);
  if (!object.has_value())
  {
    return notImplemented(cell, "no object file registered \"" + cell.object + "\"");
  }

  try
  {
    return object->run(cell);
  }
  catch (const std::exception &error)
  {
    CellOutcome outcome;
    outcome.cellId = cell.id();
    outcome.setupProblems.push_back(std::string("the cell runner threw: ") + error.what());
    return outcome;
  }
}

}  // namespace cm_matrix

#pragma once

// Private to the mcp_sdk target: definitions shared by the sources that
// implement mcp::server::Server (src/server/server*.cpp).

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/server/server.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"
#include "server/server_core.hpp"

namespace mcp::server
{

struct Server::Core::TaskWorkerState
{
  struct Entry
  {
    std::string taskId;
    jsonrpc::RequestContext context;
    std::thread thread;
    bool finished = false;
  };

  std::mutex mutex;
  std::condition_variable joinCv;
  bool stopping = false;
  bool destroyed = false;
  std::atomic<bool> serverDestroyed {false};
  ErrorReporter errorReporter;
  std::vector<std::shared_ptr<Entry>> entries;
  std::set<std::thread::id> joiningThreadIds;
  static constexpr std::size_t kMaxRetiredToolDefinitions = 16;
  std::unordered_map<std::string, std::shared_ptr<const ToolDefinition>> toolDefinitions;
  std::deque<std::shared_ptr<const ToolDefinition>> retiredToolDefinitions;

  static auto launchModernToolTask(Core &core,
                                   const jsonrpc::RequestContext &context,
                                   const jsonrpc::RequestId &requestId,
                                   const std::string &toolName,
                                   std::shared_ptr<const ToolDefinition> definitionShared,
                                   jsonrpc::JsonValue arguments,
                                   ToolTaskLaunch launch) -> jsonrpc::Response;

  auto reportError(const sdk::ErrorEvent &event) noexcept -> void
  {
    if (serverDestroyed.load(std::memory_order_acquire))
    {
      return;
    }
    ErrorReporter reporterCopy;
    {
      const std::scoped_lock lock(mutex);
      if (destroyed)
      {
        return;
      }
      reporterCopy = errorReporter;
    }
    sdk::reportError(reporterCopy, event.component(), event.message());
  }

  auto reportCurrentException(std::string_view component) noexcept -> void
  {
    if (serverDestroyed.load(std::memory_order_acquire))
    {
      return;
    }
    ErrorReporter reporterCopy;
    {
      const std::scoped_lock lock(mutex);
      if (destroyed)
      {
        return;
      }
      reporterCopy = errorReporter;
    }
    sdk::reportCurrentException(reporterCopy, component);
  }

  auto markDestroyed() noexcept -> void
  {
    ErrorReporter droppedReporter;
    {
      const std::scoped_lock lock(mutex);
      destroyed = true;
      serverDestroyed.store(true, std::memory_order_release);
      droppedReporter = std::move(errorReporter);
    }
  }

  [[nodiscard]] auto isWorkerThreadLocked(std::thread::id threadId) const -> bool
  {
    if (joiningThreadIds.count(threadId) != 0)
    {
      return true;
    }
    return std::any_of(
      entries.begin(), entries.end(), [threadId](const std::shared_ptr<Entry> &entry) -> bool { return entry && entry->thread.joinable() && entry->thread.get_id() == threadId; });
  }

  auto reapFinishedLocked(std::vector<std::thread> &threadsToJoin) -> void
  {
    const std::thread::id currentId = std::this_thread::get_id();
    const auto isReapable = [currentId](const std::shared_ptr<Entry> &entry) -> bool
    { return entry && entry->finished && entry->thread.joinable() && entry->thread.get_id() != currentId; };

    // Capacity first: once a joinable thread has moved in, nothing here may
    // throw (a vector of joinable threads that unwinds calls std::terminate).
    threadsToJoin.reserve(threadsToJoin.size() + static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(), isReapable)));
    for (auto it = entries.begin(); it != entries.end();)
    {
      if (isReapable(*it))
      {
        threadsToJoin.push_back(std::move((*it)->thread));
        it = entries.erase(it);
        continue;
      }
      ++it;
    }
  }

  auto collectCancelTargetsLocked(std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) const -> void
  {
    for (const std::shared_ptr<Entry> &entry : entries)
    {
      if (entry)
      {
        targets.emplace_back(entry->context, entry->taskId);
      }
    }
  }

  auto extractStopBatchLocked(std::vector<std::shared_ptr<Entry>> &workersToStop,
                              std::vector<std::pair<jsonrpc::RequestContext, std::string>> &cancelTargets,
                              std::vector<std::thread::id> &joinedIds) -> void
  {
    workersToStop.swap(entries);
    for (const std::shared_ptr<Entry> &entry : workersToStop)
    {
      if (!entry)
      {
        continue;
      }
      if (entry->thread.joinable())
      {
        const std::thread::id workerId = entry->thread.get_id();
        joiningThreadIds.insert(workerId);
        joinedIds.push_back(workerId);
      }
      cancelTargets.emplace_back(entry->context, entry->taskId);
    }
  }

  auto clearJoinedIdsLocked(const std::vector<std::thread::id> &joinedIds) -> void
  {
    for (const std::thread::id &workerId : joinedIds)
    {
      joiningThreadIds.erase(workerId);
    }
    joinCv.notify_all();
  }

  /// Why a task's worker never ran.
  enum class UnstartedTask : std::uint8_t
  {
    kServerStopping,  ///< the server is stopping: the task is cancelled
    kWorkerNotStarted,  ///< starting the worker failed: the task failed
  };

  static constexpr std::string_view kServerStoppingMessage = "Task cancelled because server is stopping.";
  /// Status message and error of a task whose worker could not be started.
  static constexpr std::string_view kWorkerNotStartedMessage = "The task's worker could not be started.";

  /// Ends a task whose worker never ran and releases its cancellation entry:
  /// cancelled while the server stops; failed, with an internal error, when
  /// its worker could not be started (it never ran because of a server-side
  /// failure).
  static auto endUnstartedTask(util::TaskReceiver &taskReceiver,
                               const std::shared_ptr<util::TaskStore> &taskStore,
                               const jsonrpc::RequestContext &context,
                               std::string_view taskId,
                               UnstartedTask reason) noexcept -> void
  {
    try
    {
      if (reason == UnstartedTask::kWorkerNotStarted)
      {
        const std::string message(kWorkerNotStartedMessage);
        const jsonrpc::Response failure = jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, message), jsonrpc::RequestId {"task-" + std::string(taskId)});
        static_cast<void>(taskReceiver.completeTaskWithResponse(context, taskId, failure, util::TaskStatus::kCompleted, message));
      }
      else
      {
        static_cast<void>(taskReceiver.cancelTask(context, taskId, std::string(kServerStoppingMessage)));
      }
    }
    catch (...)
    {
      // Under sustained OOM, building ErrorResponse allocates JsonValue::object();
      // transition the task directly in the store using an SSO-only error message.
      if (taskStore)
      {
        try
        {
          const util::TaskStatus fallbackStatus = reason == UnstartedTask::kWorkerNotStarted ? util::TaskStatus::kFailed : util::TaskStatus::kCancelled;
          JsonRpcError fallbackError;
          fallbackError.code = static_cast<std::int32_t>(JsonRpcErrorCode::kInternalError);
          fallbackError.message = "Internal error";
          static_cast<void>(taskStore->setTaskError(taskId, fallbackStatus, std::nullopt, std::move(fallbackError), context.authContext));
        }
        catch (...)
        {
          // Custom TaskStore threw or task already terminal.
        }
      }
    }
    try
    {
      taskReceiver.releaseCancellation(taskId);
    }
    catch (...)
    {
      // Contained in noexcept cleanup.
    }
  }

  /// Starts @p work on a new worker thread. Returns false, without running
  /// it, while the server stops. Throws when the worker cannot be started
  /// (std::bad_alloc, std::system_error); the state is then as before.
  template<typename Work>
  static auto spawn(const std::shared_ptr<TaskWorkerState> &state, std::string_view taskId, const jsonrpc::RequestContext &context, Work work) -> bool
  {
    if (!state)
    {
      return false;
    }

    // Join the finished workers before anything below that can throw, so
    // no joinable thread is held across it.
    std::vector<std::thread> finishedThreads;
    {
      const std::scoped_lock lock(state->mutex);
      state->reapFinishedLocked(finishedThreads);
    }
    for (std::thread &finishedThread : finishedThreads)
    {
      finishedThread.join();
    }

    const auto entry = std::make_shared<Entry>();
    entry->taskId = std::string(taskId);
    // Retain only the scalar routing fields read by cancelTask / status
    // observers; jsoncons::json destructors in RequestContext allocate inside
    // noexcept flatten_and_destroy() when nested objects are present.
    entry->context.protocolVersion = context.protocolVersion;
    entry->context.sessionId = context.sessionId;
    entry->context.authContext = context.authContext;
    entry->context.logLevel = context.logLevel;
    entry->context.streamId = context.streamId;
    auto boundaryReporter = [state](const sdk::ErrorEvent &event) -> void { state->reportError(event); };
    auto body = ::mcp::detail::threadBoundary(
      // NOLINTNEXTLINE(bugprone-exception-escape) - All exceptions are handled inside work and via threadBoundary.
      [state, entry, workSlot = std::optional<Work>(std::in_place, std::move(work))]() mutable noexcept -> void
      {
        try
        {
          (*workSlot)();
        }
        catch (...)
        {
          state->reportCurrentException("ServerToolTask");
        }
        // Destroy captured handler state (which may hold the last Server
        // reference) only after the worker epilogue has finished, and before
        // marking the entry finished for reaping.
        try
        {
          workSlot.reset();
        }
        catch (...)
        {
          state->reportCurrentException("ServerToolTask");
        }
        const std::scoped_lock doneLock(state->mutex);
        entry->finished = true;
      },
      std::move(boundaryReporter),
      "ServerToolTask");

    const std::scoped_lock lock(state->mutex);
    if (state->stopping)
    {
      return false;
    }

    // Listed before its thread starts, so a start that throws only has to
    // unlist it again. The worker marks itself finished under the lock,
    // so not before its thread handle is stored.
    state->entries.push_back(entry);
    try
    {
      entry->thread = std::thread(std::move(body));
    }
    catch (...)
    {
      state->entries.pop_back();
      throw;
    }
    return true;
  }
};

}  // namespace mcp::server

#pragma once

// Private to the mcp_sdk target: definitions shared by the sources that
// implement mcp::server::Server (src/server/server*.cpp).

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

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
  };

  std::mutex mutex;
  bool stopping = false;
  bool destroyed = false;
  std::atomic<bool> serverDestroyed {false};
  ErrorReporter errorReporter;
  std::vector<std::shared_ptr<Entry>> entries;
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

  /// Removes the entry of @p taskId once its work has ended, before the
  /// work's captured state is destroyed.
  auto removeEntryLocked(std::string_view taskId) -> void
  {
    for (auto it = entries.begin(); it != entries.end(); ++it)
    {
      if ((*it) && (*it)->taskId == taskId)
      {
        entries.erase(it);
        return;
      }
    }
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
};

}  // namespace mcp::server

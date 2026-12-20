#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/mrtr/types.hpp>
#include <mcp/util/task_receiver.hpp>

namespace mcp::server
{

/**
 * @brief Handle a tool's task work receives (CallToolResult::runAsTask):
 * the task id, status message, TTL and poll interval, in-task client input
 * and the cancellation signal (io.modelcontextprotocol/tasks, 2026-07-28).
 *
 * The work runs on the handler executor of the server's runtime after the
 * `CreateTaskResult` was sent. An inline context (no task: the request could not be answered with
 * a task) has an empty taskId(); its setters return false, requestInput()
 * returns std::nullopt and it is never cancelled.
 *
 * @par Thread Safety
 * Thread-safe; the referenced task store and receiver serialize access.
 */
class MCP_SDK_EXPORT ToolTaskContext
{
public:
  /// @p receiver null makes an inline context (see the class description).
  ToolTaskContext(std::string taskId,
                  jsonrpc::RequestContext requestContext,
                  std::string toolName,
                  jsonrpc::JsonValue arguments,
                  std::shared_ptr<util::TaskReceiver> receiver,
                  std::shared_ptr<const std::atomic<bool>> serverDestroyed = nullptr);

  [[nodiscard]] auto taskId() const noexcept -> const std::string &;
  /// The `tools/call` request that created the task (caller's auth context,
  /// client capabilities and `_meta`).
  [[nodiscard]] auto requestContext() const noexcept -> const jsonrpc::RequestContext &;
  [[nodiscard]] auto toolName() const noexcept -> const std::string &;
  [[nodiscard]] auto arguments() const noexcept -> const jsonrpc::JsonValue &;

  /// Replaces the task's `statusMessage`. False when there is no task, it
  /// already reached a terminal status, or the owning server was destroyed.
  auto setStatusMessage(std::optional<std::string> statusMessage) -> bool;
  /// Changes `ttlMs` (from `createdAt`; std::nullopt is unlimited). False
  /// when there is no task, it is terminal, the owning server was destroyed,
  /// or the store refuses the value.
  auto setTtl(std::optional<std::int64_t> ttlMs) -> bool;
  /// Changes `pollIntervalMs`. False when there is no task, it is terminal,
  /// or the owning server was destroyed.
  auto setPollInterval(std::optional<std::int64_t> pollIntervalMs) -> bool;

  /// Whether the client declared support for @p inputRequest (an
  /// `inputRequests` value such as an `elicitation/create` request) in the
  /// capabilities of the request that created the task.
  [[nodiscard]] auto supportsInputRequest(const jsonrpc::JsonValue &inputRequest) const -> bool;

  /**
   * @brief Asks the client for input and waits for the answers.
   *
   * Moves the task to `input_required` with @p inputRequests (surfaced by
   * `tasks/get` and `notifications/tasks`), blocks until `tasks/update`
   * answered every key, then moves the task back to `working`.
   *
   * @return the responses keyed like @p inputRequests, or std::nullopt when
   * the task was cancelled, expired or finished meanwhile, or the context is
   * inline.
   * @throws ToolCallError -32602 when @p inputRequests is empty or malformed
   * or reuses a key issued earlier in this task (keys are unique for the
   * task's lifetime); ToolCallError -32021 whose `data.requiredCapabilities`
   * is a ClientCapabilities object when the client did not declare a
   * requested kind. Nothing is sent to the client in either case.
   */
  auto requestInput(mrtr::InputRequests inputRequests, std::optional<std::string> statusMessage = std::nullopt) -> std::optional<mrtr::InputResponses>;

  /// True once `tasks/cancel` was accepted for this task (cooperative: the
  /// work decides when to stop; its result is then discarded).
  [[nodiscard]] auto isCancelled() const -> bool;
  /// Blocks up to @p timeout for the cancellation signal; returns
  /// isCancelled(). Use it instead of sleeping between work steps.
  auto waitForCancellation(std::chrono::milliseconds timeout) const -> bool;
  /// Runs @p callback once when the task is cancelled (immediately when it
  /// already is). False for an inline context.
  auto onCancel(std::function<void()> callback) -> bool;

private:
  [[nodiscard]] auto isServerDestroyed() const noexcept -> bool;

  std::string taskId_;
  jsonrpc::RequestContext requestContext_;
  std::string toolName_;
  jsonrpc::JsonValue arguments_;
  std::shared_ptr<util::TaskReceiver> receiver_;
  std::shared_ptr<const std::atomic<bool>> serverDestroyed_;
};

}  // namespace mcp::server

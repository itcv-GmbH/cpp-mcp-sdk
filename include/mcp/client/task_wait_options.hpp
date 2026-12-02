#pragma once

#include <chrono>
#include <functional>
#include <optional>

#include <mcp/lifecycle/session/request_options.hpp>
#include <mcp/mrtr/round.hpp>
#include <mcp/util/task.hpp>
#include <mcp/util/task_receiver.hpp>

namespace mcp::client
{

/**
 * @brief Options of Client::waitForTask (poll a task to a terminal status).
 */
struct TaskWaitOptions
{
  /// Interval between polls when the task carries no `pollIntervalMs`.
  std::chrono::milliseconds defaultPollInterval {util::kDefaultTaskPollIntervalMs};
  /// Gives up (std::runtime_error) once this much time passed; unset waits
  /// until the task is terminal.
  std::optional<std::chrono::milliseconds> timeout;
  /// Answer `input_required` tasks: outstanding `inputRequests` not answered
  /// before are passed to `inputFetcher` and the responses sent with
  /// `tasks/update`.
  bool fulfilInput = true;
  /// Produces `inputResponses`; unset uses the client's MRTR input fetcher
  /// (setMrtrInputFetcher, or the registered elicitation, sampling and roots
  /// handlers). Returning std::nullopt declines: waitForTask throws.
  mrtr::MrtrRoundTrip::InputFetcher inputFetcher;
  /// Called with every observed task state.
  std::function<void(const util::Task &)> onStatus;
  /// Waits between polls; std::this_thread::sleep_for when unset.
  std::function<void(std::chrono::milliseconds)> sleep;
  /// Time source of `timeout`; std::chrono::steady_clock when unset.
  std::function<std::chrono::steady_clock::time_point()> clock;
  /// Options of every `tasks/get` and `tasks/update` sent.
  lifecycle::session::RequestOptions requestOptions;
};

}  // namespace mcp::client

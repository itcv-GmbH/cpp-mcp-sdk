#pragma once

// Shared helpers of the concurrency-model tests
// (.mydocs/plans/plan-concurrency-model.md, sections 4 and 9.2).

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#  include <filesystem>
#  include <system_error>
#endif
#if defined(__APPLE__)
#  include <mach/mach.h>
#endif

namespace cm_support
{

/// Exit code of failAndAbandon(). tools/extensions/run_isolated_scenarios.py
/// records any non-zero exit as "fail".
inline constexpr int kAbandonExitCode = 86;

/// Ends the process at once, as a failure, without unwinding.
///
/// Only for a case tagged [cm-prefix] that has already shown the defect and
/// whose objects are in a state where destructors would hang or crash (a call
/// under test is stuck, a thread cannot be joined). Unwinding would turn a
/// clear failure into a timeout. A case that is expected to pass never calls it.
[[noreturn]] inline auto failAndAbandon(std::string_view reason) noexcept -> void
{
  try
  {
    std::cout.flush();
    std::cerr << "CM-ABANDON: " << reason << '\n';
    std::cerr.flush();
  }
  catch (...)  // NOLINT(bugprone-empty-catch) - the process ends on the next line either way
  {
  }
  std::_Exit(kAbandonExitCode);
}

/// Runs `work` on its own thread and waits up to `limit` for it.
///
/// Returns true when `work` returned in time; an exception it threw is
/// rethrown here. Returns false when it is still running: the thread has been
/// detached and still uses everything `work` captured, so the caller must end
/// the case with failAndAbandon() and must not return or unwind.
template<typename Work>
[[nodiscard]] inline auto completesWithin(std::chrono::milliseconds limit, Work work) -> bool
{
  const auto outcome = std::make_shared<std::promise<void>>();
  std::future<void> finished = outcome->get_future();
  std::thread runner(
    [outcome, work = std::move(work)]() mutable -> void
    {
      try
      {
        work();
        outcome->set_value();
      }
      catch (...)
      {
        outcome->set_exception(std::current_exception());
      }
    });

  if (finished.wait_for(limit) != std::future_status::ready)
  {
    runner.detach();
    return false;
  }

  runner.join();
  finished.get();
  return true;
}

/// Threads of this process: task_threads() on macOS, /proc/self/task on Linux,
/// -1 (not measured) elsewhere.
[[nodiscard]] inline auto processThreadCount() -> long
{
#if defined(__APPLE__)
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
  {
    return -1;
  }
  for (mach_msg_type_number_t index = 0; index < count; ++index)
  {
    mach_port_deallocate(mach_task_self(), threads[index]);  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast, performance-no-int-to-ptr) - task_threads(3) API
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), static_cast<vm_size_t>(count) * sizeof(thread_act_t));
  return static_cast<long>(count);
#elif defined(__linux__)
  std::error_code error;
  const std::filesystem::directory_iterator tasks("/proc/self/task", error);
  if (error)
  {
    return -1;
  }
  long count = 0;
  for (const auto &entry : tasks)
  {
    static_cast<void>(entry);
    ++count;
  }
  return count;
#else
  return -1;
#endif
}

/// The open file descriptors of this process in ascending order: the entries of /dev/fd on
/// macOS and of /proc/self/fd on Linux, the descriptor of the listing included; nothing (not
/// measured) elsewhere.
[[nodiscard]] inline auto processOpenDescriptors() -> std::optional<std::vector<int>>
{
#if defined(__APPLE__) || defined(__linux__)
#  if defined(__APPLE__)
  const char *const listing = "/dev/fd";
#  else
  const char *const listing = "/proc/self/fd";
#  endif
  std::error_code error;
  const std::filesystem::directory_iterator entries(listing, error);
  if (error)
  {
    return std::nullopt;
  }
  std::vector<int> descriptors;
  for (const auto &entry : entries)
  {
    descriptors.push_back(std::stoi(entry.path().filename().string()));
  }
  std::sort(descriptors.begin(), descriptors.end());
  return descriptors;
#else
  return std::nullopt;
#endif
}

/// The descriptors open now that were not open in @p before (processOpenDescriptors()): those
/// opened since and still open. One that another part of the process closed meanwhile does not
/// count. The listing takes the lowest free descriptor, so its own shows up only when one
/// opened since is still open.
[[nodiscard]] inline auto descriptorsOpenedSince(const std::vector<int> &before) -> std::vector<int>
{
  const std::optional<std::vector<int>> now = processOpenDescriptors();
  std::vector<int> opened;
  if (now.has_value())
  {
    std::set_difference(now->begin(), now->end(), before.begin(), before.end(), std::back_inserter(opened));
  }
  return opened;
}

}  // namespace cm_support

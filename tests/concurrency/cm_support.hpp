#pragma once

// Shared helpers of the concurrency-model tests
// (.mydocs/plans/plan-concurrency-model.md, sections 4 and 9.2).

#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#if defined(__APPLE__)
#  include <mach/mach.h>
#elif defined(__linux__)
#  include <filesystem>
#  include <system_error>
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

}  // namespace cm_support

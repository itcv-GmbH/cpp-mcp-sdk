#pragma once

// Shared helpers of the concurrency-model tests
// (.mydocs/plans/plan-concurrency-model.md, sections 4 and 9.2).

#include <algorithm>
#include <chrono>
#include <cstdint>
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
#if defined(__linux__)
#  include <fstream>
#  include <sstream>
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

/// Runs `work` on a thread of its own, then keeps that thread alive, parked, until destroyed.
///
/// A std::thread::id names a thread only while it exists: once a thread has ended, a later
/// thread may carry its id (glibc reuses the pthread_t of a joined thread). A case that compares
/// the id of a thread with the thread that ran some code later keeps the first one in a
/// ParkedThread until the comparison is done: while it exists, a thread whose id equals id() is
/// this one. What `work` captured is let go of when it returns, not when the thread ends.
class ParkedThread
{
public:
  template<typename Work>
  explicit ParkedThread(Work work)
    : thread_(
        [this, work = std::move(work)]() mutable -> void
        {
          {
            Work running = std::move(work);
            running();
          }
          returnedPromise_.set_value();
          leave_.wait();
        })
  {
  }

  ~ParkedThread()
  {
    leavePromise_.set_value();
    thread_.join();
  }

  ParkedThread(const ParkedThread &) = delete;
  ParkedThread(ParkedThread &&) = delete;
  auto operator=(const ParkedThread &) -> ParkedThread & = delete;
  auto operator=(ParkedThread &&) -> ParkedThread & = delete;

  [[nodiscard]] auto id() const noexcept -> std::thread::id { return thread_.get_id(); }

  /// True once `work` has returned, within @p limit.
  [[nodiscard]] auto returnedWithin(std::chrono::milliseconds limit) const -> bool { return returned_.wait_for(limit) == std::future_status::ready; }

  /// Waits until `work` has returned.
  auto awaitReturned() const -> void { returned_.wait(); }

private:
  std::promise<void> returnedPromise_;
  std::shared_future<void> returned_ = returnedPromise_.get_future().share();
  std::promise<void> leavePromise_;
  std::shared_future<void> leave_ = leavePromise_.get_future().share();
  /// Last: the thread starts once the promises it uses exist.
  std::thread thread_;
};

/// Shuts a runtime of the case down when destroyed, on the thread that destroys it: the case's
/// thread, which joins the runtime's threads there. A runtime whose last reference goes on one of
/// its own threads (a handler that is still returning when the case lets go of everything else)
/// retires its threads instead, and they end after the case, where a later case that counts the
/// threads of the process would count them. Declare it after the runtime and before what uses it.
/// A null runtime (the process-wide one) is left alone.
template<typename Runtime>
class ShutDownOnExit
{
public:
  explicit ShutDownOnExit(std::shared_ptr<Runtime> runtime) noexcept
    : runtime_(std::move(runtime))
  {
  }

  ~ShutDownOnExit()
  {
    if (runtime_ != nullptr)
    {
      runtime_->shutdown();
    }
  }

  ShutDownOnExit(const ShutDownOnExit &) = delete;
  ShutDownOnExit(ShutDownOnExit &&) = delete;
  auto operator=(const ShutDownOnExit &) -> ShutDownOnExit & = delete;
  auto operator=(ShutDownOnExit &&) -> ShutDownOnExit & = delete;

private:
  std::shared_ptr<Runtime> runtime_;
};

#if defined(__linux__)
/// True when the task of @p taskDirectory (/proc/self/task/<tid>) is inside exit() or gone: its
/// stat lists PF_EXITING among its flags, or cannot be read any more.
[[nodiscard]] inline auto isExitingTask(const std::filesystem::path &taskDirectory) -> bool
{
  constexpr std::uint64_t kExitingFlag = 0x4U;  // PF_EXITING, include/linux/sched.h
  // The fields after the command name, which ends with the last ')': state, ppid, pgrp, session,
  // tty_nr, tpgid, flags (proc(5)).
  constexpr int kFieldsBeforeFlags = 6;
  std::ifstream statFile(taskDirectory / "stat");
  std::string line;
  if (!std::getline(statFile, line))
  {
    return true;
  }
  const std::size_t nameEnd = line.rfind(')');
  if (nameEnd == std::string::npos)
  {
    return false;
  }
  std::istringstream fields(line.substr(nameEnd + 1));
  std::string skipped;
  for (int field = 0; field < kFieldsBeforeFlags; ++field)
  {
    fields >> skipped;
  }
  std::uint64_t flags = 0;
  return (fields >> flags) && (flags & kExitingFlag) != 0;
}
#endif

/// Threads of this process: task_threads() on macOS, the tasks of /proc/self/task on Linux that
/// are not exiting, -1 (not measured) elsewhere.
///
/// On Linux a thread stays in /proc/self/task for a moment after std::thread::join() has
/// returned: the kernel wakes the joiner while the thread is still inside exit(), and lists it
/// until that ends. Under load that moment is long enough for a count taken right after a join,
/// at the start of the next case too, to see a thread that runs no code any more. A task in
/// exit() has PF_EXITING in the flags of its stat; it is not counted.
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
    if (!isExitingTask(entry.path()))
    {
      ++count;
    }
  }
  return count;
#else
  return -1;
#endif
}

/// processThreadCount() once it has stopped falling. A runtime whose last reference an earlier
/// case dropped on one of that runtime's own threads retires its threads after that case has
/// ended; a case that compares against a count taken at its start would see them leave. The
/// count is taken when it has not changed for a short while, at most five seconds after the call.
[[nodiscard]] inline auto processThreadCountOnceSettled() -> long
{
  constexpr int kStableSamples = 10;
  constexpr std::chrono::milliseconds kSampleInterval {10};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
  long count = processThreadCount();
  int stable = 0;
  while (count >= 0 && stable < kStableSamples && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(kSampleInterval);
    const long next = processThreadCount();
    stable = next == count ? stable + 1 : 0;
    count = next;
  }
  return count;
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

#if defined(__APPLE__)
#  include <array>
#  include <csignal>
#  include <cstdlib>
#  include <cstring>

#  include <sys/sysctl.h>
#  include <sys/types.h>
#  include <unistd.h>

// Compiler-RT weak hook names are fixed by the Apple/LLVM sanitizer ABI.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C"
{
auto __asan_default_options() -> const char *
{
  return "abort_on_error=0";
}

auto __tsan_default_options() -> const char *
{
  return "abort_on_error=0";
}

auto __ubsan_default_options() -> const char *
{
  return "abort_on_error=0";
}
}  // extern "C"
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)

namespace
{

constexpr int kQuietSignalExitBase = 128;

auto isDebuggerAttached() noexcept -> bool
{
  std::array<int, 4> mib {CTL_KERN, KERN_PROC, KERN_PROC_PID, ::getpid()};
  struct kinfo_proc info {};
  std::size_t size = sizeof(info);
  if (::sysctl(mib.data(), static_cast<unsigned int>(mib.size()), &info, &size, nullptr, 0) != 0)
  {
    return false;
  }
  const auto flags = static_cast<unsigned int>(info.kp_proc.p_flag);
  return (flags & static_cast<unsigned int>(P_TRACED)) != 0U;
}

auto quietCrashSignalHandler(int sig) noexcept -> void
{
  ::_exit(kQuietSignalExitBase + sig);
}

__attribute__((constructor)) auto installMacosQuietCrashSignals() noexcept -> void
{
  // Runs single-threaded during dyld image initialization before main().
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const char *allowReporter = std::getenv("MCP_SDK_ALLOW_MACOS_CRASH_REPORTER");
  if (allowReporter != nullptr && std::strcmp(allowReporter, "1") == 0)
  {
    return;
  }
  if (isDebuggerAttached())
  {
    return;
  }

  struct sigaction action {};
  action.sa_handler = &quietCrashSignalHandler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;

  constexpr std::array<int, 6> kSignals {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
  for (const int sig : kSignals)
  {
    static_cast<void>(::sigaction(sig, &action, nullptr));
  }
}

}  // namespace
#endif

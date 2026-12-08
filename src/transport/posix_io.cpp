#ifndef _WIN32

#  include <array>
#  include <atomic>
#  include <cerrno>
#  include <chrono>
#  include <cstddef>
#  include <string_view>
#  include <system_error>
#  include <utility>

#  include "transport/posix_io.hpp"

#  include <fcntl.h>
#  include <poll.h>
#  include <unistd.h>
#  ifndef F_SETNOSIGPIPE
#    include <signal.h>  // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) - pthread_sigmask(3)
#  endif

// The POSIX C interface: variadic fcntl(), flag words, out parameters.
// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg, hicpp-vararg, hicpp-signed-bitwise, bugprone-signed-bitwise, misc-include-cleaner)

namespace mcp::transport::detail::posix_io
{

/// A child whose standard descriptor is the descriptor it was given keeps close-on-exec on it,
/// and loses it: the ends of a pipe stay out of that range.
static constexpr int kFirstNonStandardDescriptor = 3;

[[noreturn]] static auto failWith(const char *what) -> void
{
  throw std::system_error(errno, std::generic_category(), what);
}

static auto addFlag(int descriptor, int getCommand, int setCommand, int flag, const char *what) -> void
{
  const int flags = ::fcntl(descriptor, getCommand);
  if (flags < 0 || ::fcntl(descriptor, setCommand, flags | flag) < 0)
  {
    failWith(what);
  }
}

#  ifndef F_SETNOSIGPIPE
namespace
{
/// Keeps a SIGPIPE that a write raises for the calling thread from being delivered: it is
/// blocked for the thread while this object lives, and taken out of the pending signals again,
/// unless one was pending before.
class SigpipeBlock final
{
public:
  SigpipeBlock() noexcept
  {
    sigset_t pending;
    ::sigemptyset(&pending);
    ::sigpending(&pending);
    pendingBefore_ = ::sigismember(&pending, SIGPIPE) == 1;

    sigset_t pipeOnly = pipeSignal();
    blocked_ = ::pthread_sigmask(SIG_BLOCK, &pipeOnly, &previous_) == 0;
  }

  ~SigpipeBlock() noexcept
  {
    if (!blocked_)
    {
      return;
    }
    if (!pendingBefore_)
    {
      sigset_t pending;
      ::sigemptyset(&pending);
      ::sigpending(&pending);
      if (::sigismember(&pending, SIGPIPE) == 1)
      {
        const sigset_t pipeOnly = pipeSignal();
        int taken = 0;
        static_cast<void>(::sigwait(&pipeOnly, &taken));
      }
    }
    static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous_, nullptr));
  }

  SigpipeBlock(const SigpipeBlock &) = delete;
  auto operator=(const SigpipeBlock &) -> SigpipeBlock & = delete;
  SigpipeBlock(SigpipeBlock &&) = delete;
  auto operator=(SigpipeBlock &&) -> SigpipeBlock & = delete;

private:
  static auto pipeSignal() noexcept -> sigset_t
  {
    sigset_t set;
    ::sigemptyset(&set);
    ::sigaddset(&set, SIGPIPE);
    return set;
  }

  sigset_t previous_ {};
  bool pendingBefore_ = false;
  bool blocked_ = false;
};
}  // namespace
#  endif

Descriptor::Descriptor(int descriptor) noexcept
  : descriptor_(descriptor)
{
}

Descriptor::~Descriptor() noexcept
{
  reset();
}

Descriptor::Descriptor(Descriptor &&other) noexcept
  : descriptor_(std::exchange(other.descriptor_, -1))
{
}

auto Descriptor::operator=(Descriptor &&other) noexcept -> Descriptor &
{
  if (this != &other)
  {
    reset();
    descriptor_ = std::exchange(other.descriptor_, -1);
  }
  return *this;
}

auto Descriptor::reset() noexcept -> void
{
  if (descriptor_ >= 0)
  {
    static_cast<void>(::close(descriptor_));
    descriptor_ = -1;
  }
}

auto makePipe() -> Pipe
{
  std::array<int, 2> ends {-1, -1};
#  ifdef __linux__
  if (::pipe2(ends.data(), O_CLOEXEC) != 0)
  {
    failWith("pipe2() failed");
  }
#  else
  // NOLINTNEXTLINE(android-cloexec-pipe) - no pipe2() here; close-on-exec is set below
  if (::pipe(ends.data()) != 0)
  {
    failWith("pipe() failed");
  }
#  endif

  Pipe pipe {Descriptor(ends[0]), Descriptor(ends[1])};
  for (Descriptor *end : {&pipe.read, &pipe.write})
  {
    if (end->get() < kFirstNonStandardDescriptor)
    {
      const int moved = ::fcntl(end->get(), F_DUPFD_CLOEXEC, kFirstNonStandardDescriptor);
      if (moved < 0)
      {
        failWith("fcntl(F_DUPFD_CLOEXEC) failed");
      }
      *end = Descriptor(moved);
    }
#  ifndef __linux__
    // Not atomic with pipe(): a child that another thread starts in between inherits the end.
    addFlag(end->get(), F_GETFD, F_SETFD, FD_CLOEXEC, "fcntl(FD_CLOEXEC) failed");
#  endif
  }
  return pipe;
}

auto setNonBlocking(const Descriptor &descriptor) -> void
{
  addFlag(descriptor.get(), F_GETFL, F_SETFL, O_NONBLOCK, "fcntl(O_NONBLOCK) failed");
}

auto prepareForWriteSome(const Descriptor &descriptor) -> void
{
#  ifdef F_SETNOSIGPIPE
  if (::fcntl(descriptor.get(), F_SETNOSIGPIPE, 1) < 0)
  {
    failWith("fcntl(F_SETNOSIGPIPE) failed");
  }
#  else
  static_cast<void>(descriptor);
#  endif
}

auto readSome(const Descriptor &descriptor, char *buffer, std::size_t size) -> IoResult
{
  for (;;)
  {
    const ssize_t count = ::read(descriptor.get(), buffer, size);
    if (count > 0)
    {
      return {IoStatus::kDone, static_cast<std::size_t>(count)};
    }
    if (count == 0)
    {
      return {IoStatus::kEnded, 0};
    }
    if (errno == EINTR)
    {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK)
    {
      return {IoStatus::kWouldBlock, 0};
    }
    failWith("read() failed");
  }
}

auto writeSome(const Descriptor &descriptor, std::string_view bytes) -> IoResult
{
#  ifndef F_SETNOSIGPIPE
  const SigpipeBlock sigpipeBlock;
#  endif
  for (;;)
  {
    const ssize_t count = ::write(descriptor.get(), bytes.data(), bytes.size());
    if (count >= 0)
    {
      return {count > 0 ? IoStatus::kDone : IoStatus::kWouldBlock, static_cast<std::size_t>(count)};
    }
    if (errno == EINTR)
    {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK)
    {
      return {IoStatus::kWouldBlock, 0};
    }
    if (errno == EPIPE)
    {
      return {IoStatus::kEnded, 0};
    }
    failWith("write() failed");
  }
}

Wake::Wake()
  : pipe_(makePipe())
{
  setNonBlocking(pipe_.read);
  setNonBlocking(pipe_.write);
}

auto Wake::raise() noexcept -> void
{
  if (raised_.exchange(true, std::memory_order_acq_rel))
  {
    return;
  }
  // This object holds the reading end, so the write raises no SIGPIPE; one byte always fits.
  const char byte = 1;
  while (::write(pipe_.write.get(), &byte, 1) < 0 && errno == EINTR)
  {
  }
}

auto waitReadable(const Descriptor *first, const Descriptor *second, const Wake *wake, std::chrono::milliseconds timeout) -> Readable
{
  // poll() skips an entry whose descriptor is negative.
  std::array<pollfd, 3> entries {};
  entries[0] = {first != nullptr ? first->get() : -1, POLLIN, 0};
  entries[1] = {second != nullptr ? second->get() : -1, POLLIN, 0};
  entries[2] = {wake != nullptr ? wake->readable().get() : -1, POLLIN, 0};
  const int limit = timeout.count() < 0 ? -1 : static_cast<int>(timeout.count());
  for (;;)
  {
    if (::poll(entries.data(), entries.size(), limit) >= 0)
    {
      return {entries[0].revents != 0, entries[1].revents != 0, entries[2].revents != 0 || (wake != nullptr && wake->isRaised())};
    }
    if (errno != EINTR)
    {
      failWith("poll() failed");
    }
  }
}

auto waitWritable(const Descriptor &descriptor, const Wake &wake) -> bool
{
  std::array<pollfd, 2> entries {};
  entries[0] = {descriptor.get(), POLLOUT, 0};
  entries[1] = {wake.readable().get(), POLLIN, 0};
  for (;;)
  {
    if (::poll(entries.data(), entries.size(), -1) >= 0)
    {
      return entries[1].revents == 0 && !wake.isRaised();
    }
    if (errno != EINTR)
    {
      failWith("poll() failed");
    }
  }
}

}  // namespace mcp::transport::detail::posix_io

// NOLINTEND(cppcoreguidelines-pro-type-vararg, hicpp-vararg, hicpp-signed-bitwise, bugprone-signed-bitwise, misc-include-cleaner)

#endif

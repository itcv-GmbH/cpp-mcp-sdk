#pragma once

// Private to the SDK sources: pipes and descriptors of a POSIX system, read and written without
// blocking, and a wait that another thread can end. Empty on Windows.

#ifndef _WIN32

#  include <atomic>
#  include <chrono>
#  include <cstddef>
#  include <cstdint>
#  include <string_view>

namespace mcp::transport::detail::posix_io
{

/// An owned descriptor; closed when destroyed.
class Descriptor final
{
public:
  Descriptor() noexcept = default;
  explicit Descriptor(int descriptor) noexcept;
  ~Descriptor() noexcept;

  Descriptor(const Descriptor &) = delete;
  auto operator=(const Descriptor &) -> Descriptor & = delete;
  Descriptor(Descriptor &&other) noexcept;
  auto operator=(Descriptor &&other) noexcept -> Descriptor &;

  [[nodiscard]] auto valid() const noexcept -> bool { return descriptor_ >= 0; }
  [[nodiscard]] auto get() const noexcept -> int { return descriptor_; }
  auto reset() noexcept -> void;

private:
  int descriptor_ = -1;
};

struct Pipe
{
  Descriptor read;
  Descriptor write;
};

/// A pipe whose two ends no child process inherits (close-on-exec), and of which neither is one
/// of the standard descriptors 0 to 2. Throws std::system_error.
[[nodiscard]] auto makePipe() -> Pipe;

/// Makes reads and writes of @p descriptor return instead of waiting. Throws std::system_error.
auto setNonBlocking(const Descriptor &descriptor) -> void;

/// Call once for a descriptor that writeSome() writes to: where the system can switch SIGPIPE
/// off for one descriptor (macOS raises it for the process, not for the writing thread), this
/// does. Throws std::system_error.
auto prepareForWriteSome(const Descriptor &descriptor) -> void;

enum class IoStatus : std::uint8_t
{
  /// `bytes` were read or written (at least one).
  kDone,
  /// Nothing can be read or written now; wait and call again.
  kWouldBlock,
  /// Reading: end of file. Writing: nobody reads the pipe any more.
  kEnded,
};

struct IoResult
{
  IoStatus status = IoStatus::kWouldBlock;
  std::size_t bytes = 0;
};

/// Reads what is there, at most @p size bytes, without waiting. Throws std::system_error.
[[nodiscard]] auto readSome(const Descriptor &descriptor, char *buffer, std::size_t size) -> IoResult;

/// Writes as much of @p bytes as the descriptor takes without waiting. Raises no SIGPIPE: a pipe
/// without a reader is kEnded. Throws std::system_error.
[[nodiscard]] auto writeSome(const Descriptor &descriptor, std::string_view bytes) -> IoResult;

/// Ends the waits below, from any thread. Once raised it stays raised.
class Wake final
{
public:
  /// Throws std::system_error.
  Wake();

  auto raise() noexcept -> void;
  [[nodiscard]] auto isRaised() const noexcept -> bool { return raised_.load(std::memory_order_acquire); }
  [[nodiscard]] auto readable() const noexcept -> const Descriptor & { return pipe_.read; }

private:
  Pipe pipe_;
  std::atomic<bool> raised_ {false};
};

struct Readable
{
  bool first = false;
  bool second = false;
  bool woken = false;
};

/// Waits until @p first or @p second (each may be null) has something to read or has ended,
/// @p wake (may be null) is raised, or @p timeout has passed (negative: no timeout). When the
/// timeout passed, nothing is set. Throws std::system_error.
[[nodiscard]] auto waitReadable(const Descriptor *first, const Descriptor *second, const Wake *wake, std::chrono::milliseconds timeout) -> Readable;

/// Waits until @p descriptor takes bytes or has lost its reader. Returns false when @p wake was
/// raised instead. Throws std::system_error.
[[nodiscard]] auto waitWritable(const Descriptor &descriptor, const Wake &wake) -> bool;

}  // namespace mcp::transport::detail::posix_io

#endif

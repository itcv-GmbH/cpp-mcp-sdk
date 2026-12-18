#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "mcp/transport/stdio_subprocess.hpp"

// Private to the SDK sources: what the stdio client transport needs from a StdioSubprocess
// beyond its public interface.

namespace mcp::transport::detail
{

enum class StdioLineRead : std::uint8_t
{
  /// A line was read.
  kLine,
  /// The child's output has ended, or interrupt() was called.
  kEnd,
  /// The child wrote a line of more than the given number of bytes. The line is dropped; the
  /// next call reads what follows it.
  kTooLong,
};

struct StdioSubprocessAccess
{
  /// StdioSubprocess::readLine() with a bound: @p maxLineBytes is the longest line accepted,
  /// 0 for any length.
  static auto readLine(StdioSubprocess &subprocess, std::string &line, std::size_t maxLineBytes) -> StdioLineRead;

  /// Ends a readLine(), a waitWritable() and a writeLine() that are in progress, and every
  /// later one: reading reports the end of the output and writing throws. May be called from
  /// any thread. On Windows it has no effect: there they end when the child has ended.
  static auto interrupt(StdioSubprocess &subprocess) noexcept -> void;

  /// Writes as much of @p bytes to the child's stdin as the child takes without waiting, and
  /// returns how much that was. On Windows it writes all of it and waits for the child to take
  /// it. Throws std::runtime_error like writeLine(), which it replaces for its caller: one
  /// thread at a time.
  static auto writeSome(StdioSubprocess &subprocess, std::string_view bytes) -> std::size_t;

  /// Waits until the child takes more. False when interrupt() was called instead.
  static auto waitWritable(StdioSubprocess &subprocess) -> bool;
};

}  // namespace mcp::transport::detail

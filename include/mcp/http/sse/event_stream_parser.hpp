#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/http/sse/detail/internal.hpp>
#include <mcp/http/sse/event.hpp>

namespace mcp::http::sse
{

/// Incremental WHATWG HTML (§9.2.5 / §9.2.6) Server-Sent Events parser.
///
/// Shared by whole-body parseEvents() and live stream reading so both paths
/// obey the exact same framing rules:
/// - Strips at most one stream-initial UTF-8 BOM (`\xEF\xBB\xBF`), even when
///   split across chunks.
/// - Recognizes `\r\n`, `\n`, and `\r` line endings across arbitrary chunk
///   boundaries.
/// - Discards `:` comment lines immediately without accumulating them in
///   pendingBytes().
/// - Ignores `id:` fields containing U+0000 NULL and non-numeric `retry:`
///   fields without clobbering earlier valid values.
class EventStreamParser
{
public:
  EventStreamParser() = default;

  /// Constructs a parser enforcing a maximum byte limit on the combined
  /// `id` + `event` + `data` payload of any single event, plus a matching
  /// single-line guard (with a fixed 7-byte allowance for the SSE field
  /// prefix) against unbounded lines. Zero disables the limit.
  explicit EventStreamParser(std::size_t maxMessageSizeBytes) noexcept
    : maxMessageSizeBytes_(maxMessageSizeBytes)
  {
  }

  auto feed(std::string_view chunk) -> void
  {
    if (chunk.empty())
    {
      return;
    }

    if (!bomResolved_)
    {
      std::size_t consumed = 0;
      while (consumed < chunk.size() && !bomResolved_)
      {
        const auto byte = static_cast<unsigned char>(chunk[consumed]);
        if (byte == kUtf8Bom.at(bomPrefix_.size()))
        {
          bomPrefix_.push_back(chunk[consumed]);
          ++consumed;
          if (bomPrefix_.size() == kUtf8Bom.size())
          {
            bomPrefix_.clear();
            bomResolved_ = true;
          }
        }
        else
        {
          bomResolved_ = true;
          if (!bomPrefix_.empty())
          {
            const std::string prefix = std::move(bomPrefix_);
            bomPrefix_.clear();
            feedBytes(prefix);
          }
        }
      }

      chunk.remove_prefix(consumed);
    }

    if (!chunk.empty())
    {
      feedBytes(chunk);
    }
  }

  /// Ends a live event stream per WHATWG §9.2.6: discards any incomplete
  /// trailing line or unterminated event while keeping already dispatched
  /// events available to takeEvents().
  auto finish() -> void
  {
    bomResolved_ = true;
    bomPrefix_.clear();
    skipNextLf_ = false;
    lineBuffer_.clear();
    current_ = Event {};
    hasData_ = false;
  }

  /// Ends a complete whole-body SSE payload: processes any trailing line
  /// without a final line break and flushes any pending event into
  /// readyEvents_ (whole-body compatibility for parseEvents()).
  auto finishAndFlush() -> void
  {
    if (!bomResolved_ && !bomPrefix_.empty())
    {
      bomResolved_ = true;
      const std::string prefix = std::move(bomPrefix_);
      bomPrefix_.clear();
      feedBytes(prefix);
    }

    bomResolved_ = true;
    skipNextLf_ = false;
    if (!lineBuffer_.empty())
    {
      processLine(lineBuffer_);
      lineBuffer_.clear();
    }
    detail::flushParsedEvent(readyEvents_, current_, hasData_);
    hasData_ = false;
  }

  [[nodiscard]] auto takeEvents() -> std::vector<Event>
  {
    std::vector<Event> events;
    events.swap(readyEvents_);
    return events;
  }

  [[nodiscard]] auto pendingBytes() const noexcept -> std::size_t
  {
    return bomPrefix_.size() + lineBuffer_.size() + current_.data.size() + (current_.event.has_value() ? current_.event->size() : 0U)
      + (current_.id.has_value() ? current_.id->size() : 0U);
  }

private:
  static constexpr std::array<unsigned char, 3> kUtf8Bom {0xEFU, 0xBBU, 0xBFU};
  /// Fixed allowance for the longest recognized SSE field prefix ("event: " / "retry: ").
  static constexpr std::size_t kMaxFieldPrefixBytes = 7U;

  [[nodiscard]] auto maxLineLength() const noexcept -> std::size_t
  {
    return maxMessageSizeBytes_ > std::numeric_limits<std::size_t>::max() - kMaxFieldPrefixBytes ? std::numeric_limits<std::size_t>::max()
                                                                                                 : maxMessageSizeBytes_ + kMaxFieldPrefixBytes;
  }

  auto ensureLineWithinLimit(std::size_t segmentLength) const -> void
  {
    if (maxMessageSizeBytes_ == 0U)
    {
      return;
    }

    const std::size_t lineLimit = maxLineLength();
    if (lineBuffer_.size() > lineLimit || segmentLength > lineLimit - lineBuffer_.size())
    {
      throw std::runtime_error("SSE message exceeds configured max message size.");
    }
  }

  auto advancePastLineBreak(std::string_view bytes, std::size_t lineBreak) noexcept -> std::size_t
  {
    if (bytes[lineBreak] != '\r')
    {
      return lineBreak + 1;
    }

    if (lineBreak + 1 < bytes.size())
    {
      return bytes[lineBreak + 1] == '\n' ? lineBreak + 2 : lineBreak + 1;
    }

    skipNextLf_ = true;
    return bytes.size();
  }

  auto feedBytes(std::string_view bytes) -> void
  {
    std::size_t index = 0;
    if (skipNextLf_)
    {
      skipNextLf_ = false;
      if (bytes[0] == '\n')
      {
        index = 1;
      }
    }

    while (index < bytes.size())
    {
      const std::size_t lineBreak = bytes.find_first_of("\r\n", index);
      if (lineBreak == std::string_view::npos)
      {
        ensureLineWithinLimit(bytes.size() - index);
        lineBuffer_.append(bytes.substr(index));
        break;
      }

      const std::size_t segmentLength = lineBreak - index;
      ensureLineWithinLimit(segmentLength);

      if (lineBuffer_.empty())
      {
        processLine(bytes.substr(index, segmentLength));
      }
      else
      {
        lineBuffer_.append(bytes.substr(index, segmentLength));
        processLine(lineBuffer_);
        lineBuffer_.clear();
      }
      index = advancePastLineBreak(bytes, lineBreak);
    }
  }

  auto processLine(std::string_view line) -> void
  {
    if (line.empty())
    {
      detail::flushParsedEvent(readyEvents_, current_, hasData_);
      hasData_ = false;
      return;
    }

    if (line.front() == ':')
    {
      return;
    }

    const std::size_t separator = line.find(':');
    const std::string_view field = separator == std::string_view::npos ? line : line.substr(0, separator);

    std::string_view value;
    if (separator != std::string_view::npos)
    {
      value = line.substr(separator + 1);
      if (!value.empty() && value.front() == ' ')
      {
        value.remove_prefix(1);
      }
    }

    if (field == "event")
    {
      if (value.empty())
      {
        current_.event.reset();
      }
      else
      {
        current_.event = std::string(value);
      }
      checkCurrentEventSize();
    }
    else if (field == "id")
    {
      if (value.find('\0') == std::string_view::npos)
      {
        current_.id = std::string(value);
        checkCurrentEventSize();
      }
    }
    else if (field == "retry")
    {
      if (const std::optional<std::uint32_t> parsed = detail::parseRetryField(value); parsed.has_value())
      {
        current_.retryMilliseconds = *parsed;
      }
    }
    else if (field == "data")
    {
      current_.data.append(value.data(), value.size());
      current_.data.push_back('\n');
      hasData_ = true;
      checkCurrentEventSize();
    }
  }

  auto checkCurrentEventSize() const -> void
  {
    if (maxMessageSizeBytes_ == 0U)
    {
      return;
    }

    const std::size_t idBytes = current_.id.has_value() ? current_.id->size() : 0U;
    const std::size_t eventBytes = current_.event.has_value() ? current_.event->size() : 0U;
    const std::size_t dataBytes = !current_.data.empty() && current_.data.back() == '\n' ? current_.data.size() - 1U : current_.data.size();

    if (idBytes > maxMessageSizeBytes_ || eventBytes > maxMessageSizeBytes_ - idBytes || dataBytes > maxMessageSizeBytes_ - idBytes - eventBytes)
    {
      throw std::runtime_error("SSE message exceeds configured max message size.");
    }
  }

  std::size_t maxMessageSizeBytes_ = 0U;
  bool bomResolved_ = false;
  std::string bomPrefix_;
  bool skipNextLf_ = false;
  std::string lineBuffer_;
  Event current_;
  bool hasData_ = false;
  std::vector<Event> readyEvents_;
};

}  // namespace mcp::http::sse

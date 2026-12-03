#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/http/sse/detail/internal.hpp>
#include <mcp/http/sse/event.hpp>
#include <mcp/http/sse/event_id_cursor.hpp>
#include <mcp/http/sse/event_stream_parser.hpp>

namespace mcp::http::sse
{

inline auto makeEventId(std::string_view streamId, std::uint64_t cursor) -> std::string
{
  if (!detail::isVisibleAscii(streamId) || streamId.find(':') != std::string_view::npos || cursor == 0)
  {
    return {};
  }

  std::string eventId;
  eventId.reserve(streamId.size() + 1 + detail::kMaxCursorDigits);
  eventId.append(streamId.data(), streamId.size());
  eventId.push_back(':');
  eventId += std::to_string(cursor);
  return eventId;
}

inline auto parseEventId(std::string_view eventId) -> std::optional<EventIdCursor>
{
  const std::size_t separator = eventId.rfind(':');
  if (separator == std::string_view::npos || separator == 0 || separator + 1 >= eventId.size())
  {
    return std::nullopt;
  }

  const std::string_view streamId = eventId.substr(0, separator);
  const std::string_view cursorText = eventId.substr(separator + 1);
  if (!detail::isVisibleAscii(streamId) || streamId.find(':') != std::string_view::npos)
  {
    return std::nullopt;
  }

  std::uint64_t cursor = 0;
  for (const char character : cursorText)
  {
    if (character < '0' || character > '9')
    {
      return std::nullopt;
    }

    const auto digit = static_cast<std::uint64_t>(character - '0');
    if (cursor > (std::numeric_limits<std::uint64_t>::max() - digit) / detail::kDecimalBase)
    {
      return std::nullopt;
    }

    cursor = (cursor * detail::kDecimalBase) + digit;
  }

  if (cursor == 0)
  {
    return std::nullopt;
  }

  return EventIdCursor {std::string(streamId), cursor};
}

inline auto encodeEvent(const Event &event) -> std::string
{
  std::string encoded;

  if (event.event.has_value() && detail::isValidSseFieldValue(*event.event))
  {
    encoded += "event: ";
    encoded += *event.event;
    encoded.push_back('\n');
  }

  if (event.id.has_value() && detail::isValidSseFieldValue(*event.id))
  {
    encoded += "id: ";
    encoded += *event.id;
    encoded.push_back('\n');
  }

  if (event.retryMilliseconds.has_value())
  {
    encoded += "retry: ";
    encoded += std::to_string(*event.retryMilliseconds);
    encoded.push_back('\n');
  }

  detail::appendDataLines(encoded, event.data);
  encoded.push_back('\n');
  return encoded;
}

inline auto encodeEvents(const std::vector<Event> &events) -> std::string
{
  std::string encoded;
  for (const Event &event : events)
  {
    encoded += encodeEvent(event);
  }

  return encoded;
}

inline auto parseEvents(std::string_view encodedEvents) -> std::vector<Event>
{
  EventStreamParser parser;
  parser.feed(encodedEvents);
  parser.finishAndFlush();
  return parser.takeEvents();
}

}  // namespace mcp::http::sse

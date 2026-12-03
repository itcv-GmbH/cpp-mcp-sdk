#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/http/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace sse = mcp::http::sse;

auto eventsEqual(const std::vector<sse::Event> &lhs, const std::vector<sse::Event> &rhs) -> bool
{
  if (lhs.size() != rhs.size())
  {
    return false;
  }

  for (std::size_t index = 0; index < lhs.size(); ++index)
  {
    if (lhs[index].event != rhs[index].event || lhs[index].id != rhs[index].id || lhs[index].retryMilliseconds != rhs[index].retryMilliseconds
        || lhs[index].data != rhs[index].data)
    {
      return false;
    }
  }

  return true;
}

auto makeEvent(std::string data,
               std::optional<std::string> id = std::nullopt,
               std::optional<std::uint32_t> retryMilliseconds = std::nullopt,
               std::optional<std::string> eventType = std::nullopt) -> sse::Event
{
  sse::Event event;
  event.event = std::move(eventType);
  event.id = std::move(id);
  event.retryMilliseconds = retryMilliseconds;
  event.data = std::move(data);
  return event;
}

auto parseByteByByte(std::string_view input) -> std::vector<sse::Event>
{
  sse::EventStreamParser parser;
  std::vector<sse::Event> collected;
  for (std::size_t index = 0; index < input.size(); ++index)
  {
    parser.feed(input.substr(index, 1));
    std::vector<sse::Event> batch = parser.takeEvents();
    collected.insert(collected.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
  }
  parser.finish();
  std::vector<sse::Event> tail = parser.takeEvents();
  collected.insert(collected.end(), std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
  return collected;
}

auto parseTwoChunkSplit(std::string_view input, std::size_t splitAt) -> std::vector<sse::Event>
{
  sse::EventStreamParser parser;
  std::vector<sse::Event> collected;

  parser.feed(input.substr(0, splitAt));
  {
    std::vector<sse::Event> batch = parser.takeEvents();
    collected.insert(collected.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
  }

  parser.feed(input.substr(splitAt));
  {
    std::vector<sse::Event> batch = parser.takeEvents();
    collected.insert(collected.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
  }

  parser.finish();
  {
    std::vector<sse::Event> batch = parser.takeEvents();
    collected.insert(collected.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
  }
  return collected;
}

struct TableCase
{
  std::string_view name;
  std::string input;
  std::vector<sse::Event> expected;
};

}  // namespace

TEST_CASE("WHATWG SSE parser handles leading BOM, CR/LF/CRLF line endings, comments, and field rules", "[transport][http][sse][F1-P-647]")
{
  const std::vector<TableCase> cases = {
    {
      "leading UTF-8 BOM stripped before first field",
      std::string("\xEF\xBB\xBF", 3) + "data: first\n\ndata: second\n\n",
      {makeEvent("first"), makeEvent("second")},
    },
    {
      "second leading UTF-8 BOM is not stripped",
      std::string("\xEF\xBB\xBF\xEF\xBB\xBF", 6) + "data: dropped\n\ndata: kept\n\n",
      {makeEvent("kept")},
    },
    {
      "partial BOM prefix mismatch preserves stream after first line",
      std::string("\xEF\xBB", 2) + "X\r\ndata: ok\r\n\r\n",
      {makeEvent("ok")},
    },
    {
      "CR-only line endings dispatch multi-line and multiple events",
      "id: cr-1\rdata: alpha\rdata: beta\r\rdata: gamma\r\r",
      {makeEvent("alpha\nbeta", "cr-1"), makeEvent("gamma")},
    },
    {
      "mixed CR, LF, and CRLF line endings",
      "event: custom\r\ndata: line1\rdata: line2\n\r\nid: mix-2\rdata: done\r\n\n",
      {makeEvent("line1\nline2", std::nullopt, std::nullopt, "custom"), makeEvent("done", "mix-2")},
    },
    {
      "standalone and interleaved comments do not break events",
      ":keep-alive\r\n: another\rdata: one\n: mid-event comment\r\ndata: two\r\n\r\n:\n",
      {makeEvent("one\ntwo")},
    },
    {
      "single leading U+0020 space stripped; extra space and tab preserved; colon-less fields",
      "data:  two-spaces\ndata:\twith-tab\ndata\n\nid\n\n",
      {makeEvent(" two-spaces\n\twith-tab\n"), makeEvent("", "")},
    },
    {
      "valid retry and id preserved across multiple updates",
      "id: e1\nretry: 0\nretry: 1500\ndata: ok\n\n",
      {makeEvent("ok", "e1", 1500U)},
    },
  };

  for (const TableCase &testCase : cases)
  {
    INFO("case: " << testCase.name);
    const std::vector<sse::Event> whole = sse::parseEvents(testCase.input);
    REQUIRE(eventsEqual(whole, testCase.expected));

    const std::vector<sse::Event> byByte = parseByteByByte(testCase.input);
    REQUIRE(eventsEqual(byByte, whole));

    for (std::size_t split = 0; split <= testCase.input.size(); ++split)
    {
      INFO("split at: " << split);
      const std::vector<sse::Event> splitResult = parseTwoChunkSplit(testCase.input, split);
      REQUIRE(eventsEqual(splitResult, whole));
    }
  }

  SECTION("chunk-final CR followed by LF does not spuriously dispatch before blank line")
  {
    sse::EventStreamParser parser;
    parser.feed("data: part1\r");
    REQUIRE(parser.takeEvents().empty());
    parser.feed("\ndata: part2\r\n\r\n");
    const std::vector<sse::Event> events = parser.takeEvents();
    REQUIRE(eventsEqual(events, {makeEvent("part1\npart2")}));
  }
}

TEST_CASE("WHATWG SSE parser ignores id with NUL, non-numeric retry, and standalone comments", "[transport][http][sse][F1-N-648]")
{
  SECTION("id containing NUL is ignored without overwriting prior valid id across all splits")
  {
    std::string input = "id: good-1\nid: bad";
    input.push_back('\0');
    input += "id\ndata: payload\n\n";

    const std::vector<sse::Event> whole = sse::parseEvents(input);
    REQUIRE(whole.size() == 1);
    REQUIRE(whole[0].id == std::optional<std::string> {"good-1"});
    REQUIRE(whole[0].data == "payload");
    REQUIRE(eventsEqual(parseByteByByte(input), whole));
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      REQUIRE(eventsEqual(parseTwoChunkSplit(input, split), whole));
    }
  }

  SECTION("id containing NUL alone leaves id unset and emits no event without other fields")
  {
    std::string onlyNullId = "id: a";
    onlyNullId.push_back('\0');
    onlyNullId += "b\n\n";
    REQUIRE(sse::parseEvents(onlyNullId).empty());
    REQUIRE(parseByteByByte(onlyNullId).empty());

    std::string nullIdWithData = "id: a";
    nullIdWithData.push_back('\0');
    nullIdWithData += "b\ndata: body\n\n";
    const std::vector<sse::Event> events = sse::parseEvents(nullIdWithData);
    REQUIRE(events.size() == 1);
    REQUIRE_FALSE(events[0].id.has_value());
    REQUIRE(events[0].data == "body");
    REQUIRE(eventsEqual(parseByteByByte(nullIdWithData), events));
  }

  SECTION("non-numeric, empty, negative, and overflowing retry values are ignored without clearing prior retry")
  {
    const std::string input = "retry: 750\nretry: abc\nretry: \nretry\nretry: -5\nretry: 10ms\nretry:  900\nretry: 99999999999999\ndata: ok\n\n";
    const std::vector<sse::Event> events = sse::parseEvents(input);
    REQUIRE(events.size() == 1);
    REQUIRE(events[0].retryMilliseconds == std::optional<std::uint32_t> {750U});
    REQUIRE(events[0].data == "ok");
    REQUIRE(eventsEqual(parseByteByByte(input), events));

    REQUIRE(sse::parseEvents("retry: invalid\n\n").empty());
    REQUIRE(parseByteByByte("retry: invalid\n\n").empty());
  }

  SECTION("standalone keep-alive comments emit no events and never accumulate in pendingBytes")
  {
    sse::EventStreamParser parser;
    for (int i = 0; i < 500; ++i)
    {
      parser.feed(":\r\n");
      parser.feed(": keep-alive\n");
      parser.feed(": ping\r");
      REQUIRE(parser.takeEvents().empty());
      REQUIRE(parser.pendingBytes() == 0U);
    }

    // Even when a keep-alive CRLF is split across reads, pendingBytes stays zero.
    parser.feed(":\r");
    REQUIRE(parser.pendingBytes() == 0U);
    parser.feed("\n");
    REQUIRE(parser.pendingBytes() == 0U);
    REQUIRE(parser.takeEvents().empty());
  }

  SECTION("live finish discards unterminated trailing event without emitting it")
  {
    sse::EventStreamParser parser;
    parser.feed("data: complete\n\ndata: unterminated\n");
    const std::vector<sse::Event> complete = parser.takeEvents();
    REQUIRE(eventsEqual(complete, {makeEvent("complete")}));
    REQUIRE(parser.pendingBytes() > 0U);

    parser.finish();
    REQUIRE(parser.takeEvents().empty());
    REQUIRE(parser.pendingBytes() == 0U);
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

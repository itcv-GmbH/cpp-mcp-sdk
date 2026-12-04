#include <cstddef>
#include <cstdint>
#include <limits>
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
TEST_CASE("WHATWG SSE parser dispatches no event for data-less event blocks and clears stale event type", "[transport][http][sse][F1-N-873]")
{
  SECTION("data-less event block emits nothing and does not poison following endpoint event")
  {
    const std::string onlyEvent = "event: endpoint\n\n";
    REQUIRE(sse::parseEvents(onlyEvent).empty());
    REQUIRE(parseByteByByte(onlyEvent).empty());
    for (std::size_t split = 0; split <= onlyEvent.size(); ++split)
    {
      REQUIRE(parseTwoChunkSplit(onlyEvent, split).empty());
    }

    const std::string input = "event: endpoint\n\nevent: endpoint\ndata: /msg\n\n";
    const std::vector<sse::Event> expected = {makeEvent("/msg", std::nullopt, std::nullopt, "endpoint")};
    const std::vector<sse::Event> whole = sse::parseEvents(input);
    REQUIRE(eventsEqual(whole, expected));
    REQUIRE(eventsEqual(parseByteByByte(input), expected));
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      REQUIRE(eventsEqual(parseTwoChunkSplit(input, split), expected));
    }
  }

  SECTION("data-less event block clears event type buffer before subsequent default event")
  {
    const std::string input = "event: stale\n\ndata: payload\n\n";
    const std::vector<sse::Event> expected = {makeEvent("payload")};
    REQUIRE(eventsEqual(sse::parseEvents(input), expected));
    REQUIRE(eventsEqual(parseByteByByte(input), expected));
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      REQUIRE(eventsEqual(parseTwoChunkSplit(input, split), expected));
    }
  }

  SECTION("data-less event block with id clears event type and emits metadata-only id update")
  {
    const std::string input = "event: endpoint\nid: e1\n\nevent: endpoint\ndata: /msg\n\n";
    const std::vector<sse::Event> expected = {
      makeEvent("", "e1"),
      makeEvent("/msg", std::nullopt, std::nullopt, "endpoint"),
    };
    REQUIRE(eventsEqual(sse::parseEvents(input), expected));
    REQUIRE(eventsEqual(parseByteByByte(input), expected));
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      REQUIRE(eventsEqual(parseTwoChunkSplit(input, split), expected));
    }
  }

  SECTION("empty event field resets event type to default while explicit empty data still dispatches")
  {
    const std::string resetEvent = "event: custom\nevent:\ndata: hello\n\n";
    const std::vector<sse::Event> expectedReset = {makeEvent("hello")};
    REQUIRE(eventsEqual(sse::parseEvents(resetEvent), expectedReset));
    REQUIRE(eventsEqual(parseByteByByte(resetEvent), expectedReset));

    const std::string explicitEmptyData = "event: endpoint\ndata:\n\n";
    const std::vector<sse::Event> expectedEmptyData = {makeEvent("", std::nullopt, std::nullopt, "endpoint")};
    REQUIRE(eventsEqual(sse::parseEvents(explicitEmptyData), expectedEmptyData));
    REQUIRE(eventsEqual(parseByteByByte(explicitEmptyData), expectedEmptyData));
  }
}

TEST_CASE("Bounded EventStreamParser rejects oversized single lines and oversized combined id, event, and data", "[transport][http][sse][F1-N-877]")
{
  static constexpr std::size_t kLimit = 64U;

  SECTION("single-chunk oversized id or event field throws and emits nothing")
  {
    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(parser.feed("id: " + std::string(80U, 'a') + "\n\n"));
      REQUIRE(parser.takeEvents().empty());
    }

    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(parser.feed("event: " + std::string(80U, 'e') + "\n\n"));
      REQUIRE(parser.takeEvents().empty());
    }
  }

  SECTION("combined id plus event plus data exceeding limit throws and emits nothing")
  {
    sse::EventStreamParser parser(kLimit);
    const std::string input = "id: " + std::string(25U, 'i') + "\nevent: " + std::string(25U, 'e') + "\ndata: " + std::string(20U, 'd') + "\n\n";
    REQUIRE_THROWS(parser.feed(input));
    REQUIRE(parser.takeEvents().empty());
  }

  SECTION("oversized single comment line in one chunk, split across chunks, or unterminated throws")
  {
    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(parser.feed(": " + std::string(80U, 'c') + "\n"));
      REQUIRE(parser.takeEvents().empty());
    }

    {
      sse::EventStreamParser parser(kLimit);
      parser.feed(": " + std::string(40U, 'c'));
      REQUIRE_THROWS(parser.feed(std::string(40U, 'c') + "\n"));
      REQUIRE(parser.takeEvents().empty());
    }

    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(parser.feed(": " + std::string(80U, 'c')));
      REQUIRE(parser.takeEvents().empty());
    }
  }

  SECTION("many short keep-alive comments and multiple small events in one chunk above limit succeed")
  {
    sse::EventStreamParser parser(kLimit);
    std::string combined;
    for (int i = 0; i < 20; ++i)
    {
      combined += ": keep-alive\r\n";
    }
    combined += "id: e1\ndata: one\n\nid: e2\ndata: two\n\n";
    REQUIRE(combined.size() > kLimit);

    parser.feed(combined);
    const std::vector<sse::Event> events = parser.takeEvents();
    REQUIRE(eventsEqual(events, {makeEvent("one", "e1"), makeEvent("two", "e2")}));
    REQUIRE(parser.pendingBytes() == 0U);
  }
}

TEST_CASE("Bounded EventStreamParser accepts events at limit - 1 and limit for single-line and multi-line data across LF, CRLF, and every chunk split",
          "[transport][http][sse][F1-P-960]")
{
  static constexpr std::size_t kLimit = 32U;

  auto parseBoundedWholeBody = [](std::string_view input, std::size_t limit) -> std::vector<sse::Event>
  {
    sse::EventStreamParser parser(limit);
    parser.feed(input);
    parser.finishAndFlush();
    return parser.takeEvents();
  };

  auto parseBoundedByteByByte = [](std::string_view input, std::size_t limit) -> std::vector<sse::Event>
  {
    sse::EventStreamParser parser(limit);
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
  };

  auto parseBoundedTwoChunkSplit = [](std::string_view input, std::size_t splitAt, std::size_t limit) -> std::vector<sse::Event>
  {
    sse::EventStreamParser parser(limit);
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
  };

  auto verifyAcceptedAllFramings = [&](std::string_view input, const sse::Event &expected) -> void
  {
    const std::vector<sse::Event> expectedList = {expected};
    REQUIRE(eventsEqual(parseBoundedWholeBody(input, kLimit), expectedList));
    REQUIRE(eventsEqual(parseBoundedByteByByte(input, kLimit), expectedList));
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      CAPTURE(split);
      REQUIRE(eventsEqual(parseBoundedTwoChunkSplit(input, split, kLimit), expectedList));
    }
  };

  SECTION("single-line data at limit - 1 and limit with LF and CRLF")
  {
    for (const std::size_t dataSize : {kLimit - 1U, kLimit})
    {
      const std::string data(dataSize, 'd');
      for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
      {
        for (const std::string_view prefix : {std::string_view("data: "), std::string_view("data:")})
        {
          std::string framed;
          framed.append(prefix);
          framed.append(data);
          framed.append(eol);
          framed.append(eol);
          CAPTURE(dataSize, eol, prefix);
          verifyAcceptedAllFramings(framed, makeEvent(data));
        }
      }
    }
  }

  SECTION("multi-line data at limit - 1 and limit with LF and CRLF")
  {
    for (const std::size_t dataSize : {kLimit - 1U, kLimit})
    {
      // Four lines joined by 3 '\n' bytes: 7 + 1 + 7 + 1 + 7 + 1 + tail == dataSize.
      const std::string partA(7U, 'a');
      const std::string partB(7U, 'b');
      const std::string partC(7U, 'c');
      const std::string partD(dataSize - 24U, 'd');
      const std::string expectedData = partA + "\n" + partB + "\n" + partC + "\n" + partD;
      REQUIRE(expectedData.size() == dataSize);

      for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
      {
        std::string framed;
        framed += "data: " + partA + std::string(eol);
        framed += "data: " + partB + std::string(eol);
        framed += "data: " + partC + std::string(eol);
        framed += "data: " + partD + std::string(eol);
        framed += std::string(eol);
        CAPTURE(dataSize, eol);
        verifyAcceptedAllFramings(framed, makeEvent(expectedData));
      }
    }
  }

  SECTION("id, event, and combined id + event + data at limit - 1 and limit")
  {
    const std::string fullId(kLimit, 'i');
    verifyAcceptedAllFramings("id: " + fullId + "\r\n\r\n", makeEvent("", fullId));

    const std::string fullEvent(kLimit, 'e');
    verifyAcceptedAllFramings("event: " + fullEvent + "\r\ndata:\r\n\r\n", makeEvent("", std::nullopt, std::nullopt, fullEvent));

    for (const std::size_t totalSize : {kLimit - 1U, kLimit})
    {
      const std::string id(8U, 'i');
      const std::string eventName(8U, 'e');
      const std::string data(totalSize - id.size() - eventName.size(), 'd');
      const std::string framed = "id: " + id + "\r\nevent: " + eventName + "\r\ndata: " + data + "\r\n\r\n";
      CAPTURE(totalSize);
      verifyAcceptedAllFramings(framed, makeEvent(data, id, std::nullopt, eventName));
    }
  }

  SECTION("maximum size_t limit saturates line allowance without unsigned overflow")
  {
    sse::EventStreamParser parser(std::numeric_limits<std::size_t>::max());
    parser.feed("data: ok\r\n\r\n");
    const std::vector<sse::Event> events = parser.takeEvents();
    REQUIRE(eventsEqual(events, {makeEvent("ok")}));
  }
}

TEST_CASE("Bounded EventStreamParser rejects events at limit + 1 and endless lines across single-line, multi-line, LF, CRLF, and every chunk split",
          "[transport][http][sse][F1-N-961]")
{
  static constexpr std::size_t kLimit = 32U;

  auto verifyRejectedAllFramings = [](std::string_view input) -> void
  {
    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(
        [&]() -> void
        {
          parser.feed(input);
          parser.finishAndFlush();
        }());
      REQUIRE(parser.takeEvents().empty());
    }
    {
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(
        [&]() -> void
        {
          for (std::size_t index = 0; index < input.size(); ++index)
          {
            parser.feed(input.substr(index, 1));
            REQUIRE(parser.takeEvents().empty());
          }
          parser.finish();
        }());
      REQUIRE(parser.takeEvents().empty());
    }
    for (std::size_t split = 0; split <= input.size(); ++split)
    {
      CAPTURE(split);
      sse::EventStreamParser parser(kLimit);
      REQUIRE_THROWS(
        [&]() -> void
        {
          parser.feed(input.substr(0, split));
          REQUIRE(parser.takeEvents().empty());
          parser.feed(input.substr(split));
          REQUIRE(parser.takeEvents().empty());
          parser.finish();
        }());
      REQUIRE(parser.takeEvents().empty());
    }
  };

  SECTION("single-line data at limit + 1 is rejected for LF and CRLF")
  {
    const std::string data(kLimit + 1U, 'd');
    for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
    {
      for (const std::string_view prefix : {std::string_view("data: "), std::string_view("data:")})
      {
        std::string framed;
        framed.append(prefix);
        framed.append(data);
        framed.append(eol);
        framed.append(eol);
        CAPTURE(eol, prefix);
        verifyRejectedAllFramings(framed);
      }
    }
  }

  SECTION("multi-line data at limit + 1 is rejected for LF and CRLF")
  {
    const std::string partA(7U, 'a');
    const std::string partB(7U, 'b');
    const std::string partC(7U, 'c');
    const std::string partD((kLimit + 1U) - 24U, 'd');
    REQUIRE((partA + "\n" + partB + "\n" + partC + "\n" + partD).size() == kLimit + 1U);

    for (const std::string_view eol : {std::string_view("\n"), std::string_view("\r\n")})
    {
      std::string framed;
      framed += "data: " + partA + std::string(eol);
      framed += "data: " + partB + std::string(eol);
      framed += "data: " + partC + std::string(eol);
      framed += "data: " + partD + std::string(eol);
      framed += std::string(eol);
      CAPTURE(eol);
      verifyRejectedAllFramings(framed);
    }
  }

  SECTION("id, event, and combined id + event + data at limit + 1 are rejected")
  {
    verifyRejectedAllFramings("id: " + std::string(kLimit + 1U, 'i') + "\r\n\r\n");
    verifyRejectedAllFramings("event: " + std::string(kLimit + 1U, 'e') + "\r\ndata:\r\n\r\n");
    verifyRejectedAllFramings("event:" + std::string(kLimit + 1U, 'e') + "\r\ndata:\r\n\r\n");
    verifyRejectedAllFramings("id: " + std::string(8U, 'i') + "\r\nevent: " + std::string(8U, 'e') + "\r\ndata: " + std::string(kLimit - 15U, 'd') + "\r\n\r\n");
  }

  SECTION("endless unterminated lines past field-prefix allowance throw immediately")
  {
    const std::vector<std::string> endlessLines = {
      ": " + std::string(kLimit + 6U, 'c'),
      "data: " + std::string(kLimit + 2U, 'd'),
      "unknown: " + std::string(kLimit, 'u'),
    };
    for (const std::string &line : endlessLines)
    {
      {
        sse::EventStreamParser parser(kLimit);
        REQUIRE_THROWS(parser.feed(line));
        REQUIRE(parser.takeEvents().empty());
      }
      {
        sse::EventStreamParser parser(kLimit);
        const std::size_t half = line.size() / 2U;
        parser.feed(line.substr(0, half));
        REQUIRE_THROWS(parser.feed(line.substr(half)));
        REQUIRE(parser.takeEvents().empty());
      }
    }
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

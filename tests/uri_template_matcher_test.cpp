#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <mcp/server/detail/uri_template_matcher.hpp>

using mcp::server::detail::matchUriTemplate;

TEST_CASE("matchUriTemplate matches single simple variable", "[server][uri_template]")
{
  const auto match = matchUriTemplate("resource://tpl/{id}", "resource://tpl/abc");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("id") == "abc");
}

TEST_CASE("matchUriTemplate matches multiple simple variables", "[server][uri_template]")
{
  const auto match = matchUriTemplate("resource://{tenant}/{entity}", "resource://acme/42");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("tenant") == "acme");
  REQUIRE(match.captures.at("entity") == "42");
}

TEST_CASE("matchUriTemplate rejects segment count mismatch for simple vars", "[server][uri_template]")
{
  const auto match = matchUriTemplate("resource://tpl/{id}", "resource://tpl/x/y");
  REQUIRE_FALSE(match.matched);
}

TEST_CASE("matchUriTemplate rejects literal mismatch", "[server][uri_template]")
{
  const auto match = matchUriTemplate("resource://tpl/{id}", "resource://other/abc");
  REQUIRE_FALSE(match.matched);
}

TEST_CASE("matchUriTemplate supports reserved expansion {+path}", "[server][uri_template]")
{
  const auto match = matchUriTemplate("file:///{+path}", "file:///src/main.cpp");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("path") == "src/main.cpp");
}

TEST_CASE("matchUriTemplate supports {+path} with trailing literal", "[server][uri_template]")
{
  const auto match = matchUriTemplate("res://{+path}/meta", "res://a/b/c/meta");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("path") == "a/b/c");
}

TEST_CASE("matchUriTemplate percent-decodes captures", "[server][uri_template]")
{
  const auto match = matchUriTemplate("resource://docs/{name}", "resource://docs/hello%20world.txt");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("name") == "hello world.txt");
}

TEST_CASE("matchUriTemplate rejects path traversal in captures", "[server][uri_template]")
{
  REQUIRE_FALSE(matchUriTemplate("file:///{+path}", "file:///../etc/passwd").matched);
  REQUIRE_FALSE(matchUriTemplate("file:///{+path}", "file:///foo/../../etc/passwd").matched);
  REQUIRE_FALSE(matchUriTemplate("resource://x/{id}", "resource://x/..").matched);
}

TEST_CASE("matchUriTemplate rejects absolute path captures", "[server][uri_template]")
{
  // After joining, a leading slash in a simple segment is uncommon; {+path} from
  // "file:////etc/passwd" yields segments ["file:", "", "", "", "etc", "passwd"]
  // → path " /etc/passwd" is not formed. Explicit absolute after decode:
  REQUIRE_FALSE(matchUriTemplate("resource://root/{id}", "resource://root/%2Fetc").matched);
}

TEST_CASE("matchUriTemplate rejects empty variable names", "[server][uri_template]")
{
  REQUIRE_FALSE(matchUriTemplate("resource://{}", "resource://x").matched);
  REQUIRE_FALSE(matchUriTemplate("resource://{+}", "resource://x").matched);
}

TEST_CASE("matchUriTemplate handles file scheme empty segments", "[server][uri_template]")
{
  const auto match = matchUriTemplate("file:///{name}", "file:///readme.txt");
  REQUIRE(match.matched);
  REQUIRE(match.captures.at("name") == "readme.txt");
}

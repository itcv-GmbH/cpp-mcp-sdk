// CRD Server Cards: the card model, its validation against the v1 schema
// (schema.ts semantics) and the builder (CRD-01).

#include <cstddef>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <jsoncons/json.hpp>
#include <mcp/ext/server_card/all.hpp>
#include <mcp/lifecycle/session/icon.hpp>
#include <mcp/lifecycle/session/implementation.hpp>

#ifndef MCP_TEST_SERVER_CARD_FIXTURE_DIR
#  error "MCP_TEST_SERVER_CARD_FIXTURE_DIR must point at ext-server-card/examples/ServerCard"
#endif

namespace
{

namespace card = mcp::ext::server_card;
using Json = jsoncons::json;

auto readFixture(std::string_view relativePath) -> std::string
{
  const std::string path = std::string(MCP_TEST_SERVER_CARD_FIXTURE_DIR) + "/" + std::string(relativePath);
  std::ifstream stream(path, std::ios::binary);
  REQUIRE(stream.good());
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

/// The error @p action throws, or std::nullopt when it throws nothing.
auto errorOf(const std::function<void()> &action) -> std::optional<card::ServerCardError>
{
  try
  {
    action();
  }
  catch (const card::ServerCardError &error)
  {
    return error;
  }
  return std::nullopt;
}

auto hasProblemStartingWith(const std::vector<std::string> &problems, std::string_view prefix) -> bool
{
  for (const std::string &problem : problems)
  {
    if (problem.rfind(prefix, 0) == 0)
    {
      return true;
    }
  }
  return false;
}

auto minimalCard() -> Json
{
  Json document = Json::object();
  document["$schema"] = std::string(card::kServerCardSchemaUrl);
  document["name"] = "com.example/weather";
  document["version"] = "1.0.0";
  document["description"] = "Forecasts for any city.";
  return document;
}

auto withMember(Json document, const std::string &key, Json value) -> Json
{
  document[key] = std::move(value);
  return document;
}

auto withRemote(Json remote) -> Json
{
  Json document = minimalCard();
  document["remotes"] = Json::array();
  document["remotes"].push_back(std::move(remote));
  return document;
}

auto remoteJson(std::string type, std::string url) -> Json
{
  Json remote = Json::object();
  remote["type"] = std::move(type);
  remote["url"] = std::move(url);
  return remote;
}

auto utf8Repeat(std::string_view unit, std::size_t count) -> std::string
{
  std::string text;
  for (std::size_t index = 0; index < count; ++index)
  {
    text += unit;
  }
  return text;
}

}  // namespace

TEST_CASE("CRD-01: the upstream valid Server Card fixtures validate and parse into the typed model", "[ext][ext_server_card][CRD-P-010]")
{
  for (const std::string_view file : {"valid/minimal.json", "valid/remote-extensions-info.json", "valid/templated-remote.json"})
  {
    INFO(file);
    const Json document = Json::parse(readFixture(file));
    CHECK(card::ServerCard::validate(document).empty());
    const card::ServerCard parsed = card::ServerCard::fromJson(document);
    CHECK(parsed.toJson() == document);
  }

  const card::ServerCard minimal = card::ServerCard::parse(readFixture("valid/minimal.json"));
  CHECK(minimal.name() == "example-org/minimal");
  CHECK(minimal.version() == "1.0.0");
  CHECK(minimal.description() == "Smallest valid Server Card.");
  CHECK_FALSE(minimal.title().has_value());
  CHECK(minimal.remotes().empty());

  const card::ServerCard withInfo = card::ServerCard::parse(readFixture("valid/remote-extensions-info.json"));
  REQUIRE(withInfo.remotes().size() == 1);
  const card::Remote &remote = withInfo.remotes().front();
  CHECK(remote.type == card::RemoteType::kStreamableHttp);
  CHECK(remote.url == "https://mcp.example.com/mcp");
  CHECK(remote.supportedProtocolVersions == std::optional<std::vector<std::string>>({"2026-07-28"}));
  REQUIRE(remote.extensionsInfo.has_value());
  const Json &events = remote.extensionsInfo->at("io.modelcontextprotocol/events");
  CHECK(events["webhooks"]["signingKeys"]["keys"][0]["kty"].as<std::string>() == "OKP");
  CHECK(events["webhooks"]["egressIpRanges"].size() == 2);

  const card::ServerCard templated = card::ServerCard::parse(readFixture("valid/templated-remote.json"));
  CHECK(templated.title() == std::optional<std::string>("Example Remote Server"));
  CHECK(templated.websiteUrl() == std::optional<std::string>("https://example.com"));
  REQUIRE(templated.remotes().size() == 1);
  const card::Remote &templatedRemote = templated.remotes().front();
  CHECK(templatedRemote.url == "https://{tenant}.example.com/mcp");
  REQUIRE(templatedRemote.headers.has_value());
  REQUIRE(templatedRemote.headers->size() == 1);
  const card::KeyValueInput &authorization = templatedRemote.headers->front();
  CHECK(authorization.name == "Authorization");
  CHECK(authorization.isSecret == std::optional<bool>(true));
  CHECK(authorization.value == std::optional<std::string>("Bearer {token}"));
  REQUIRE(authorization.variables.has_value());
  CHECK(authorization.variables->at("token").isRequired == std::optional<bool>(true));
  REQUIRE(templatedRemote.variables.has_value());
  CHECK(templatedRemote.variables->at("tenant").defaultValue == std::optional<std::string>("default"));
}

TEST_CASE("CRD-01: the upstream invalid Server Card fixtures are rejected at construction", "[ext][ext_server_card][CRD-N-010]")
{
  struct Fixture
  {
    std::string_view file;
    std::string_view problem;
  };

  const std::vector<Fixture> fixtures = {
    {"invalid/bad-name-pattern.json", "name: must match"},
    {"invalid/date-versioned-schema.json", "$schema: must be"},
    {"invalid/missing-name.json", "name: is required"},
    {"invalid/missing-schema.json", "$schema: is required"},
    {"invalid/non-object-extension-info.json", "remotes[0].extensionsInfo[\"io.modelcontextprotocol/tasks\"]: must be an object"},
    {"invalid/wrong-schema-name.json", "$schema: must be"},
  };

  for (const Fixture &fixture : fixtures)
  {
    INFO(fixture.file);
    const std::string text = readFixture(fixture.file);
    CHECK(hasProblemStartingWith(card::ServerCard::validate(Json::parse(text)), fixture.problem));

    const std::optional<card::ServerCardError> error = errorOf([&text]() -> void { (void)card::ServerCard::parse(text); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidDocument);
    CHECK(hasProblemStartingWith(error->problems(), fixture.problem));
  }
}

TEST_CASE("CRD-01: boundary lengths, patterns and schema.ts JSON values are accepted", "[ext][ext_server_card][CRD-P-012]")
{
  const std::vector<std::pair<std::string, Json>> accepted = {
    {"name of 3 characters", withMember(minimalCard(), "name", Json("a/b"))},
    {"name of 200 characters", withMember(minimalCard(), "name", Json(std::string(98, 'a') + "/" + std::string(101, 'b')))},
    {"name with every allowed character", withMember(minimalCard(), "name", Json("Example.Org-1/server_name.v2-x"))},
    {"description of 1 character", withMember(minimalCard(), "description", Json("x"))},
    {"description of 100 characters", withMember(minimalCard(), "description", Json(std::string(100, 'd')))},
    {"description of 100 two-byte characters", withMember(minimalCard(), "description", Json(utf8Repeat("\xC3\xA9", 100)))},
    {"title of 1 character", withMember(minimalCard(), "title", Json("T"))},
    {"title of 100 characters", withMember(minimalCard(), "title", Json(std::string(100, 't')))},
    {"version of 255 characters", withMember(minimalCard(), "version", Json("1.0.0-" + std::string(249, 'a')))},
    {"prerelease version", withMember(minimalCard(), "version", Json("2.1.0-alpha"))},
    {"build metadata version", withMember(minimalCard(), "version", Json("1.0.0+build.x"))},
    {"non-semantic version", withMember(minimalCard(), "version", Json("2024.10.01"))},
    {"template-led remote URL", withRemote(remoteJson("streamable-http", "{base_url}/mcp"))},
    {"sse remote", withRemote(remoteJson("sse", "https://mcp.example.com/sse"))},
    {"clean repository subfolder",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"https://github.com/example/weather","source":"github","subfolder":"servers/weather"})"))},
    {"data URI icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/png;base64,iVBORw0KGgo=","theme":"dark","sizes":["48x48"]}])"))},
  };

  for (const auto &entry : accepted)
  {
    INFO(entry.first);
    const Json &document = entry.second;
    CHECK(card::ServerCard::validate(document).empty());
    CHECK_FALSE(errorOf([&document]() -> void { (void)card::ServerCard::fromJson(document); }).has_value());
  }

  // schema.json's JSONValue rejects fractional numbers and null; schema.ts
  // (the source of truth) allows them.
  Json remote = remoteJson("streamable-http", "https://mcp.example.com/mcp");
  remote["extensionsInfo"] = Json::parse(R"({"com.example/ext":{"ratio":0.5,"unset":null,"list":[1.25,null,true]}})");
  Json document = withRemote(remote);
  document["_meta"] = Json::parse(R"({"com.example/score":0.75,"com.example/nothing":null})");
  document["x-vendor-extra"] = 7;
  const card::ServerCard parsed = card::ServerCard::fromJson(document);
  CHECK(parsed.remotes().front().extensionsInfo->at("com.example/ext")["ratio"].as<double>() == 0.5);
  CHECK(parsed.remotes().front().extensionsInfo->at("com.example/ext")["unset"].is_null());
  CHECK((*parsed.meta())["com.example/nothing"].is_null());
  // Unknown members are kept.
  CHECK(parsed.toJson()["x-vendor-extra"].as<int>() == 7);
}

TEST_CASE("CRD-01: cards outside the schema's lengths, patterns and types are rejected", "[ext][ext_server_card][CRD-N-011]")
{
  struct Rejected
  {
    std::string label;
    Json document;
    std::string problem;
  };

  const std::vector<Rejected> rejected = {
    {"name of 2 characters", withMember(minimalCard(), "name", Json("a/")), "name:"},
    {"name of 201 characters", withMember(minimalCard(), "name", Json(std::string(100, 'a') + "/" + std::string(100, 'b'))), "name: length"},
    {"name without a slash", withMember(minimalCard(), "name", Json("weather")), "name: must match"},
    {"name with two slashes", withMember(minimalCard(), "name", Json("com.example/weather/v2")), "name: must match"},
    {"name with a space", withMember(minimalCard(), "name", Json("com example/weather")), "name: must match"},
    {"name with an underscore in the namespace", withMember(minimalCard(), "name", Json("com_example/weather")), "name: must match"},
    {"name that is not a string", withMember(minimalCard(), "name", Json(42)), "name: must be a string"},
    {"empty description", withMember(minimalCard(), "description", Json("")), "description: length"},
    {"description of 101 characters", withMember(minimalCard(), "description", Json(std::string(101, 'd'))), "description: length"},
    {"missing description",
     []
     {
       Json document = minimalCard();
       document.erase("description");
       return document;
     }(),
     "description: is required"},
    {"missing version",
     []
     {
       Json document = minimalCard();
       document.erase("version");
       return document;
     }(),
     "version: is required"},
    {"empty title", withMember(minimalCard(), "title", Json("")), "title: length"},
    {"title of 101 characters", withMember(minimalCard(), "title", Json(std::string(101, 't'))), "title: length"},
    {"version of 256 characters", withMember(minimalCard(), "version", Json("1.0.0-" + std::string(250, 'a'))), "version: length"},
    {"caret range", withMember(minimalCard(), "version", Json("^1.2.3")), "version: must be a single version"},
    {"tilde range", withMember(minimalCard(), "version", Json("~1.2.3")), "version: must be a single version"},
    {"comparison range", withMember(minimalCard(), "version", Json(">=1.2.3")), "version: must be a single version"},
    {"x range", withMember(minimalCard(), "version", Json("1.x")), "version: must be a single version"},
    {"wildcard range", withMember(minimalCard(), "version", Json("1.*")), "version: must be a single version"},
    {"upper-case X range", withMember(minimalCard(), "version", Json("1.2.X")), "version: must be a single version"},
    {"hyphen range", withMember(minimalCard(), "version", Json("1.0.0 - 2.0.0")), "version: must be a single version"},
    {"websiteUrl without a scheme", withMember(minimalCard(), "websiteUrl", Json("example.com")), "websiteUrl: must be an absolute URI"},
    {"remote with an ftp URL", withRemote(remoteJson("streamable-http", "ftp://mcp.example.com/mcp")), "remotes[0].url:"},
    {"remote URL with whitespace", withRemote(remoteJson("streamable-http", "https://mcp.example.com/m cp")), "remotes[0].url:"},
    {"remote URL with a bad template name", withRemote(remoteJson("streamable-http", "{1base}/mcp")), "remotes[0].url:"},
    {"remote URL without a scheme", withRemote(remoteJson("streamable-http", "mcp.example.com/mcp")), "remotes[0].url:"},
    {"unknown remote type", withRemote(remoteJson("websocket", "https://mcp.example.com/mcp")), "remotes[0].type:"},
    {"remote without url", withRemote(Json::parse(R"({"type":"streamable-http"})")), "remotes[0].url: is required"},
    {"extensionsInfo key without a prefix",
     withRemote(Json::parse(R"({"type":"streamable-http","url":"https://mcp.example.com/mcp","extensionsInfo":{"events":{}}})")),
     "remotes[0].extensionsInfo[\"events\"]: key"},
    {"header without a name",
     withRemote(Json::parse(R"({"type":"sse","url":"https://mcp.example.com/sse","headers":[{"value":"x"}]})")),
     "remotes[0].headers[0].name: is required"},
    {"input with an unknown format",
     withRemote(Json::parse(R"({"type":"sse","url":"https://{h}/sse","variables":{"h":{"format":"hostname"}}})")),
     "remotes[0].variables[\"h\"].format:"},
    {"input with a non-boolean isSecret",
     withRemote(Json::parse(R"({"type":"sse","url":"https://{h}/sse","variables":{"h":{"isSecret":"yes"}}})")),
     "remotes[0].variables[\"h\"].isSecret:"},
    {"repository subfolder escaping the root",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"https://github.com/example/weather","source":"github","subfolder":"../up"})")),
     "repository.subfolder:"},
    {"absolute repository subfolder",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"https://github.com/example/weather","source":"github","subfolder":"/abs"})")),
     "repository.subfolder:"},
    {"repository without source", withMember(minimalCard(), "repository", Json::parse(R"({"url":"https://github.com/example/weather"})")), "repository.source: is required"},
    {"icon with an unknown theme", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"https://example.com/i.png","theme":"blue"}])")), "icons[0].theme:"},
    {"icon without src", withMember(minimalCard(), "icons", Json::parse(R"([{"mimeType":"image/png"}])")), "icons[0].src: is required"},
    {"_meta that is not an object", withMember(minimalCard(), "_meta", Json(1)), "_meta: must be an object"},
    {"card that is an array", Json::array(), "$: a Server Card must be a JSON object"},
  };

  for (const Rejected &entry : rejected)
  {
    INFO(entry.label);
    CHECK(hasProblemStartingWith(card::ServerCard::validate(entry.document), entry.problem));
    const std::optional<card::ServerCardError> error = errorOf([&entry]() -> void { (void)card::ServerCard::fromJson(entry.document); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidDocument);
  }

  const std::optional<card::ServerCardError> malformed = errorOf([]() -> void { (void)card::ServerCard::parse("{\"name\":"); });
  REQUIRE(malformed.has_value());
  CHECK(malformed->code() == card::ServerCardErrorCode::kInvalidDocument);
}

TEST_CASE("CRD-01: the builder turns the server identity into a valid card", "[ext][ext_server_card][CRD-P-011]")
{
  const mcp::lifecycle::session::Implementation identity("com.example/weather",
                                                         "1.2.0",
                                                         std::string("Weather"),
                                                         std::string("Forecasts for any city."),
                                                         std::string("https://example.com/weather"),
                                                         std::vector<mcp::lifecycle::session::Icon> {mcp::lifecycle::session::Icon(
                                                           "https://example.com/weather.png", std::string("image/png"), std::vector<std::string> {"48x48"}, std::string("light"))});

  card::Remote remote;
  remote.url = "https://mcp.example.com/mcp";
  remote.supportedProtocolVersions = std::vector<std::string> {"2026-07-28"};
  remote.extensionsInfo = std::map<std::string, Json> {{"com.example/ext", Json::parse(R"({"ratio":0.5})")}};
  card::KeyValueInput header;
  header.name = "X-Region";
  header.choices = std::vector<std::string> {"eu", "us"};
  header.defaultValue = "eu";
  remote.headers = std::vector<card::KeyValueInput> {header};

  const card::ServerCard built = card::ServerCardBuilder(identity)
                                   .repository(card::Repository {"https://github.com/example/weather", "github", std::string("servers/weather"), std::nullopt})
                                   .remote(remote)
                                   .meta(Json::parse(R"({"com.example/tier":"free"})"))
                                   .build();

  CHECK(built.toJson()["$schema"].as<std::string>() == card::kServerCardSchemaUrl);
  CHECK(built.name() == identity.name());
  CHECK(built.version() == identity.version());
  CHECK(built.title() == identity.title());
  CHECK(built.description() == *identity.description());
  CHECK(built.websiteUrl() == identity.websiteUrl());
  REQUIRE(built.icons().size() == 1);
  CHECK(built.icons().front().src() == "https://example.com/weather.png");
  CHECK(built.icons().front().theme() == std::optional<std::string>("light"));
  REQUIRE(built.repository().has_value());
  CHECK(built.repository()->subfolder == std::optional<std::string>("servers/weather"));
  REQUIRE(built.remotes().size() == 1);
  CHECK(built.remotes().front().headers->front().defaultValue == std::optional<std::string>("eu"));
  CHECK(built.toJson()["remotes"][0]["headers"][0]["default"].as<std::string>() == "eu");
  CHECK(built.toJson()["_meta"]["com.example/tier"].as<std::string>() == "free");

  // The document re-parses to the same card.
  CHECK(card::ServerCard::parse(built.serialize()).toJson() == built.toJson());
  // Built from the identity, it contradicts nothing that identity reports.
  CHECK(built.contradictions(identity, {"2026-07-28"}).empty());

  const card::ServerCard explicitCard = card::ServerCardBuilder("com.example/explicit", "0.1.0", "Built without an identity.").build();
  CHECK(explicitCard.name() == "com.example/explicit");
  CHECK_FALSE(explicitCard.title().has_value());
}

TEST_CASE("CRD-01: the builder refuses an identity or option that makes the card invalid", "[ext][ext_server_card][CRD-N-012]")
{
  const mcp::lifecycle::session::Implementation noDescription("com.example/weather", "1.2.0");
  const std::optional<card::ServerCardError> missing = errorOf([&noDescription]() -> void { (void)card::ServerCardBuilder(noDescription).build(); });
  REQUIRE(missing.has_value());
  CHECK(missing->code() == card::ServerCardErrorCode::kInvalidDocument);
  CHECK(hasProblemStartingWith(missing->problems(), "description: is required"));

  const mcp::lifecycle::session::Implementation plainName("weather-server", "1.2.0", std::nullopt, std::string("Forecasts."));
  const std::optional<card::ServerCardError> badName = errorOf([&plainName]() -> void { (void)card::ServerCardBuilder(plainName).build(); });
  REQUIRE(badName.has_value());
  CHECK(hasProblemStartingWith(badName->problems(), "name: must match"));
  // An explicit reverse-DNS name repairs it.
  CHECK(card::ServerCardBuilder(plainName).name("com.example/weather").build().name() == "com.example/weather");

  const std::optional<card::ServerCardError> range = errorOf([]() -> void { (void)card::ServerCardBuilder("com.example/weather", "^1.0.0", "Forecasts.").build(); });
  REQUIRE(range.has_value());
  CHECK(hasProblemStartingWith(range->problems(), "version: must be a single version"));

  card::Remote bare;
  bare.url = "mcp.example.com/mcp";
  const std::optional<card::ServerCardError> badRemote =
    errorOf([&bare]() -> void { (void)card::ServerCardBuilder("com.example/weather", "1.0.0", "Forecasts.").remote(bare).build(); });
  REQUIRE(badRemote.has_value());
  CHECK(hasProblemStartingWith(badRemote->problems(), "remotes[0].url:"));

  const std::optional<card::ServerCardError> emptyTitle = errorOf([]() -> void { (void)card::ServerCardBuilder("com.example/weather", "1.0.0", "Forecasts.").title("").build(); });
  REQUIRE(emptyTitle.has_value());
  CHECK(hasProblemStartingWith(emptyTitle->problems(), "title: length"));
}

namespace
{

/// A card with one remote that declares a single header named @p name.
auto withHeaderNamed(const std::string &name) -> Json
{
  Json header = Json::object();
  header["name"] = name;
  header["value"] = "1";
  Json remote = remoteJson("streamable-http", "https://mcp.example.com/mcp");
  remote["headers"] = Json::array();
  remote["headers"].push_back(std::move(header));
  return withRemote(std::move(remote));
}

auto remoteWithHeaderNamed(const std::string &name) -> card::Remote
{
  card::KeyValueInput header;
  header.name = name;
  header.value = "1";
  card::Remote remote;
  remote.url = "https://mcp.example.com/mcp";
  remote.headers = std::vector<card::KeyValueInput> {header};
  return remote;
}

}  // namespace

TEST_CASE("CRD-01: header names made of RFC 9110 token characters are accepted", "[ext][ext_server_card][CRD-P-013]")
{
  for (const std::string name : {"X-Api-Key", "authorization", "X_Tenant.v2", "!#$%&'*+-.^_`|~09AZaz"})
  {
    INFO(name);
    const Json document = withHeaderNamed(name);
    CHECK(card::ServerCard::validate(document).empty());
    const card::ServerCard parsed = card::ServerCard::fromJson(document);
    REQUIRE(parsed.remotes().front().headers.has_value());
    CHECK(parsed.remotes().front().headers->front().name == name);

    const card::ServerCard built = card::ServerCardBuilder("com.example/weather", "1.0.0", "Forecasts.").remote(remoteWithHeaderNamed(name)).build();
    CHECK(built.toJson()["remotes"][0]["headers"][0]["name"].as<std::string>() == name);
  }
}

TEST_CASE("CRD-01: header names that are not RFC 9110 tokens are rejected at construction", "[ext][ext_server_card][CRD-N-013]")
{
  // RFC 9110 section 5.1: field-name = token; token = 1*tchar.
  for (const std::string name : {"X-A\r\nInjected: 1", "", "X Api Key", ":authority", "X-A:", "X-\"quoted\"", "X-(comment)", "X-Caf\xC3\xA9", "X-A\x7F", "X-A\tB"})
  {
    INFO(name);
    const Json document = withHeaderNamed(name);
    CHECK(hasProblemStartingWith(card::ServerCard::validate(document), "remotes[0].headers[0].name: must be an HTTP field name"));

    const std::optional<card::ServerCardError> parsed = errorOf([&document]() -> void { (void)card::ServerCard::fromJson(document); });
    REQUIRE(parsed.has_value());
    CHECK(parsed->code() == card::ServerCardErrorCode::kInvalidDocument);
    // The refusal never repeats the offending name.
    CHECK(std::string(parsed->what()).find("Injected") == std::string::npos);

    std::string text;
    document.dump(text);
    CHECK_THROWS_AS(card::ServerCard::parse(text), card::ServerCardError);

    const card::Remote remote = remoteWithHeaderNamed(name);
    const std::optional<card::ServerCardError> built =
      errorOf([&remote]() -> void { (void)card::ServerCardBuilder("com.example/weather", "1.0.0", "Forecasts.").remote(remote).build(); });
    REQUIRE(built.has_value());
    CHECK(built->code() == card::ServerCardErrorCode::kInvalidDocument);
    CHECK(hasProblemStartingWith(built->problems(), "remotes[0].headers[0].name: must be an HTTP field name"));
  }
}

TEST_CASE("CRD-01: ServerCard::parse accepts cards within the document byte and JSON nesting depth limits", "[ext][ext_server_card][CRD-P-582]")
{
  // Root object (1) + _meta (2) + 62 nested arrays = exact max nesting depth (64).
  const auto exactNestedArrays = static_cast<std::size_t>(card::kMaxServerCardJsonNestingDepth - 2);
  std::string nested(exactNestedArrays, '[');
  nested += '1';
  nested.append(exactNestedArrays, ']');
  const std::string cardJson = std::string(R"({"$schema":")") + std::string(card::kServerCardSchemaUrl)
    + R"(","name":"com.example/weather","version":"1.0.0","description":"Forecasts for any city.","_meta":{"com.example/deep":)" + nested + R"(}})";
  const card::ServerCard parsed = card::ServerCard::parse(cardJson);
  REQUIRE(parsed.meta().has_value());
  CHECK(parsed.meta()->contains("com.example/deep"));

  const std::vector<std::pair<std::string, Json>> allowedUris = {
    {"https websiteUrl", withMember(minimalCard(), "websiteUrl", Json("https://example.com/docs"))},
    {"http websiteUrl", withMember(minimalCard(), "websiteUrl", Json("http://example.com/docs"))},
    {"https repository.url", withMember(minimalCard(), "repository", Json::parse(R"({"url":"https://github.com/example/weather","source":"github"})"))},
    {"http repository.url", withMember(minimalCard(), "repository", Json::parse(R"({"url":"http://git.example.com/weather","source":"git"})"))},
    {"https icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"https://example.com/icon.png"}])"))},
    {"http icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"http://example.com/icon.png"}])"))},
    {"base64 png data icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/png;base64,iVBORw0KGgo="}])"))},
    {"base64 svg data icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/svg+xml;base64,PHN2Zz48L3N2Zz4="}])"))},
  };
  for (const auto &entry : allowedUris)
  {
    INFO(entry.first);
    CHECK(card::ServerCard::validate(entry.second).empty());
    const card::ServerCard valid = card::ServerCard::fromJson(entry.second);
    CHECK(valid.name() == "com.example/weather");
  }
}

TEST_CASE("CRD-01: ServerCard::parse refuses documents exceeding the standalone byte limit or JSON nesting depth limit", "[ext][ext_server_card][CRD-N-582]")
{
  const std::string base = card::ServerCardBuilder("com.example/weather", "1.0.0", "Forecasts.").build().serialize();
  REQUIRE(base.size() < card::kMaxServerCardDocumentBytes);
  const std::size_t padLength = (card::kMaxServerCardDocumentBytes - base.size()) + 1;
  const std::string oversized = base + std::string(padLength, ' ');
  REQUIRE(oversized.size() == card::kMaxServerCardDocumentBytes + 1);

  const std::optional<card::ServerCardError> tooLarge = errorOf([&oversized]() -> void { (void)card::ServerCard::parse(oversized); });
  REQUIRE(tooLarge.has_value());
  CHECK(tooLarge->code() == card::ServerCardErrorCode::kInvalidDocument);

  const auto excessiveDepth = static_cast<std::size_t>(card::kMaxServerCardJsonNestingDepth + 1);
  std::string deepArray(excessiveDepth, '[');
  deepArray += '0';
  deepArray.append(excessiveDepth, ']');
  const std::string deepCard = std::string(R"({"$schema":")") + std::string(card::kServerCardSchemaUrl)
    + R"(","name":"com.example/weather","version":"1.0.0","description":"Forecasts.","_meta":{"com.example/deep":)" + deepArray + R"(}})";

  const std::optional<card::ServerCardError> tooDeepCard = errorOf([&deepCard]() -> void { (void)card::ServerCard::parse(deepCard); });
  REQUIRE(tooDeepCard.has_value());
  CHECK(tooDeepCard->code() == card::ServerCardErrorCode::kInvalidDocument);

  const std::optional<card::ServerCardError> tooDeepRaw = errorOf([&deepArray]() -> void { (void)card::ServerCard::parse(deepArray); });
  REQUIRE(tooDeepRaw.has_value());
  CHECK(tooDeepRaw->code() == card::ServerCardErrorCode::kInvalidDocument);
}

TEST_CASE("CRD-01: websiteUrl, repository.url and icons[].src refuse disallowed URI schemes", "[ext][ext_server_card][CRD-N-583]")
{
  struct Disallowed
  {
    std::string label;
    Json document;
    std::string prefix;
  };

  const std::vector<Disallowed> cases = {
    {"javascript websiteUrl", withMember(minimalCard(), "websiteUrl", Json("javascript:alert(1)")), "websiteUrl: must be an absolute URI"},
    {"file websiteUrl", withMember(minimalCard(), "websiteUrl", Json("file:///etc/passwd")), "websiteUrl: must be an absolute URI"},
    {"data websiteUrl", withMember(minimalCard(), "websiteUrl", Json("data:text/html,<h1>x</h1>")), "websiteUrl: must be an absolute URI"},
    {"ftp websiteUrl", withMember(minimalCard(), "websiteUrl", Json("ftp://example.com/")), "websiteUrl: must be an absolute URI"},
    {"vbscript websiteUrl", withMember(minimalCard(), "websiteUrl", Json("vbscript:msgbox(1)")), "websiteUrl: must be an absolute URI"},
    {"javascript repository.url",
     withMember(minimalCard(), "repository", Json::parse(R"json({"url":"javascript:alert(1)","source":"github"})json")),
     "repository.url: must be an absolute URI"},
    {"file repository.url", withMember(minimalCard(), "repository", Json::parse(R"({"url":"file:///srv/repo","source":"git"})")), "repository.url: must be an absolute URI"},
    {"data repository.url",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"data:text/plain;base64,QQ==","source":"git"})")),
     "repository.url: must be an absolute URI"},
    {"ftp repository.url",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"ftp://example.com/repo.git","source":"git"})")),
     "repository.url: must be an absolute URI"},
    {"ssh repository.url",
     withMember(minimalCard(), "repository", Json::parse(R"({"url":"ssh://git@example.com/repo.git","source":"git"})")),
     "repository.url: must be an absolute URI"},
    {"javascript icon", withMember(minimalCard(), "icons", Json::parse(R"json([{"src":"javascript:alert(1)"}])json")), "icons[0].src: must be an absolute URI"},
    {"file icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"file:///etc/passwd"}])")), "icons[0].src: must be an absolute URI"},
    {"ftp icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"ftp://example.com/icon.png"}])")), "icons[0].src: must be an absolute URI"},
    {"data html icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:text/html;base64,PHNjcmlwdD4="}])")), "icons[0].src: must be an absolute URI"},
    {"data js icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:application/javascript;base64,YWxlcnQoMSk="}])")), "icons[0].src: must be an absolute URI"},
    {"non-base64 data image icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/png,raw-not-base64"}])")), "icons[0].src: must be an absolute URI"},
    {"empty base64 data image icon", withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/png;base64,"}])")), "icons[0].src: must be an absolute URI"},
    {"malformed base64 data image icon",
     withMember(minimalCard(), "icons", Json::parse(R"([{"src":"data:image/png;base64,not!valid"}])")),
     "icons[0].src: must be an absolute URI"},
  };

  for (const Disallowed &entry : cases)
  {
    INFO(entry.label);
    CHECK(hasProblemStartingWith(card::ServerCard::validate(entry.document), entry.prefix));
    const std::optional<card::ServerCardError> error = errorOf([&entry]() -> void { (void)card::ServerCard::fromJson(entry.document); });
    REQUIRE(error.has_value());
    CHECK(error->code() == card::ServerCardErrorCode::kInvalidDocument);
  }
}

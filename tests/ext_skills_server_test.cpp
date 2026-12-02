// SKL Skills extension, server side (rows SKL-01 to SKL-08): advertisement,
// skills/list, skills/get, the Skill entry, resource mapping, directory
// reads, registration from disk and memory, and legacy sessions. Every
// 2026-07-28 result is validated against the vendored ext-skills schema.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <jsoncons/json.hpp>
#include <mcp/ext/skills/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/lifecycle/session/tools_capability.hpp>
#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;
namespace skills = mcp::ext::skills;
namespace fs = std::filesystem;

constexpr std::string_view kSkillsId = "io.modelcontextprotocol/skills";
constexpr std::int32_t kMethodNotFound = -32601;
constexpr std::int32_t kInvalidParams = -32602;
constexpr std::int32_t kInternalError = -32603;

const std::string kPdfSkillMarkdown =
  "---\nname: pdf-processing\ndescription: Extract, fill, and assemble PDF documents\n---\n\n# PDF processing\n\nChoose the matching template from `templates/`.\n";
const std::string kGitSkillMarkdown = "---\nname: git-workflow\ndescription: Follow this team's Git conventions for branching and commits\n---\n\n# Git workflow\n";
const std::string kRefundsSkillMarkdown =
  "---\nname: refunds\ndescription: Process customer refund requests per company policy\nlicense: Apache-2.0\nmetadata:\n  owner: billing\n---\n\n# Refunds\n";
const std::string kBinaryAsset("\x89PNG\x00\xFF\xFE", 7);

auto fixtureFiles() -> std::vector<skills::SkillFile>
{
  return {
    {"git-workflow/SKILL.md", kGitSkillMarkdown},
    {"git-workflow/references/REVIEW.md", "# Review\n\nTwo approvals.\n"},
    {"acme/billing/refunds/SKILL.md", kRefundsSkillMarkdown},
    {"acme/billing/refunds/examples/email.md", "Dear customer,\n"},
    {"acme/billing/refunds/assets/logo.bin", kBinaryAsset},
    {"pdf-processing/SKILL.md", kPdfSkillMarkdown},
    {"pdf-processing/templates/invoice.md", "# Invoice\n\nCustomer:\nAmount:\n"},
    {"pdf-processing/templates/purchase-order.md", "# Purchase order\n\nSupplier:\nItems:\n"},
    {"pdf-processing/templates/regional/eu.md", "# EU\n"},
    {"README.md", "Not part of any skill.\n"},
  };
}

auto fixtureCatalog() -> skills::SkillCatalog
{
  skills::SkillCatalog catalog;
  catalog.addFiles(fixtureFiles());
  return catalog;
}

auto serverConfiguration() -> mcp::server::ServerConfiguration
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("skills-test-server", "1.0.0");
  return configuration;
}

auto makeServer(const skills::SkillsServer &skillsServer) -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration = serverConfiguration();
  skillsServer.declare(configuration.capabilities);
  auto server = mcp::server::Server::create(std::move(configuration));
  skillsServer.attach(*server);
  return server;
}

auto makeServer(skills::SkillsServerOptions options = {}) -> std::shared_ptr<mcp::server::Server>
{
  return makeServer(skills::SkillsServer(fixtureCatalog(), std::move(options)));
}

auto modernRequest(std::int64_t id, std::string_view method, JsonValue params = JsonValue::object()) -> mcp::jsonrpc::Request
{
  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaClientInfoKey)] = JsonValue::parse(R"({"name": "skills-test-client", "version": "1.0.0"})");
  params["_meta"] = std::move(meta);

  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = std::move(params);
  return request;
}

auto legacyRequest(std::int64_t id, std::string_view method, JsonValue params = JsonValue::object()) -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::string(method);
  request.params = std::move(params);
  return request;
}

auto call(mcp::server::Server &server, const mcp::jsonrpc::Request &request) -> mcp::jsonrpc::Response
{
  return server.handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
}

auto resultOf(const mcp::jsonrpc::Response &response) -> JsonValue
{
  if (std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response))
  {
    FAIL("unexpected error response: " << std::get<mcp::jsonrpc::ErrorResponse>(response).error.message);
  }
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result;
}

auto errorCodeOf(const mcp::jsonrpc::Response &response) -> std::optional<std::int32_t>
{
  if (!std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response))
  {
    return std::nullopt;
  }
  return std::get<mcp::jsonrpc::ErrorResponse>(response).error.code;
}

auto uriParams(std::string_view uri) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["uri"] = std::string(uri);
  return params;
}

auto cursorParams(std::string_view cursor) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["cursor"] = std::string(cursor);
  return params;
}

auto skillsSchema() -> const JsonValue &
{
  static const JsonValue schema = []() -> JsonValue
  {
    std::ifstream stream(MCP_TEST_SKILLS_SCHEMA_PATH);
    REQUIRE(stream.good());
    return JsonValue::parse(stream);
  }();
  return schema;
}

/// Validates @p instance against `#/$defs/<definition>` of the vendored schema.
auto requireSchemaValid(std::string_view definition, const JsonValue &instance) -> void
{
  JsonValue schema = skillsSchema();
  schema["$ref"] = "#/$defs/" + std::string(definition);
  const mcp::schema::ValidationResult result = mcp::schema::Validator::validateInstanceAgainstSchema(schema, instance);
  INFO(definition << ": " << mcp::schema::formatDiagnostics(result) << "\n" << instance.to_string());
  REQUIRE(result.valid);
}

auto discoverCapabilities(mcp::server::Server &server) -> JsonValue
{
  return resultOf(call(server, modernRequest(900, "server/discover")))["capabilities"];
}

auto initializeLegacy(mcp::server::Server &server) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = JsonValue::object();
  params["clientInfo"] = JsonValue::parse(R"({"name": "legacy-client", "version": "1.0.0"})");
  const JsonValue result = resultOf(call(server, legacyRequest(1, "initialize", std::move(params))));

  mcp::jsonrpc::Notification initialized;
  initialized.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initialized);
  return result;
}

/// The bytes a resources/read result carries for its first content.
auto servedBytes(const JsonValue &readResult) -> std::string
{
  const JsonValue &content = readResult["contents"][0];
  if (content.contains("text"))
  {
    return content["text"].as<std::string>();
  }
  const std::string blob = content["blob"].as<std::string>();
  std::vector<std::uint8_t> bytes;
  static_cast<void>(jsoncons::base64_to_bytes(blob.begin(), blob.end(), bytes));
  return {bytes.begin(), bytes.end()};
}

auto listAllModern(mcp::server::Server &server) -> std::vector<JsonValue>
{
  std::vector<JsonValue> pages;
  std::optional<std::string> cursor;
  std::int64_t id = 100;
  do
  {
    const JsonValue result = resultOf(call(server, modernRequest(id++, "skills/list", cursor.has_value() ? cursorParams(*cursor) : JsonValue::object())));
    requireSchemaValid("ListSkillsResult", result);
    pages.push_back(result);
    cursor = result.contains("nextCursor") ? std::optional<std::string>(result["nextCursor"].as<std::string>()) : std::nullopt;
  } while (cursor.has_value() && pages.size() < 50);
  return pages;
}

/// A temporary directory removed with its content on scope exit.
class TemporaryDirectory
{
public:
  TemporaryDirectory()
  {
    std::random_device device;
    path_ = fs::temp_directory_path() / ("mcp-skills-test-" + std::to_string(device()) + "-" + std::to_string(device()));
    fs::create_directories(path_);
  }

  ~TemporaryDirectory()
  {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  TemporaryDirectory(const TemporaryDirectory &) = delete;
  auto operator=(const TemporaryDirectory &) -> TemporaryDirectory & = delete;
  TemporaryDirectory(TemporaryDirectory &&) = delete;
  auto operator=(TemporaryDirectory &&) -> TemporaryDirectory & = delete;

  [[nodiscard]] auto path() const -> const fs::path & { return path_; }

  auto write(const std::string &relative, const std::string &content) const -> void
  {
    const fs::path file = path_ / fs::u8path(relative);
    fs::create_directories(file.parent_path());
    std::ofstream stream(file, std::ios::binary);
    stream << content;
  }

private:
  fs::path path_;
};

/// Warnings captured from a catalog (shared with the callback).
struct WarningLog
{
  std::mutex mutex;
  std::vector<skills::SkillWarning> warnings;

  auto options() -> skills::SkillCatalogOptions
  {
    skills::SkillCatalogOptions options;
    options.onWarning = [this](const skills::SkillWarning &warning) -> void
    {
      const std::scoped_lock lock(mutex);
      warnings.push_back(warning);
    };
    return options;
  }

  auto count() -> std::size_t
  {
    const std::scoped_lock lock(mutex);
    return warnings.size();
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// SKL-01 advertisement
// ---------------------------------------------------------------------------

TEST_CASE("SKL-01: a declared server advertises the extension and the resources capability", "[ext][ext_skills][SKL-P-010]")
{
  const auto server = makeServer();
  const JsonValue capabilities = discoverCapabilities(*server);
  REQUIRE(capabilities["extensions"][std::string(kSkillsId)] == JsonValue::object());
  REQUIRE(capabilities.contains("resources"));

  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto directoryServer = makeServer(options);
  REQUIRE(discoverCapabilities(*directoryServer)["extensions"][std::string(kSkillsId)] == JsonValue::parse(R"({"directoryRead": true})"));

  // SimpleServer: one call declares and serves.
  mcp::server::SimpleServer builder = mcp::server::SimpleServer::create("simple-skills", "1.0.0");
  skills::SkillsServer(fixtureCatalog(), options).attach(builder);
  const auto simple = builder.build();
  const JsonValue simpleCapabilities = discoverCapabilities(*simple);
  REQUIRE(simpleCapabilities["extensions"][std::string(kSkillsId)] == JsonValue::parse(R"({"directoryRead": true})"));
  REQUIRE(simpleCapabilities.contains("resources"));
  REQUIRE(resultOf(call(*simple, modernRequest(2, "skills/list")))["skills"].size() == 3);
}

TEST_CASE("SKL-01: without opting in nothing is advertised or served", "[ext][ext_skills][SKL-N-010]")
{
  const auto plain = mcp::server::Server::create(serverConfiguration());
  const JsonValue capabilities = discoverCapabilities(*plain);
  REQUIRE_FALSE(capabilities.contains("extensions"));
  REQUIRE(errorCodeOf(call(*plain, modernRequest(1, "skills/list"))) == kMethodNotFound);

  // attach() without declare() refuses and registers nothing.
  const skills::SkillsServer skillsServer(fixtureCatalog());
  const auto undeclared = mcp::server::Server::create(serverConfiguration());
  REQUIRE_THROWS_AS(skillsServer.attach(*undeclared), std::invalid_argument);
  REQUIRE(errorCodeOf(call(*undeclared, modernRequest(2, "skills/list"))) == kMethodNotFound);
  REQUIRE(errorCodeOf(call(*undeclared, modernRequest(3, "skills/get", uriParams("skill://git-workflow/SKILL.md")))) == kMethodNotFound);
  REQUIRE_FALSE(discoverCapabilities(*undeclared).contains("extensions"));

  // A second attach to the same server is refused.
  const auto server = makeServer(skillsServer);
  REQUIRE_THROWS_AS(skillsServer.attach(*server), std::logic_error);
}

// ---------------------------------------------------------------------------
// SKL-02 skills/list
// ---------------------------------------------------------------------------

TEST_CASE("SKL-02: skills/list pages carry whole entries, resultType and cache fields", "[ext][ext_skills][SKL-P-020]")
{
  skills::SkillsServerOptions options;
  options.pageSize = 2;
  options.cacheControl.ttl = std::chrono::milliseconds(60000);
  options.cacheControl.scope = mcp::server::CacheScope::kPublic;
  const auto server = makeServer(options);
  const skills::SkillCatalog reference = fixtureCatalog();

  const std::vector<JsonValue> pages = listAllModern(*server);
  REQUIRE(pages.size() == 2);
  REQUIRE(pages[0]["skills"].size() == 2);
  REQUIRE(pages[0].contains("nextCursor"));
  REQUIRE(pages[1]["skills"].size() == 1);
  REQUIRE_FALSE(pages[1].contains("nextCursor"));

  std::vector<std::string> uris;
  for (const JsonValue &page : pages)
  {
    REQUIRE(page["resultType"].as<std::string>() == "complete");
    REQUIRE(page["ttlMs"].as<std::int64_t>() == 60000);
    REQUIRE(page["cacheScope"].as<std::string>() == "public");
    for (const JsonValue &entry : page["skills"].array_range())
    {
      // Each entry is the complete manifest, never split across pages.
      const std::optional<skills::Skill> expected = reference.findSkill(entry["uri"].as<std::string>());
      REQUIRE(expected.has_value());
      REQUIRE(entry == expected->toJson());
      uris.push_back(entry["uri"].as<std::string>());
    }
  }
  REQUIRE(uris == std::vector<std::string> {"skill://acme/billing/refunds/SKILL.md", "skill://git-workflow/SKILL.md", "skill://pdf-processing/SKILL.md"});
}

TEST_CASE("SKL-02: skills/list page boundaries", "[ext][ext_skills][SKL-P-021]")
{
  skills::SkillsServerOptions exact;
  exact.pageSize = 3;
  const std::vector<JsonValue> single = listAllModern(*makeServer(exact));
  REQUIRE(single.size() == 1);
  REQUIRE(single[0]["skills"].size() == 3);
  REQUIRE_FALSE(single[0].contains("nextCursor"));

  skills::SkillsServerOptions one;
  one.pageSize = 1;
  const std::vector<JsonValue> pages = listAllModern(*makeServer(one));
  REQUIRE(pages.size() == 3);
  std::set<std::string> seen;
  for (const JsonValue &page : pages)
  {
    REQUIRE(page["skills"].size() == 1);
    seen.insert(page["skills"][0]["uri"].as<std::string>());
  }
  REQUIRE(seen.size() == 3);
}

TEST_CASE("SKL-02: an invalid cursor returns -32602 and no skills", "[ext][ext_skills][SKL-N-020]")
{
  const auto server = makeServer();
  for (const std::string &cursor : {std::string("not-a-cursor!"), std::string("YmVmb3JlOng"), std::string()})
  {
    CAPTURE(cursor);
    const mcp::jsonrpc::Response response = call(*server, modernRequest(1, "skills/list", cursorParams(cursor)));
    REQUIRE(errorCodeOf(response) == kInvalidParams);
  }

  JsonValue numericCursor = JsonValue::object();
  numericCursor["cursor"] = 7;
  REQUIRE(errorCodeOf(call(*server, modernRequest(2, "skills/list", numericCursor))) == kInvalidParams);
}

// ---------------------------------------------------------------------------
// SKL-03 skills/get
// ---------------------------------------------------------------------------

TEST_CASE("SKL-03: skills/get returns every served skill, listed or not", "[ext][ext_skills][SKL-P-030]")
{
  skills::SkillsServerOptions options;
  options.unlistedSkills = {"skill://pdf-processing/SKILL.md"};
  const auto server = makeServer(options);

  std::set<std::string> listed;
  for (const JsonValue &page : listAllModern(*server))
  {
    for (const JsonValue &entry : page["skills"].array_range())
    {
      listed.insert(entry["uri"].as<std::string>());
    }
  }
  REQUIRE(listed == std::set<std::string> {"skill://acme/billing/refunds/SKILL.md", "skill://git-workflow/SKILL.md"});

  const skills::SkillCatalog reference = fixtureCatalog();
  for (const std::string uri : {"skill://acme/billing/refunds/SKILL.md", "skill://git-workflow/SKILL.md", "skill://pdf-processing/SKILL.md"})
  {
    CAPTURE(uri);
    const JsonValue result = resultOf(call(*server, modernRequest(10, "skills/get", uriParams(uri))));
    requireSchemaValid("GetSkillResult", result);
    REQUIRE(result["resultType"].as<std::string>() == "complete");
    REQUIRE(result["skill"] == reference.findSkill(uri)->toJson());
    REQUIRE_FALSE(result.contains("nextCursor"));
  }

  // The unlisted skill's files are served too.
  const JsonValue read = resultOf(call(*server, modernRequest(11, "resources/read", uriParams("skill://pdf-processing/SKILL.md"))));
  REQUIRE(servedBytes(read) == kPdfSkillMarkdown);
}

TEST_CASE("SKL-03: skills/get of an unknown or non-skill URI returns -32602", "[ext][ext_skills][SKL-N-030]")
{
  const auto server = makeServer();
  for (const std::string uri :
       {"skill://acme/billing/chargebacks/SKILL.md", "skill://git-workflow/references/REVIEW.md", "skill://git-workflow", "github://owner/repo/git-workflow/SKILL.md"})
  {
    CAPTURE(uri);
    const mcp::jsonrpc::Response response = call(*server, modernRequest(1, "skills/get", uriParams(uri)));
    REQUIRE(errorCodeOf(response) == kInvalidParams);
  }
  REQUIRE(errorCodeOf(call(*server, modernRequest(2, "skills/get"))) == kInvalidParams);
}

// ---------------------------------------------------------------------------
// SKL-04 the Skill entry
// ---------------------------------------------------------------------------

TEST_CASE("SKL-04: entries carry the verbatim frontmatter and digests of the bytes served", "[ext][ext_skills][SKL-P-040]")
{
  const auto server = makeServer();
  std::int64_t id = 1;
  const JsonValue listing = resultOf(call(*server, modernRequest(id++, "skills/list")));
  for (const JsonValue &entry : listing["skills"].array_range())
  {
    const std::string skillUri = entry["uri"].as<std::string>();
    CAPTURE(skillUri);
    bool listsItself = false;
    std::string previous;
    for (const JsonValue &resource : entry["resources"].array_range())
    {
      const std::string uri = resource["uri"].as<std::string>();
      REQUIRE(previous < uri);
      previous = uri;

      const JsonValue read = resultOf(call(*server, modernRequest(id++, "resources/read", uriParams(uri))));
      requireSchemaValid("ReadResourceResult", read);
      const std::string bytes = servedBytes(read);
      REQUIRE(resource["size"].as<std::uint64_t>() == bytes.size());
      REQUIRE(resource["digest"].as<std::string>() == skills::computeSkillDigest(bytes));
      if (uri == skillUri)
      {
        listsItself = true;
        REQUIRE(entry["frontmatter"] == skills::SkillMarkdown::parse(bytes).frontmatter);
      }
    }
    REQUIRE(listsItself);
  }

  // The binary asset travels as a blob and is hashed over its raw bytes.
  const JsonValue asset = resultOf(call(*server, modernRequest(id++, "resources/read", uriParams("skill://acme/billing/refunds/assets/logo.bin"))));
  REQUIRE(asset["contents"][0].contains("blob"));
  REQUIRE(servedBytes(asset) == kBinaryAsset);
  const JsonValue refunds = resultOf(call(*server, modernRequest(id++, "skills/get", uriParams("skill://acme/billing/refunds/SKILL.md"))))["skill"];
  REQUIRE(
    refunds["frontmatter"]
    == JsonValue::parse(R"({"name": "refunds", "description": "Process customer refund requests per company policy", "license": "Apache-2.0", "metadata": {"owner": "billing"}})"));
  REQUIRE(refunds["resources"].size() == 3);
}

TEST_CASE("SKL-04: a generated skill is published with resources \"dynamic\"", "[ext][ext_skills][SKL-P-041]")
{
  skills::SkillCatalog catalog = fixtureCatalog();
  skills::DynamicSkill daily;
  daily.skillPath = "reports/daily";
  daily.readFile = [](std::string_view path) -> std::optional<std::string>
  {
    if (path == "SKILL.md")
    {
      return std::string("---\nname: daily\ndescription: Assemble today's operational report from live data\n---\n\n# Daily\n");
    }
    if (path == "data/today.md")
    {
      return std::string("# Today\n");
    }
    return std::nullopt;
  };
  catalog.addDynamicSkill(daily);
  const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

  const JsonValue result = resultOf(call(*server, modernRequest(1, "skills/get", uriParams("skill://reports/daily/SKILL.md"))));
  requireSchemaValid("GetSkillResult", result);
  REQUIRE(result["skill"]["resources"].as<std::string>() == "dynamic");
  REQUIRE(result["skill"]["frontmatter"]["name"].as<std::string>() == "daily");

  bool listed = false;
  const JsonValue listing = resultOf(call(*server, modernRequest(2, "skills/list")));
  for (const JsonValue &entry : listing["skills"].array_range())
  {
    listed = listed || (entry["uri"].as<std::string>() == "skill://reports/daily/SKILL.md" && entry["resources"].as<std::string>() == "dynamic");
  }
  REQUIRE(listed);
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(3, "resources/read", uriParams("skill://reports/daily/data/today.md"))))) == "# Today\n");
}

TEST_CASE("SKL-04: a disk file changed after registration is not served", "[ext][ext_skills][SKL-N-043]")
{
  const TemporaryDirectory directory;
  directory.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  directory.write("git-workflow/references/REVIEW.md", "# Review\n\nTwo approvals.\n");

  WarningLog log;
  skills::SkillCatalog catalog(log.options());
  catalog.addDirectory(directory.path());
  const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

  // Same size, one byte changed; then a longer file.
  directory.write("git-workflow/references/REVIEW.md", "# Review\n\nTwo approvalS.\n");
  const mcp::jsonrpc::Response tampered = call(*server, modernRequest(1, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md")));
  REQUIRE(errorCodeOf(tampered) == kInternalError);

  directory.write("git-workflow/references/REVIEW.md", "# Review\n\nThree approvals now.\n");
  REQUIRE(errorCodeOf(call(*server, modernRequest(2, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md")))) == kInternalError);
  REQUIRE(log.count() == 2);
}

// ---------------------------------------------------------------------------
// SKL-05 resource mapping
// ---------------------------------------------------------------------------

TEST_CASE("SKL-05: skill paths end in the skill name and SKILL.md is text/markdown", "[ext][ext_skills][SKL-P-050]")
{
  const auto server = makeServer();
  const JsonValue listing = resultOf(call(*server, modernRequest(1, "skills/list")));
  for (const JsonValue &entry : listing["skills"].array_range())
  {
    const std::string uri = entry["uri"].as<std::string>();
    const std::string root = uri.substr(0, uri.size() - std::string("/SKILL.md").size());
    REQUIRE(root.substr(root.rfind('/') + 1) == entry["frontmatter"]["name"].as<std::string>());

    const JsonValue read = resultOf(call(*server, modernRequest(2, "resources/read", uriParams(uri))));
    REQUIRE(read["contents"][0]["mimeType"].as<std::string>() == "text/markdown");
    REQUIRE(read["contents"][0].contains("text"));
  }

  // Each SKILL.md is a listed resource named after its skill.
  const JsonValue resources = resultOf(call(*server, modernRequest(3, "resources/list")))["resources"];
  bool refundsListed = false;
  for (const JsonValue &resource : resources.array_range())
  {
    if (resource["uri"].as<std::string>() == "skill://acme/billing/refunds/SKILL.md")
    {
      refundsListed = true;
      REQUIRE(resource["name"].as<std::string>() == "refunds");
      REQUIRE(resource["description"].as<std::string>() == "Process customer refund requests per company policy");
      REQUIRE(resource["mimeType"].as<std::string>() == "text/markdown");
    }
  }
  REQUIRE(refundsListed);
}

TEST_CASE("SKL-05: a skill whose directory differs from its name is rejected", "[ext][ext_skills][SKL-N-050]")
{
  const std::vector<std::vector<skills::SkillFile>> rejected = {
    {{"wrong-dir/SKILL.md", "---\nname: right-name\ndescription: Mismatched directory\n---\n"}},
    {{"Bad_Name/SKILL.md", "---\nname: Bad_Name\ndescription: Not an Agent Skills name\n---\n"}},
    {{"double--hyphen/SKILL.md", "---\nname: double--hyphen\ndescription: Not an Agent Skills name\n---\n"}},
  };
  for (const std::vector<skills::SkillFile> &files : rejected)
  {
    CAPTURE(files.front().path);
    skills::SkillCatalog catalog;
    REQUIRE_THROWS_AS(catalog.addFiles(files), std::invalid_argument);
    REQUIRE(catalog.skills().empty());
  }
}

// ---------------------------------------------------------------------------
// SKL-06 resources/directory/read
// ---------------------------------------------------------------------------

TEST_CASE("SKL-06: resources/directory/read lists direct children when directoryRead is set", "[ext][ext_skills][SKL-P-060]")
{
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  options.pageSize = 2;
  const auto server = makeServer(options);

  const JsonValue root = resultOf(call(*server, modernRequest(1, "resources/directory/read", uriParams("skill://pdf-processing"))));
  requireSchemaValid("ReadResourceDirectoryResult", root);
  REQUIRE(root["resultType"].as<std::string>() == "complete");
  REQUIRE(root["resources"] == JsonValue::parse(R"([
    {"uri": "skill://pdf-processing/SKILL.md", "name": "SKILL.md", "mimeType": "text/markdown", "size": 151},
    {"uri": "skill://pdf-processing/templates", "name": "templates", "mimeType": "inode/directory"}
  ])"));
  REQUIRE_FALSE(root.contains("nextCursor"));

  // Three children in pages of two; the grandchild eu.md is not listed.
  const JsonValue first = resultOf(call(*server, modernRequest(2, "resources/directory/read", uriParams("skill://pdf-processing/templates"))));
  requireSchemaValid("ReadResourceDirectoryResult", first);
  REQUIRE(first["resources"].size() == 2);
  JsonValue nextParams = uriParams("skill://pdf-processing/templates");
  nextParams["cursor"] = first["nextCursor"];
  const JsonValue second = resultOf(call(*server, modernRequest(3, "resources/directory/read", nextParams)));
  requireSchemaValid("ReadResourceDirectoryResult", second);
  REQUIRE(second["resources"].size() == 1);
  REQUIRE(first["resources"][0]["name"].as<std::string>() == "invoice.md");
  REQUIRE(first["resources"][1]["name"].as<std::string>() == "purchase-order.md");
  REQUIRE(second["resources"][0] == JsonValue::parse(R"({"uri": "skill://pdf-processing/templates/regional", "name": "regional", "mimeType": "inode/directory"})"));

  const JsonValue regional = resultOf(call(*server, modernRequest(4, "resources/directory/read", uriParams("skill://pdf-processing/templates/regional"))));
  REQUIRE(regional["resources"].size() == 1);
  REQUIRE(regional["resources"][0]["uri"].as<std::string>() == "skill://pdf-processing/templates/regional/eu.md");
}

TEST_CASE("SKL-06: directory read is unknown without directoryRead and refuses non-directories", "[ext][ext_skills][SKL-N-060]")
{
  const auto server = makeServer();
  REQUIRE(errorCodeOf(call(*server, modernRequest(1, "resources/directory/read", uriParams("skill://pdf-processing")))) == kMethodNotFound);

  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto directoryServer = makeServer(options);
  for (const std::string uri : {"skill://pdf-processing/SKILL.md", "skill://pdf-processing/missing", "skill://acme", "skill://pdf-processing/templates/"})
  {
    CAPTURE(uri);
    REQUIRE(errorCodeOf(call(*directoryServer, modernRequest(2, "resources/directory/read", uriParams(uri)))) == kInvalidParams);
  }
}

// ---------------------------------------------------------------------------
// SKL-07 registration, limits, traversal
// ---------------------------------------------------------------------------

TEST_CASE("SKL-07: skills register from a directory on disk and from memory", "[ext][ext_skills][SKL-P-070]")
{
  const TemporaryDirectory directory;
  for (const skills::SkillFile &file : fixtureFiles())
  {
    directory.write(file.path, file.content);
  }
  directory.write("git-workflow/.DS_Store", "hidden");
  directory.write(".git/config", "hidden");

  skills::SkillCatalog fromDisk;
  fromDisk.addDirectory(directory.path());
  const skills::SkillCatalog fromMemory = fixtureCatalog();

  const std::vector<skills::Skill> diskSkills = fromDisk.skills();
  const std::vector<skills::Skill> memorySkills = fromMemory.skills();
  REQUIRE(diskSkills.size() == 3);
  REQUIRE(diskSkills.size() == memorySkills.size());
  for (std::size_t index = 0; index < diskSkills.size(); ++index)
  {
    REQUIRE(diskSkills[index].toJson() == memorySkills[index].toJson());
  }

  const auto server = makeServer(skills::SkillsServer(std::move(fromDisk)));
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(1, "resources/read", uriParams("skill://pdf-processing/templates/invoice.md")))))
          == "# Invoice\n\nCustomer:\nAmount:\n");
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(2, "resources/read", uriParams("skill://acme/billing/refunds/assets/logo.bin"))))) == kBinaryAsset);
  REQUIRE(errorCodeOf(call(*server, modernRequest(3, "resources/read", uriParams("skill://git-workflow/.DS_Store")))) == kInvalidParams);
}

TEST_CASE("SKL-07: a skill above 512 files or the byte limit is reported", "[ext][ext_skills][SKL-P-071]")
{
  REQUIRE(skills::SkillCatalogOptions {}.warnFileCount == 512);
  REQUIRE(skills::SkillCatalogOptions {}.warnTotalBytes == 16ULL * 1024ULL * 1024ULL);

  std::vector<skills::SkillFile> files = {{"many-files/SKILL.md", "---\nname: many-files\ndescription: Lots of files\n---\n"}};
  for (int index = 0; index < 512; ++index)
  {
    files.push_back({"many-files/part-" + std::to_string(index) + ".md", "x"});
  }
  WarningLog fileLog;
  skills::SkillCatalog manyFiles(fileLog.options());
  manyFiles.addFiles(files);
  REQUIRE(manyFiles.findSkill("skill://many-files/SKILL.md")->resources.size() == 513);
  REQUIRE(fileLog.count() == 1);
  REQUIRE(fileLog.warnings.front().path == "many-files");

  // The byte limit, scaled down to keep the input small.
  WarningLog byteLog;
  skills::SkillCatalogOptions byteOptions = byteLog.options();
  byteOptions.warnTotalBytes = 100;
  skills::SkillCatalog large(byteOptions);
  large.addFiles({{"large/SKILL.md", "---\nname: large\ndescription: Big content\n---\n"}, {"large/data.txt", std::string(100, 'a')}});
  REQUIRE(byteLog.count() == 1);
  REQUIRE(large.findSkill("skill://large/SKILL.md").has_value());
}

TEST_CASE("SKL-07: no limit warning at exactly 512 files or exactly the byte limit", "[ext][ext_skills][SKL-N-071]")
{
  std::vector<skills::SkillFile> files = {{"at-limit/SKILL.md", "---\nname: at-limit\ndescription: Exactly the limit\n---\n"}};
  for (int index = 0; index < 511; ++index)
  {
    files.push_back({"at-limit/part-" + std::to_string(index) + ".md", "x"});
  }
  WarningLog fileLog;
  skills::SkillCatalog atLimit(fileLog.options());
  atLimit.addFiles(files);
  REQUIRE(atLimit.findSkill("skill://at-limit/SKILL.md")->resources.size() == 512);
  REQUIRE(fileLog.count() == 0);

  const std::string markdown = "---\nname: exact\ndescription: Exact bytes\n---\n";
  WarningLog byteLog;
  skills::SkillCatalogOptions byteOptions = byteLog.options();
  byteOptions.warnTotalBytes = markdown.size() + 10;
  skills::SkillCatalog exact(byteOptions);
  exact.addFiles({{"exact/SKILL.md", markdown}, {"exact/data.txt", std::string(10, 'a')}});
  REQUIRE(byteLog.count() == 0);
}

TEST_CASE("SKL-07: paths that leave a skill directory are refused", "[ext][ext_skills][SKL-N-070]")
{
  const std::vector<std::string> unsafe = {"git-workflow/../escape.md", "/git-workflow/abs.md", "git-workflow//empty.md", "git-workflow\\win.md", "git-workflow/./dot.md"};
  for (const std::string &path : unsafe)
  {
    CAPTURE(path);
    skills::SkillCatalog catalog;
    REQUIRE_THROWS_AS(catalog.addFiles({{"git-workflow/SKILL.md", kGitSkillMarkdown}, {path, "outside"}}), std::invalid_argument);
    REQUIRE(catalog.skills().empty());
  }

  skills::SkillCatalog rootManifest;
  REQUIRE_THROWS_AS(rootManifest.addFiles({{"SKILL.md", "---\nname: root\ndescription: No skill path\n---\n"}}), std::invalid_argument);

#if !defined(_WIN32)
  const TemporaryDirectory outside;
  outside.write("secret.md", "secret\n");
  const TemporaryDirectory directory;
  directory.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  fs::create_symlink(outside.path() / "secret.md", directory.path() / "git-workflow" / "link.md");
  skills::SkillCatalog linked;
  REQUIRE_THROWS_AS(linked.addDirectory(directory.path()), std::invalid_argument);
  REQUIRE(linked.skills().empty());
#endif

  // Reads that try to leave a skill reach no file.
  const auto server = makeServer();
  for (const std::string uri : {"skill://git-workflow/../pdf-processing/SKILL.md",
                                "skill://git-workflow/%2E%2E/pdf-processing/SKILL.md",
                                "skill://git-workflow/references/../../README.md",
                                "skill://README.md",
                                "skill://git-workflow/references"})
  {
    CAPTURE(uri);
    const mcp::jsonrpc::Response response = call(*server, modernRequest(1, "resources/read", uriParams(uri)));
    REQUIRE(errorCodeOf(response) == kInvalidParams);
  }
}

// ---------------------------------------------------------------------------
// SKL-08 legacy sessions
// ---------------------------------------------------------------------------

TEST_CASE("SKL-08: legacy sessions see the extension at initialize and bare results", "[ext][ext_skills][SKL-P-080]")
{
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  options.pageSize = 2;
  const auto server = makeServer(options);
  const JsonValue initialized = initializeLegacy(*server);
  REQUIRE(initialized["capabilities"]["extensions"][std::string(kSkillsId)] == JsonValue::parse(R"({"directoryRead": true})"));
  REQUIRE(initialized["capabilities"].contains("resources"));

  const JsonValue list = resultOf(call(*server, legacyRequest(2, "skills/list")));
  REQUIRE(list["skills"].size() == 2);
  REQUIRE(list.contains("nextCursor"));
  const JsonValue rest = resultOf(call(*server, legacyRequest(3, "skills/list", cursorParams(list["nextCursor"].as<std::string>()))));
  REQUIRE(rest["skills"].size() == 1);

  const JsonValue get = resultOf(call(*server, legacyRequest(4, "skills/get", uriParams("skill://git-workflow/SKILL.md"))));
  REQUIRE(get["skill"] == fixtureCatalog().findSkill("skill://git-workflow/SKILL.md")->toJson());

  const JsonValue directory = resultOf(call(*server, legacyRequest(5, "resources/directory/read", uriParams("skill://git-workflow"))));
  REQUIRE(directory["resources"].size() == 2);

  const JsonValue read = resultOf(call(*server, legacyRequest(6, "resources/read", uriParams("skill://git-workflow/SKILL.md"))));
  REQUIRE(read["contents"][0]["text"].as<std::string>() == kGitSkillMarkdown);
}

TEST_CASE("SKL-08: legacy results carry no 2026-07-28 fields", "[ext][ext_skills][SKL-N-080]")
{
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  options.cacheControl.ttl = std::chrono::milliseconds(60000);
  options.cacheControl.scope = mcp::server::CacheScope::kPublic;
  const auto server = makeServer(options);
  static_cast<void>(initializeLegacy(*server));

  const std::vector<JsonValue> results = {
    resultOf(call(*server, legacyRequest(2, "skills/list"))),
    resultOf(call(*server, legacyRequest(3, "skills/get", uriParams("skill://git-workflow/SKILL.md")))),
    resultOf(call(*server, legacyRequest(4, "resources/directory/read", uriParams("skill://git-workflow")))),
  };
  const std::vector<std::set<std::string>> expectedKeys = {{"skills"}, {"skill"}, {"resources"}};
  for (std::size_t index = 0; index < results.size(); ++index)
  {
    CAPTURE(results[index].to_string());
    std::set<std::string> keys;
    for (const auto &member : results[index].object_range())
    {
      keys.insert(std::string(member.key()));
    }
    REQUIRE(keys == expectedKeys[index]);
  }
}

TEST_CASE("SKL-08: one server answers a modern and a legacy client", "[ext][ext_skills][SKL-P-081]")
{
  const auto server = makeServer();
  static_cast<void>(initializeLegacy(*server));
  const JsonValue legacy = resultOf(call(*server, legacyRequest(2, "skills/list")));
  const JsonValue modern = resultOf(call(*server, modernRequest(3, "skills/list")));
  requireSchemaValid("ListSkillsResult", modern);
  REQUIRE(legacy["skills"] == modern["skills"]);
  REQUIRE(modern.contains("ttlMs"));
  REQUIRE_FALSE(legacy.contains("ttlMs"));
}

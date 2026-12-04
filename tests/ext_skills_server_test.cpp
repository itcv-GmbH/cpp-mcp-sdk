// SKL Skills extension, server side (rows SKL-01 to SKL-08): advertisement,
// skills/list, skills/get, the Skill entry, resource mapping, directory
// reads, registration from disk and memory, and legacy sessions. Every
// 2026-07-28 result is validated against the vendored ext-skills schema.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif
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
/// Restores the process working directory on scope exit.
class WorkingDirectoryGuard
{
public:
  WorkingDirectoryGuard()
    : saved_(fs::current_path())
  {
  }

  ~WorkingDirectoryGuard() noexcept
  {
    std::error_code error;
    fs::current_path(saved_, error);
  }

  WorkingDirectoryGuard(const WorkingDirectoryGuard &) = delete;
  auto operator=(const WorkingDirectoryGuard &) -> WorkingDirectoryGuard & = delete;
  WorkingDirectoryGuard(WorkingDirectoryGuard &&) = delete;
  auto operator=(WorkingDirectoryGuard &&) -> WorkingDirectoryGuard & = delete;

private:
  fs::path saved_;
};

#if !defined(_WIN32)
/// Joins a FIFO reader worker on every exit path, waking it if still blocked.
class FifoWorkerGuard
{
public:
  FifoWorkerGuard(std::thread worker, fs::path fifo) noexcept
    : worker_(std::move(worker))
    , fifo_(std::move(fifo))
  {
  }

  ~FifoWorkerGuard() noexcept
  {
    try
    {
      wakeAndJoin();
    }
    catch (...)
    {
    }
  }

  FifoWorkerGuard(const FifoWorkerGuard &) = delete;
  auto operator=(const FifoWorkerGuard &) -> FifoWorkerGuard & = delete;
  FifoWorkerGuard(FifoWorkerGuard &&) = delete;
  auto operator=(FifoWorkerGuard &&) -> FifoWorkerGuard & = delete;

  auto join() -> void
  {
    if (worker_.joinable())
    {
      worker_.join();
    }
  }

  auto wakeAndJoin() -> void
  {
    if (!worker_.joinable())
    {
      return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg)
    const int wakeFd = ::open(fifo_.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (wakeFd >= 0)
    {
      static_cast<void>(::close(wakeFd));
    }
    worker_.join();
  }

private:
  std::thread worker_;
  fs::path fifo_;
};
#endif

#if defined(_WIN32)
/// A junction or symbolic link that is removed again on scope exit (the link, never its target).
class WindowsLink
{
public:
  /// A directory junction: needs no privilege, unlike a symbolic link.
  static auto junction(const fs::path &link, const fs::path &target) -> WindowsLink
  {
    const std::string command = "mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    REQUIRE(std::system(command.c_str()) == 0);  // NOLINT(concurrency-mt-unsafe, cert-env33-c)
    return WindowsLink(link);
  }

  static auto directorySymlink(const fs::path &link, const fs::path &target) -> WindowsLink
  {
    fs::create_directory_symlink(target, link);
    return WindowsLink(link);
  }

  static auto fileSymlink(const fs::path &link, const fs::path &target) -> WindowsLink
  {
    fs::create_symlink(target, link);
    return WindowsLink(link);
  }

  /// False when this account holds no SeCreateSymbolicLinkPrivilege and Developer Mode is off.
  static auto symbolicLinksAvailable() -> bool
  {
    const TemporaryDirectory scratch;
    scratch.write("target.txt", "x");
    std::error_code error;
    fs::create_symlink(scratch.path() / "target.txt", scratch.path() / "link.txt", error);
    return !error;
  }

  ~WindowsLink()
  {
    std::error_code error;
    fs::remove(path_, error);
  }

  WindowsLink(const WindowsLink &) = delete;
  auto operator=(const WindowsLink &) -> WindowsLink & = delete;
  WindowsLink(WindowsLink &&other) noexcept
    : path_(std::exchange(other.path_, fs::path()))
  {
  }
  auto operator=(WindowsLink &&) -> WindowsLink & = delete;

  [[nodiscard]] auto path() const -> const fs::path & { return path_; }

private:
  explicit WindowsLink(fs::path path)
    : path_(std::move(path))
  {
  }

  fs::path path_;
};
#endif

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

  auto paths() -> std::set<std::string>
  {
    const std::scoped_lock lock(mutex);
    std::set<std::string> found;
    for (const skills::SkillWarning &warning : warnings)
    {
      found.insert(warning.path);
    }
    return found;
  }

  auto messages() -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex);
    std::vector<std::string> found;
    for (const skills::SkillWarning &warning : warnings)
    {
      found.push_back(warning.message);
    }
    return found;
  }
};

/// The bytes a transport carries for @p response.
auto serializedSize(const mcp::jsonrpc::Response &response) -> std::size_t
{
  return std::visit([](const auto &typed) -> std::size_t { return mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {typed}).size(); }, response);
}

/// The size of the 2026-07-28 `resources/read` response @p server sends for @p uri.
auto readResponseSize(mcp::server::Server &server, std::string_view uri) -> std::size_t
{
  const mcp::jsonrpc::Response response = call(server, modernRequest(7, "resources/read", uriParams(uri)));
  REQUIRE_FALSE(errorCodeOf(response).has_value());
  return serializedSize(response);
}

/// Every path a generated skill's callbacks were given (shared with them).
struct CallbackLog
{
  std::mutex mutex;
  std::vector<std::string> paths;

  auto record(std::string_view path) -> void
  {
    const std::scoped_lock lock(mutex);
    paths.emplace_back(path);
  }

  auto snapshot() -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex);
    return paths;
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

TEST_CASE("SKL-02: pages end before they would exceed the message limit", "[ext][ext_skills][SKL-P-022]")
{
  // Scaled down: a 4 KiB limit and six entries of about 1 KiB each, so the
  // default page of 100 entries would not fit in one message.
  constexpr std::size_t kLimit = 4096;
  std::vector<skills::SkillFile> files;
  for (const char letter : std::string("abcdef"))
  {
    const std::string name = std::string("skill-") + letter;
    files.push_back({name + "/SKILL.md", "---\nname: " + name + "\ndescription: One of six skills\n---\n"});
    for (int part = 0; part < 8; ++part)
    {
      files.push_back({name + "/part-" + std::to_string(part) + ".md", "x"});
    }
  }
  WarningLog log;
  skills::SkillCatalogOptions catalogOptions = log.options();
  catalogOptions.maxMessageSizeBytes = kLimit;
  skills::SkillCatalog catalog(catalogOptions);
  catalog.addFiles(files);
  REQUIRE(log.count() == 0);
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto server = makeServer(skills::SkillsServer(std::move(catalog), options));

  std::set<std::string> seen;
  std::size_t pages = 0;
  std::optional<std::string> cursor;
  do
  {
    const mcp::jsonrpc::Response response =
      call(*server, modernRequest(static_cast<std::int64_t>(pages) + 1, "skills/list", cursor.has_value() ? cursorParams(*cursor) : JsonValue::object()));
    REQUIRE(serializedSize(response) <= kLimit);
    const JsonValue result = resultOf(response);
    requireSchemaValid("ListSkillsResult", result);
    REQUIRE_FALSE(result["skills"].empty());
    for (const JsonValue &entry : result["skills"].array_range())
    {
      REQUIRE(seen.insert(entry["uri"].as<std::string>()).second);
    }
    ++pages;
    cursor = result.contains("nextCursor") ? std::optional<std::string>(result["nextCursor"].as<std::string>()) : std::nullopt;
  } while (cursor.has_value() && pages < 10);
  REQUIRE_FALSE(cursor.has_value());
  REQUIRE(seen.size() == 6);
  REQUIRE(pages > 1);

  // Directory pages follow the same budget: 30 children of about 90 bytes
  // each do not fit in one 2 KiB message.
  std::vector<skills::SkillFile> wideFiles = {{"wide/SKILL.md", "---\nname: wide\ndescription: A wide directory\n---\n"}};
  for (int part = 0; part < 30; ++part)
  {
    wideFiles.push_back({"wide/docs/part-" + std::to_string(part) + ".md", "x"});
  }
  WarningLog wideLog;
  skills::SkillCatalogOptions wideOptions = wideLog.options();
  wideOptions.maxMessageSizeBytes = 2048;
  skills::SkillCatalog wideCatalog(wideOptions);
  wideCatalog.addFiles(wideFiles);
  const auto wideServer = makeServer(skills::SkillsServer(std::move(wideCatalog), options));
  std::set<std::string> children;
  std::size_t directoryPages = 0;
  cursor.reset();
  do
  {
    JsonValue params = uriParams("skill://wide/docs");
    if (cursor.has_value())
    {
      params["cursor"] = *cursor;
    }
    const mcp::jsonrpc::Response response = call(*wideServer, modernRequest(static_cast<std::int64_t>(directoryPages) + 20, "resources/directory/read", params));
    REQUIRE(serializedSize(response) <= 2048);
    const JsonValue result = resultOf(response);
    for (const JsonValue &child : result["resources"].array_range())
    {
      REQUIRE(children.insert(child["uri"].as<std::string>()).second);
    }
    ++directoryPages;
    cursor = result.contains("nextCursor") ? std::optional<std::string>(result["nextCursor"].as<std::string>()) : std::nullopt;
  } while (cursor.has_value() && directoryPages < 10);
  REQUIRE_FALSE(cursor.has_value());
  REQUIRE(children.size() == 30);
  REQUIRE(directoryPages > 1);
}

TEST_CASE("SKL-02: an entry larger than the page budget is served alone and the cursor moves past it", "[ext][ext_skills][SKL-P-023]")
{
  // Scaled down: a 2 KiB limit, and skill-b's manifest of 40 files is larger
  // than that on its own.
  constexpr std::size_t kLimit = 2048;
  std::vector<skills::SkillFile> files;
  for (const char letter : std::string("abc"))
  {
    const std::string name = std::string("skill-") + letter;
    files.push_back({name + "/SKILL.md", "---\nname: " + name + "\ndescription: One of three skills\n---\n"});
  }
  for (int part = 0; part < 40; ++part)
  {
    files.push_back({"skill-b/part-" + std::to_string(part) + ".md", "x"});
  }
  WarningLog log;
  skills::SkillCatalogOptions catalogOptions = log.options();
  catalogOptions.maxMessageSizeBytes = kLimit;
  skills::SkillCatalog catalog(catalogOptions);
  catalog.addFiles(files);
  const auto server = makeServer(skills::SkillsServer(std::move(catalog), skills::SkillsServerOptions {}));

  std::vector<std::vector<std::string>> pages;
  std::vector<std::size_t> sizes;
  std::optional<std::string> cursor;
  do
  {
    const mcp::jsonrpc::Response response =
      call(*server, modernRequest(static_cast<std::int64_t>(pages.size()) + 1, "skills/list", cursor.has_value() ? cursorParams(*cursor) : JsonValue::object()));
    sizes.push_back(serializedSize(response));
    const JsonValue result = resultOf(response);
    std::vector<std::string> uris;
    for (const JsonValue &entry : result["skills"].array_range())
    {
      uris.push_back(entry["uri"].as<std::string>());
    }
    pages.push_back(std::move(uris));
    cursor = result.contains("nextCursor") ? std::optional<std::string>(result["nextCursor"].as<std::string>()) : std::nullopt;
  } while (cursor.has_value() && pages.size() < 10);

  // The oversized entry gets a page of its own; the entries around it stay
  // within the limit and are still reached.
  REQUIRE(pages == std::vector<std::vector<std::string>> {{"skill://skill-a/SKILL.md"}, {"skill://skill-b/SKILL.md"}, {"skill://skill-c/SKILL.md"}});
  REQUIRE(sizes[0] <= kLimit);
  REQUIRE(sizes[1] > kLimit);
  REQUIRE(sizes[2] <= kLimit);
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

  // A symlinked directory inside a skill is refused the same way.
  outside.write("docs/secret.md", "secret\n");
  const TemporaryDirectory linkedDirectoryTree;
  linkedDirectoryTree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  fs::create_directory_symlink(outside.path() / "docs", linkedDirectoryTree.path() / "git-workflow" / "references");
  skills::SkillCatalog linkedDirectory;
  REQUIRE_THROWS_AS(linkedDirectory.addDirectory(linkedDirectoryTree.path()), std::invalid_argument);
  REQUIRE(linkedDirectory.skills().empty());
  REQUIRE_FALSE(linkedDirectory.readFile("skill://git-workflow/references/secret.md").has_value());

  // A symlinked directory outside every skill is skipped, never walked: the
  // skill behind it is not registered.
  outside.write("elsewhere/hidden-skill/SKILL.md", "---\nname: hidden-skill\ndescription: Behind a directory link\n---\n");
  const TemporaryDirectory skippedTree;
  skippedTree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  fs::create_directory_symlink(outside.path() / "elsewhere", skippedTree.path() / "elsewhere");
  WarningLog skippedLog;
  skills::SkillCatalog skipped(skippedLog.options());
  skipped.addDirectory(skippedTree.path());
  REQUIRE(skipped.skills().size() == 1);
  REQUIRE_FALSE(skipped.findSkill("skill://elsewhere/hidden-skill/SKILL.md").has_value());
  REQUIRE_FALSE(skipped.readFile("skill://elsewhere/hidden-skill/SKILL.md").has_value());
  REQUIRE(skippedLog.paths() == std::set<std::string> {"elsewhere"});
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

TEST_CASE("SKL-07: request paths of a generated skill are checked before its callbacks run", "[ext][ext_skills][SKL-N-072]")
{
  // Every request path reaches a callback that would answer it, so only the
  // check can refuse; the log is shared with callbacks run on request threads.
  const auto log = std::make_shared<CallbackLog>();
  skills::DynamicSkill daily;
  daily.skillPath = "reports/daily";
  daily.readFile = [log](std::string_view path) -> std::optional<std::string>
  {
    log->record(path);
    if (path == "SKILL.md")
    {
      return std::string("---\nname: daily\ndescription: Assemble today's operational report\n---\n");
    }
    return std::string("generated\n");
  };
  daily.listDirectory = [log](std::string_view path) -> std::optional<std::vector<std::string>>
  {
    log->record(path);
    return std::vector<std::string> {"today.md", "C:evil.md", "back\\slash.md"};
  };
  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(daily);
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto server = makeServer(skills::SkillsServer(std::move(catalog), options));

  const std::vector<std::string> unsafe = {
    "C:%5CWindows%5Cwin.ini",  // a drive with backslashes
    "%5C%5Chost%5Cshare%5Cx",  // a UNC share
    "data%5C..%5C..%5Csecret.md",  // backslash traversal
    "C:secret.md",  // a drive-relative path
    "data/report.md:stream",  // an NTFS alternate data stream
    "data/%FF.md",  // not UTF-8
    "data/nul%00.md",  // NUL
  };
  std::int64_t id = 1;
  for (const std::string &path : unsafe)
  {
    CAPTURE(path);
    const std::string uri = "skill://reports/daily/" + path;
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/read", uriParams(uri)))) == kInvalidParams);
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/directory/read", uriParams(uri)))) == kInvalidParams);
  }
  // Only the registration read of SKILL.md reached a callback.
  REQUIRE(log->snapshot() == std::vector<std::string> {"SKILL.md"});

  // Control: safe paths do reach the callbacks; unsafe listed names are left out.
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(id++, "resources/read", uriParams("skill://reports/daily/data/today.md"))))) == "generated\n");
  const JsonValue listing = resultOf(call(*server, modernRequest(id++, "resources/directory/read", uriParams("skill://reports/daily/data"))));
  REQUIRE(listing["resources"].size() == 1);
  REQUIRE(listing["resources"][0]["uri"].as<std::string>() == "skill://reports/daily/data/today.md");
  REQUIRE(log->snapshot() == std::vector<std::string> {"SKILL.md", "data/today.md", "data"});
}

TEST_CASE("SKL-07: Windows device names and segments ending in a dot or a space never reach a generated skill's callbacks", "[ext][ext_skills][SKL-N-074]")
{
  const auto log = std::make_shared<CallbackLog>();
  skills::DynamicSkill daily;
  daily.skillPath = "reports/daily";
  daily.readFile = [log](std::string_view path) -> std::optional<std::string>
  {
    log->record(path);
    if (path == "SKILL.md")
    {
      return std::string("---\nname: daily\ndescription: Assemble today's operational report\n---\n");
    }
    return std::string("generated\n");
  };
  daily.listDirectory = [log](std::string_view path) -> std::optional<std::vector<std::string>>
  {
    log->record(path);
    return std::vector<std::string> {"today.md", "CON", "nul.txt", "Com1.md", "LPT\xC2\xB9", "conin$", "trailing.", "space ", "console.md"};
  };
  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(daily);
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto server = makeServer(skills::SkillsServer(std::move(catalog), options));

  // Reserved DOS device names in any case, with or without an extension and
  // as any segment; and segments Windows would trim.
  const std::vector<std::string> unsafe = {
    "CON",
    "con",
    "nul.md",
    "data/NUL",
    "Aux.tar.gz",
    "prn",
    "COM1",
    "data/com9.log",
    "LPT1/report.md",
    "COM%C2%B9.md",  // COM with a superscript one
    "lpt%C2%B3",  // LPT with a superscript three
    "NUL%20.md",  // a space before the extension
    "CONIN$",  // console input
    "conout$.txt",  // console output
    "data/report.md.",  // a trailing dot
    "data/report.md%20",  // a trailing space
    "data./today.md",
    "data%20/today.md",
  };
  std::int64_t id = 1;
  for (const std::string &path : unsafe)
  {
    CAPTURE(path);
    const std::string uri = "skill://reports/daily/" + path;
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/read", uriParams(uri)))) == kInvalidParams);
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/directory/read", uriParams(uri)))) == kInvalidParams);
  }
  // Only the registration read of SKILL.md reached a callback.
  REQUIRE(log->snapshot() == std::vector<std::string> {"SKILL.md"});

  // Control: names that merely start like a device do reach the callbacks;
  // listed device names and trimmed names are left out.
  for (const std::string path : {"data/console.md", "data/com10.md", "data/nullable.md", "data/lpt.md"})
  {
    CAPTURE(path);
    REQUIRE(servedBytes(resultOf(call(*server, modernRequest(id++, "resources/read", uriParams("skill://reports/daily/" + path))))) == "generated\n");
  }
  const JsonValue listing = resultOf(call(*server, modernRequest(id++, "resources/directory/read", uriParams("skill://reports/daily/data"))));
  std::vector<std::string> listed;
  for (const JsonValue &child : listing["resources"].array_range())
  {
    listed.push_back(child["uri"].as<std::string>());
  }
  REQUIRE(listed == std::vector<std::string> {"skill://reports/daily/data/console.md", "skill://reports/daily/data/today.md"});
  REQUIRE(log->snapshot() == std::vector<std::string> {"SKILL.md", "data/console.md", "data/com10.md", "data/nullable.md", "data/lpt.md", "data"});
}

TEST_CASE("SKL-07: files and skills whose responses exceed the message limit are reported", "[ext][ext_skills][SKL-P-072]")
{
  // Scaled down: a 4 KiB message limit and files of a few KiB.
  constexpr std::size_t kLimit = 4096;
  const std::string binary(3000, '\xFF');  // base64: 4000 bytes
  const std::string quoted(2100, '"');  // JSON text: 4200 bytes from 2100
  const std::vector<skills::SkillFile> files = {
    {"big-files/SKILL.md", "---\nname: big-files\ndescription: Files above the message limit\n---\n"},
    {"big-files/assets/blob.bin", binary},
    {"big-files/notes/quoted.txt", quoted},
    {"big-files/notes/small.md", "# Small\n"},
  };
  const std::set<std::string> expected = {"big-files/assets/blob.bin", "big-files/notes/quoted.txt"};

  WarningLog memoryLog;
  skills::SkillCatalogOptions memoryOptions = memoryLog.options();
  memoryOptions.maxMessageSizeBytes = kLimit;
  skills::SkillCatalog memory(memoryOptions);
  memory.addFiles(files);
  REQUIRE(memoryLog.paths() == expected);
  for (const std::string &message : memoryLog.messages())
  {
    CAPTURE(message);
    REQUIRE(message.find("4096") != std::string::npos);
  }

  // Disk-backed files are measured while they are hashed.
  const TemporaryDirectory directory;
  for (const skills::SkillFile &file : files)
  {
    directory.write(file.path, file.content);
  }
  WarningLog diskLog;
  skills::SkillCatalogOptions diskOptions = diskLog.options();
  diskOptions.maxMessageSizeBytes = kLimit;
  skills::SkillCatalog disk(diskOptions);
  disk.addDirectory(directory.path());
  REQUIRE(diskLog.paths() == expected);

  // A skill with many files: its entry alone does not fit a skills/get response.
  std::vector<skills::SkillFile> wideFiles = {{"wide/SKILL.md", "---\nname: wide\ndescription: Many small files\n---\n"}};
  for (int part = 0; part < 40; ++part)
  {
    wideFiles.push_back({"wide/part-" + std::to_string(part) + ".md", "x"});
  }
  WarningLog wideLog;
  skills::SkillCatalogOptions wideOptions = wideLog.options();
  wideOptions.maxMessageSizeBytes = kLimit;
  skills::SkillCatalog wide(wideOptions);
  wide.addFiles(wideFiles);
  REQUIRE(wideLog.paths() == std::set<std::string> {"wide"});
  REQUIRE(serializedSize(call(*makeServer(skills::SkillsServer(std::move(wide))), modernRequest(1, "skills/get", uriParams("skill://wide/SKILL.md")))) > kLimit);

  // No false alarm: the responses really exceed the limit.
  const auto server = makeServer(skills::SkillsServer(std::move(memory)));
  const std::size_t blobResponse = readResponseSize(*server, "skill://big-files/assets/blob.bin");
  REQUIRE(blobResponse > kLimit);
  REQUIRE(readResponseSize(*server, "skill://big-files/notes/quoted.txt") > kLimit);
  REQUIRE(readResponseSize(*server, "skill://big-files/notes/small.md") <= kLimit);

  // The estimate never runs low: one byte below the real response warns.
  WarningLog edgeLog;
  skills::SkillCatalogOptions edgeOptions = edgeLog.options();
  edgeOptions.maxMessageSizeBytes = blobResponse - 1;
  skills::SkillCatalog edge(edgeOptions);
  edge.addFiles(files);
  REQUIRE(edgeLog.paths().count("big-files/assets/blob.bin") == 1);
}

TEST_CASE("SKL-07: no message-limit warning for responses that fit", "[ext][ext_skills][SKL-N-073]")
{
  const std::vector<skills::SkillFile> files = {
    {"fits/SKILL.md", "---\nname: fits\ndescription: Every response fits\n---\n"},
    {"fits/assets/logo.bin", std::string(1500, '\xFE')},
    {"fits/notes/lines.md", std::string(600, '\n')},
  };
  // The largest response this skill causes, measured on a server.
  skills::SkillCatalogOptions unlimited;
  unlimited.onWarning = [](const skills::SkillWarning &) -> void {};
  unlimited.maxMessageSizeBytes = skills::kRequiredMaxMessageSizeBytes;
  skills::SkillCatalog probe(unlimited);
  probe.addFiles(files);
  const auto server = makeServer(skills::SkillsServer(std::move(probe)));
  std::size_t largest = serializedSize(call(*server, modernRequest(1, "skills/get", uriParams("skill://fits/SKILL.md"))));
  for (const std::string uri : {"skill://fits/SKILL.md", "skill://fits/assets/logo.bin", "skill://fits/notes/lines.md"})
  {
    largest = std::max(largest, readResponseSize(*server, uri));
  }

  // The estimate allows 512 bytes for the JSON-RPC envelope and what the
  // server adds (`resultType`, cache fields, `_meta`), so it errs high by at
  // most that: with that room above the largest response nothing is reported.
  WarningLog log;
  skills::SkillCatalogOptions options = log.options();
  options.maxMessageSizeBytes = largest + 512;
  skills::SkillCatalog catalog(options);
  catalog.addFiles(files);
  REQUIRE(log.count() == 0);
  REQUIRE(catalog.findSkill("skill://fits/SKILL.md").has_value());

  // A disk file is measured while it is read in 64 KiB chunks: a character
  // cut by a chunk's end is still text (65.5 KiB), not base64 (85.3 KiB).
  const TemporaryDirectory directory;
  directory.write("straddle/SKILL.md", "---\nname: straddle\ndescription: A character across a read chunk\n---\n");
  directory.write("straddle/notes.md", std::string(65535, 'a') + "\xC3\xA9");
  WarningLog diskLog;
  skills::SkillCatalogOptions diskOptions = diskLog.options();
  diskOptions.maxMessageSizeBytes = 70000;
  skills::SkillCatalog disk(diskOptions);
  disk.addDirectory(directory.path());
  CAPTURE(diskLog.messages());
  REQUIRE(diskLog.count() == 0);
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
TEST_CASE("SKL-07: disk-backed reads refuse a symlinked intermediate directory, a leaf symlink swap, a FIFO, and a grown file", "[ext][ext_skills][SKL-N-550]")
{
  const TemporaryDirectory outside;
  const TemporaryDirectory directory;

  const std::string reviewContent = "# Review\n\nTwo approvals.\n";
  const std::string notesContent = "# Notes\n\nOriginal notes.\n";
  const std::string fifoSkillMarkdown = "---\nname: fifo-skill\ndescription: Skill for FIFO replacement test\n---\n";
  const std::string grownSkillMarkdown = "---\nname: grown-skill\ndescription: Skill for post-registration growth test\n---\n";
  const std::string smallContent(64, 'a');

  directory.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  directory.write("git-workflow/references/REVIEW.md", reviewContent);
  directory.write("pdf-processing/SKILL.md", kPdfSkillMarkdown);
  directory.write("pdf-processing/notes.md", notesContent);
  directory.write("fifo-skill/SKILL.md", fifoSkillMarkdown);
  directory.write("fifo-skill/data.txt", "initial\n");
  directory.write("grown-skill/SKILL.md", grownSkillMarkdown);
  directory.write("grown-skill/data.txt", smallContent);

  outside.write("references/REVIEW.md", reviewContent);
  outside.write("notes.md", notesContent);

  const auto warnings = std::make_shared<WarningLog>();
  skills::SkillCatalogOptions options;
  options.onWarning = [warnings](const skills::SkillWarning &warning) -> void
  {
    const std::scoped_lock lock(warnings->mutex);
    warnings->warnings.push_back(warning);
  };
  skills::SkillCatalog catalog(std::move(options));
  catalog.addDirectory(directory.path());
  const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

#if !defined(_WIN32)
  // 1. Intermediate directory swapped to a symlink pointing outside root (same bytes & digest).
  fs::remove_all(directory.path() / "git-workflow" / "references");
  fs::create_directory_symlink(outside.path() / "references", directory.path() / "git-workflow" / "references");
  const mcp::jsonrpc::Response swappedDir = call(*server, modernRequest(1, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md")));
  REQUIRE(errorCodeOf(swappedDir) == kInternalError);

  // 2. Leaf file swapped to a symlink pointing outside root (same bytes & digest).
  fs::remove(directory.path() / "pdf-processing" / "notes.md");
  fs::create_symlink(outside.path() / "notes.md", directory.path() / "pdf-processing" / "notes.md");
  const mcp::jsonrpc::Response swappedLeaf = call(*server, modernRequest(2, "resources/read", uriParams("skill://pdf-processing/notes.md")));
  REQUIRE(errorCodeOf(swappedLeaf) == kInternalError);

  // 3. Leaf file replaced with a FIFO: must fail fast and never hang.
  const fs::path fifoPath = directory.path() / "fifo-skill" / "data.txt";
  fs::remove(fifoPath);
  REQUIRE(::mkfifo(fifoPath.c_str(), 0600) == 0);
  auto fifoPromise = std::make_shared<std::promise<std::optional<std::int32_t>>>();
  std::future<std::optional<std::int32_t>> fifoFuture = fifoPromise->get_future();
  FifoWorkerGuard fifoWorker(std::thread(
                               [server, fifoPromise]() -> void
                               {
                                 try
                                 {
                                   const mcp::jsonrpc::Response response = call(*server, modernRequest(3, "resources/read", uriParams("skill://fifo-skill/data.txt")));
                                   fifoPromise->set_value(errorCodeOf(response));
                                 }
                                 catch (...)
                                 {
                                   fifoPromise->set_exception(std::current_exception());
                                 }
                               }),
                             fifoPath);
  const std::future_status fifoStatus = fifoFuture.wait_for(std::chrono::seconds(5));
  if (fifoStatus == std::future_status::ready)
  {
    fifoWorker.join();
  }
  else
  {
    fifoWorker.wakeAndJoin();
  }
  REQUIRE(fifoStatus == std::future_status::ready);
  REQUIRE(fifoFuture.get() == kInternalError);
#endif

  // 4. File grew well past its registered size after registration: must stop at the registered limit.
  directory.write("grown-skill/data.txt", std::string(131072, 'x'));
  const mcp::jsonrpc::Response grown = call(*server, modernRequest(4, "resources/read", uriParams("skill://grown-skill/data.txt")));
  REQUIRE(errorCodeOf(grown) == kInternalError);

  // Unmodified sibling file still reads cleanly.
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(5, "resources/read", uriParams("skill://grown-skill/SKILL.md"))))) == grownSkillMarkdown);

#if !defined(_WIN32)
  REQUIRE(warnings->count() == 4);
#else
  REQUIRE(warnings->count() == 1);
#endif
  const std::vector<std::string> warningMessages = warnings->messages();
  const bool stoppedAtLimit =
    std::any_of(warningMessages.begin(), warningMessages.end(), [](const std::string &message) -> bool { return message.find("is larger than 64 bytes") != std::string::npos; });
  REQUIRE(stoppedAtLimit);
}
TEST_CASE("SKL-06: percent-encoded SKILL.md and unsafe URIs never bypass dynamic skill directory or file guards", "[ext][ext_skills][SKL-N-552]")
{
  const auto log = std::make_shared<CallbackLog>();
  skills::DynamicSkill daily;
  daily.skillPath = "reports/daily";
  daily.readFile = [log](std::string_view path) -> std::optional<std::string>
  {
    log->record(path);
    if (path == "SKILL.md")
    {
      return std::string("---\nname: daily\ndescription: Assemble today's operational report\n---\n");
    }
    return std::string("generated:") + std::string(path);
  };
  daily.listDirectory = [log](std::string_view path) -> std::optional<std::vector<std::string>>
  {
    log->record(std::string("dir:") + std::string(path));
    return std::vector<std::string> {"today.md"};
  };

  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(daily);
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  const auto server = makeServer(skills::SkillsServer(std::move(catalog), options));

  std::int64_t id = 1;
  // Percent-encoded SKILL.md must not bypass the SKILL.md guard on resources/directory/read.
  const std::vector<std::string> badDirectoryUris = {
    "skill://reports/daily/SKILL.md",
    "skill://reports/daily/%53KILL.md",
    "skill://reports/daily/SKILL%2Emd",
    "skill://reports/%64aily/%53KILL.md",
    "skill://reports/daily/%2e%2e/other",
    "skill://reports/daily/./sub",
    "skill://reports/daily//sub",
    "skill://reports/daily/a%2Fb",
    "skill://reports/daily/a%5Cb",
    "skill://reports/daily/C:foo",
    "skill://reports/daily/CON",
    "skill://reports/daily/%43ON.txt",
    "skill://reports/daily/nul.md",
    "skill://reports/daily/COM1",
  };
  for (const std::string &uri : badDirectoryUris)
  {
    CAPTURE(uri);
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/directory/read", uriParams(uri)))) == kInvalidParams);
  }

  // Unsafe URIs on resources/read never reach dynamic callbacks.
  const std::vector<std::string> badFileUris = {
    "skill://reports/daily/%2e%2e/secret.md",
    "skill://reports/daily/./today.md",
    "skill://reports/daily//today.md",
    "skill://reports/daily/a%2Fb.md",
    "skill://reports/daily/a%5Cb.md",
    "skill://reports/daily/C:foo.md",
    "skill://reports/daily/CON",
    "skill://reports/daily/%43ON.txt",
    "skill://reports/daily/nul.md",
    "skill://reports/daily/COM1.txt",
  };
  for (const std::string &uri : badFileUris)
  {
    CAPTURE(uri);
    CHECK(errorCodeOf(call(*server, modernRequest(id++, "resources/read", uriParams(uri)))) == kInvalidParams);
  }

  // Only the registration read of SKILL.md reached any callback.
  REQUIRE(log->snapshot() == std::vector<std::string> {"SKILL.md"});

  // Single-pass decoding: %252e%252e decodes once to literal "%2e%2e", not "..".
  const JsonValue doubleEncoded = resultOf(call(*server, modernRequest(id++, "resources/read", uriParams("skill://reports/daily/%252e%252e"))));
  REQUIRE(servedBytes(doubleEncoded) == "generated:%2e%2e");

  // Registration refuses skill paths and file paths with `:` or Windows device names.
  const std::vector<std::vector<skills::SkillFile>> badTrees = {
    {{"CON/daily/SKILL.md", "---\nname: daily\ndescription: Bad prefix\n---\n"}},
    {{"c:/daily/SKILL.md", "---\nname: daily\ndescription: Bad drive prefix\n---\n"}},
    {{"daily/SKILL.md", "---\nname: daily\ndescription: Bad file\n---\n"}, {"daily/CON.md", "x"}},
    {{"daily/SKILL.md", "---\nname: daily\ndescription: Bad file\n---\n"}, {"daily/nul", "x"}},
    {{"daily/SKILL.md", "---\nname: daily\ndescription: Bad file\n---\n"}, {"daily/COM1.txt", "x"}},
    {{"daily/SKILL.md", "---\nname: daily\ndescription: Bad file\n---\n"}, {"daily/foo:bar.md", "x"}},
  };
  for (const std::vector<skills::SkillFile> &tree : badTrees)
  {
    CAPTURE(tree.back().path);
    skills::SkillCatalog rejected;
    REQUIRE_THROWS_AS(rejected.addFiles(tree), std::invalid_argument);
    REQUIRE(rejected.skills().empty());
  }

  for (const std::string &badSkillPath : {"CON/daily", "c:/daily", "nul.txt/daily", "COM1/daily"})
  {
    CAPTURE(badSkillPath);
    skills::DynamicSkill badDynamic;
    badDynamic.skillPath = badSkillPath;
    badDynamic.readFile = [](std::string_view) -> std::optional<std::string> { return std::string("---\nname: daily\ndescription: Bad\n---\n"); };
    skills::SkillCatalog rejected;
    REQUIRE_THROWS_AS(rejected.addDynamicSkill(std::move(badDynamic)), std::invalid_argument);
    REQUIRE(rejected.skills().empty());
  }
}

TEST_CASE("SKL-07: addDirectory refuses a tree that exceeds maxDirectoryFiles or maxDirectoryBytes", "[ext][ext_skills][SKL-N-553]")
{
  REQUIRE(skills::SkillCatalogOptions {}.maxDirectoryFiles == skills::kDefaultMaxDirectoryFiles);
  REQUIRE(skills::SkillCatalogOptions {}.maxDirectoryBytes == skills::kDefaultMaxDirectoryBytes);
  REQUIRE(skills::kDefaultMaxDirectoryFiles >= skills::kMaxSkillFiles);
  REQUIRE(skills::kDefaultMaxDirectoryBytes >= skills::kMaxSkillBytes);

  // File-count hard cap: 5 files on disk with a cap of 4 must throw and register nothing.
  const TemporaryDirectory manyFilesDir;
  manyFilesDir.write("capped-files/SKILL.md", "---\nname: capped-files\ndescription: Exceeds file cap\n---\n");
  for (int index = 0; index < 4; ++index)
  {
    manyFilesDir.write("capped-files/part-" + std::to_string(index) + ".md", "x");
  }
  skills::SkillCatalogOptions fileCapOptions;
  fileCapOptions.maxDirectoryFiles = 4;
  skills::SkillCatalog fileCapCatalog(fileCapOptions);
  REQUIRE_THROWS_AS(fileCapCatalog.addDirectory(manyFilesDir.path()), std::invalid_argument);
  REQUIRE(fileCapCatalog.skills().empty());

  // Cumulative-byte hard cap across multiple files.
  const TemporaryDirectory multiByteDir;
  multiByteDir.write("capped-bytes/SKILL.md", "---\nname: capped-bytes\ndescription: Exceeds byte cap\n---\n");
  multiByteDir.write("capped-bytes/a.txt", std::string(1200, 'a'));
  multiByteDir.write("capped-bytes/b.txt", std::string(1200, 'b'));
  skills::SkillCatalogOptions byteCapOptions;
  byteCapOptions.maxDirectoryBytes = 2000;
  skills::SkillCatalog byteCapCatalog(byteCapOptions);
  REQUIRE_THROWS_AS(byteCapCatalog.addDirectory(multiByteDir.path()), std::invalid_argument);
  REQUIRE(byteCapCatalog.skills().empty());

  // Single file larger than maxDirectoryBytes.
  const TemporaryDirectory singleBigDir;
  singleBigDir.write("big-file/SKILL.md", "---\nname: big-file\ndescription: One large file\n---\n");
  singleBigDir.write("big-file/blob.bin", std::string(100000, 'z'));
  skills::SkillCatalogOptions bigCapOptions;
  bigCapOptions.maxDirectoryBytes = 4096;
  skills::SkillCatalog bigCapCatalog(bigCapOptions);
  REQUIRE_THROWS_AS(bigCapCatalog.addDirectory(singleBigDir.path()), std::invalid_argument);
  REQUIRE(bigCapCatalog.skills().empty());
}

TEST_CASE("SKL-07: addDirectory accepts a tree at exactly maxDirectoryFiles and maxDirectoryBytes", "[ext][ext_skills][SKL-P-553]")
{
  const std::string markdown = "---\nname: exact-cap\ndescription: Fits exact directory caps\n---\n";
  const std::string data(250, 'q');
  const TemporaryDirectory directory;
  directory.write("exact-cap/SKILL.md", markdown);
  directory.write("exact-cap/data.txt", data);

  skills::SkillCatalogOptions options;
  options.maxDirectoryFiles = 2;
  options.maxDirectoryBytes = static_cast<std::uint64_t>(markdown.size() + data.size());
  skills::SkillCatalog catalog(options);
  catalog.addDirectory(directory.path());
  REQUIRE(catalog.findSkill("skill://exact-cap/SKILL.md").has_value());
  REQUIRE(catalog.readFile("skill://exact-cap/data.txt").has_value());
}
TEST_CASE("SKL-07: disk-backed catalog registered via a relative path serves nested and multi-chunk files after CWD changes", "[ext][ext_skills][SKL-P-810]")
{
  const TemporaryDirectory rootParent;
  const TemporaryDirectory otherDir;

  const std::string reviewContent = "# Review\n\nTwo approvals.\n";
  constexpr std::size_t kLargeFileBytes = 102400U;
  constexpr std::size_t kAlphabetSize = 26U;
  std::string largeContent;
  largeContent.reserve(kLargeFileBytes);
  for (std::size_t index = 0; index < kLargeFileBytes; ++index)
  {
    largeContent.push_back(static_cast<char>('a' + (index % kAlphabetSize)));
  }

  rootParent.write("skills/git-workflow/SKILL.md", kGitSkillMarkdown);
  rootParent.write("skills/git-workflow/references/REVIEW.md", reviewContent);
  rootParent.write("skills/git-workflow/assets/large.txt", largeContent);

  const auto warnings = std::make_shared<WarningLog>();
  skills::SkillCatalogOptions options;
  options.onWarning = [warnings](const skills::SkillWarning &warning) -> void
  {
    const std::scoped_lock lock(warnings->mutex);
    warnings->warnings.push_back(warning);
  };

  {
    const WorkingDirectoryGuard cwdGuard;
    fs::current_path(rootParent.path());

    skills::SkillCatalog catalog(std::move(options));
    catalog.addDirectory(fs::path("skills"));
    const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

    // Move to an unrelated working directory before serving disk-backed files.
    fs::current_path(otherDir.path());

    REQUIRE(servedBytes(resultOf(call(*server, modernRequest(1, "resources/read", uriParams("skill://git-workflow/SKILL.md"))))) == kGitSkillMarkdown);
    REQUIRE(servedBytes(resultOf(call(*server, modernRequest(2, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md"))))) == reviewContent);
    REQUIRE(servedBytes(resultOf(call(*server, modernRequest(3, "resources/read", uriParams("skill://git-workflow/assets/large.txt"))))) == largeContent);
  }

  REQUIRE(warnings->count() == 0);
}

TEST_CASE("SKL-07: disk-backed reads refuse a hidden-directory symlink swap or non-directory intermediate inside the same root", "[ext][ext_skills][SKL-N-811]")
{
  const TemporaryDirectory directory;

  const std::string reviewContent = "# Review\n\nTwo approvals.\n";
  const std::string notesContent = "# Notes\n\nOriginal notes.\n";

  directory.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  directory.write("git-workflow/references/REVIEW.md", reviewContent);
  directory.write("pdf-processing/SKILL.md", kPdfSkillMarkdown);
  directory.write("pdf-processing/docs/notes.md", notesContent);
  directory.write(".git/REVIEW.md", reviewContent);

  const auto warnings = std::make_shared<WarningLog>();
  skills::SkillCatalogOptions options;
  options.onWarning = [warnings](const skills::SkillWarning &warning) -> void
  {
    const std::scoped_lock lock(warnings->mutex);
    warnings->warnings.push_back(warning);
  };
  skills::SkillCatalog catalog(std::move(options));
  catalog.addDirectory(directory.path());
  const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

  // Hidden directories are never registered or directly readable.
  const mcp::jsonrpc::Response hiddenRead = call(*server, modernRequest(1, "resources/read", uriParams("skill://.git/REVIEW.md")));
  REQUIRE(errorCodeOf(hiddenRead) == kInvalidParams);

  // Replacing an intermediate directory with a regular file fails closed.
  fs::remove_all(directory.path() / "pdf-processing" / "docs");
  directory.write("pdf-processing/docs", "not a directory\n");
  const mcp::jsonrpc::Response fileAsDir = call(*server, modernRequest(2, "resources/read", uriParams("skill://pdf-processing/docs/notes.md")));
  REQUIRE(errorCodeOf(fileAsDir) == kInternalError);
  std::size_t expectedWarnings = 1;

  // Replacing an intermediate directory with a symlink to a hidden directory inside the same root (same bytes & digest) fails closed.
  fs::remove_all(directory.path() / "git-workflow" / "references");
#if !defined(_WIN32)
  fs::create_directory_symlink(directory.path() / ".git", directory.path() / "git-workflow" / "references");
  const mcp::jsonrpc::Response hiddenSwap = call(*server, modernRequest(3, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md")));
  REQUIRE(errorCodeOf(hiddenSwap) == kInternalError);
  ++expectedWarnings;
#else
  std::error_code symlinkError;
  fs::create_directory_symlink(directory.path() / ".git", directory.path() / "git-workflow" / "references", symlinkError);
  if (!symlinkError)
  {
    const mcp::jsonrpc::Response hiddenSwap = call(*server, modernRequest(3, "resources/read", uriParams("skill://git-workflow/references/REVIEW.md")));
    REQUIRE(errorCodeOf(hiddenSwap) == kInternalError);
    ++expectedWarnings;
  }
#endif

  // Unmodified sibling file still reads cleanly.
  REQUIRE(servedBytes(resultOf(call(*server, modernRequest(4, "resources/read", uriParams("skill://git-workflow/SKILL.md"))))) == kGitSkillMarkdown);
  REQUIRE(warnings->count() == expectedWarnings);
}

// Windows has two kinds of directory link. A symbolic link needs a privilege (or Developer
// Mode) to create; a junction does not, so any local user can plant one. Both are reparse
// points and both must be refused. These cases run on Windows only.
TEST_CASE("SKL-07: on Windows, registration refuses junctions and symbolic links inside a skill and never walks a junction", "[ext][ext_skills][SKL-N-820]")
{
#if defined(_WIN32)
  const TemporaryDirectory outside;
  outside.write("secret.md", "secret\n");
  outside.write("docs/secret.md", "secret\n");
  outside.write("elsewhere/hidden-skill/SKILL.md", "---\nname: hidden-skill\ndescription: Behind a directory link\n---\n");

  SECTION("a junction inside a skill")
  {
    const TemporaryDirectory tree;
    tree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
    const WindowsLink link = WindowsLink::junction(tree.path() / "git-workflow" / "references", outside.path() / "docs");
    skills::SkillCatalog catalog;
    REQUIRE_THROWS_AS(catalog.addDirectory(tree.path()), std::invalid_argument);
    REQUIRE(catalog.skills().empty());
    REQUIRE_FALSE(catalog.readFile("skill://git-workflow/references/secret.md").has_value());
  }

  SECTION("a junction outside every skill is skipped and the skill behind it is not registered")
  {
    const TemporaryDirectory tree;
    tree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
    const WindowsLink link = WindowsLink::junction(tree.path() / "elsewhere", outside.path() / "elsewhere");
    WarningLog log;
    skills::SkillCatalog catalog(log.options());
    catalog.addDirectory(tree.path());
    REQUIRE(catalog.skills().size() == 1);
    REQUIRE_FALSE(catalog.findSkill("skill://elsewhere/hidden-skill/SKILL.md").has_value());
    REQUIRE_FALSE(catalog.readFile("skill://elsewhere/hidden-skill/SKILL.md").has_value());
    REQUIRE(log.paths() == std::set<std::string> {"elsewhere"});
  }

  SECTION("a skills directory that is itself a junction")
  {
    const TemporaryDirectory real;
    real.write("git-workflow/SKILL.md", kGitSkillMarkdown);
    const TemporaryDirectory holder;
    const WindowsLink link = WindowsLink::junction(holder.path() / "skills", real.path());
    skills::SkillCatalog catalog;
    REQUIRE_THROWS(catalog.addDirectory(link.path()));
    REQUIRE(catalog.skills().empty());
  }

  SECTION("symbolic links inside a skill")
  {
    if (!WindowsLink::symbolicLinksAvailable())
    {
      WARN("this account may not create symbolic links; the symbolic link cases did not run");
      return;
    }
    const TemporaryDirectory fileTree;
    fileTree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
    const WindowsLink fileLink = WindowsLink::fileSymlink(fileTree.path() / "git-workflow" / "link.md", outside.path() / "secret.md");
    skills::SkillCatalog linkedFile;
    REQUIRE_THROWS_AS(linkedFile.addDirectory(fileTree.path()), std::invalid_argument);
    REQUIRE(linkedFile.skills().empty());

    const TemporaryDirectory directoryTree;
    directoryTree.write("git-workflow/SKILL.md", kGitSkillMarkdown);
    const WindowsLink directoryLink = WindowsLink::directorySymlink(directoryTree.path() / "git-workflow" / "references", outside.path() / "docs");
    skills::SkillCatalog linkedDirectory;
    REQUIRE_THROWS_AS(linkedDirectory.addDirectory(directoryTree.path()), std::invalid_argument);
    REQUIRE(linkedDirectory.skills().empty());
    REQUIRE_FALSE(linkedDirectory.readFile("skill://git-workflow/references/secret.md").has_value());
  }

  // Nothing behind a link was touched.
  REQUIRE(fs::exists(outside.path() / "docs" / "secret.md"));
  REQUIRE(fs::exists(outside.path() / "elsewhere" / "hidden-skill" / "SKILL.md"));
#else
  SUCCEED("Windows only");
#endif
}

TEST_CASE("SKL-07: on Windows, disk-backed reads refuse a directory swapped for a junction or symbolic link and a file swapped for a symbolic link", "[ext][ext_skills][SKL-N-821]")
{
#if defined(_WIN32)
  const TemporaryDirectory outside;
  const TemporaryDirectory directory;

  const std::string reviewContent = "# Review\n\nTwo approvals.\n";
  const std::string notesContent = "# Notes\n\nOriginal notes.\n";
  const std::string guideContent = "# Guide\n\nUse the template.\n";

  directory.write("git-workflow/SKILL.md", kGitSkillMarkdown);
  directory.write("git-workflow/references/REVIEW.md", reviewContent);
  directory.write("pdf-processing/SKILL.md", kPdfSkillMarkdown);
  directory.write("pdf-processing/notes.md", notesContent);
  directory.write("pdf-processing/docs/guide.md", guideContent);
  directory.write(".git/REVIEW.md", reviewContent);

  // The same bytes outside the root, so size and digest would still match.
  outside.write("references/REVIEW.md", reviewContent);
  outside.write("notes.md", notesContent);
  outside.write("docs/guide.md", guideContent);

  const auto warnings = std::make_shared<WarningLog>();
  skills::SkillCatalogOptions options;
  options.onWarning = [warnings](const skills::SkillWarning &warning) -> void
  {
    const std::scoped_lock lock(warnings->mutex);
    warnings->warnings.push_back(warning);
  };
  skills::SkillCatalog catalog(std::move(options));
  catalog.addDirectory(directory.path());
  const auto server = makeServer(skills::SkillsServer(std::move(catalog)));

  const auto read = [&server](std::int64_t id, std::string_view uri) -> mcp::jsonrpc::Response { return call(*server, modernRequest(id, "resources/read", uriParams(uri))); };

  // Before any swap the file is served.
  REQUIRE(servedBytes(resultOf(read(1, "skill://git-workflow/references/REVIEW.md"))) == reviewContent);
  std::size_t expectedWarnings = 0;

  const fs::path references = directory.path() / "git-workflow" / "references";
  fs::remove_all(references);
  {
    // 1. Intermediate directory swapped for a junction that leaves the root.
    const WindowsLink link = WindowsLink::junction(references, outside.path() / "references");
    REQUIRE(errorCodeOf(read(2, "skill://git-workflow/references/REVIEW.md")) == kInternalError);
    ++expectedWarnings;
  }
  {
    // 2. The same directory swapped for a junction to a hidden directory inside the root.
    const WindowsLink link = WindowsLink::junction(references, directory.path() / ".git");
    REQUIRE(errorCodeOf(read(3, "skill://git-workflow/references/REVIEW.md")) == kInternalError);
    ++expectedWarnings;
  }

  if (WindowsLink::symbolicLinksAvailable())
  {
    // 3. Intermediate directory swapped for a directory symbolic link.
    const fs::path docs = directory.path() / "pdf-processing" / "docs";
    fs::remove_all(docs);
    const WindowsLink directoryLink = WindowsLink::directorySymlink(docs, outside.path() / "docs");
    REQUIRE(errorCodeOf(read(4, "skill://pdf-processing/docs/guide.md")) == kInternalError);
    ++expectedWarnings;

    // 4. File swapped for a file symbolic link.
    const fs::path notes = directory.path() / "pdf-processing" / "notes.md";
    fs::remove(notes);
    const WindowsLink fileLink = WindowsLink::fileSymlink(notes, outside.path() / "notes.md");
    REQUIRE(errorCodeOf(read(5, "skill://pdf-processing/notes.md")) == kInternalError);
    ++expectedWarnings;
  }
  else
  {
    WARN("this account may not create symbolic links; the symbolic link cases did not run");
  }

  // An untouched file is still served, and every refusal was reported once.
  REQUIRE(servedBytes(resultOf(read(6, "skill://git-workflow/SKILL.md"))) == kGitSkillMarkdown);
  REQUIRE(warnings->count() == expectedWarnings);

  // Nothing behind a link was touched.
  REQUIRE(fs::exists(outside.path() / "references" / "REVIEW.md"));
  REQUIRE(fs::exists(outside.path() / "notes.md"));
  REQUIRE(fs::exists(outside.path() / "docs" / "guide.md"));
  REQUIRE(fs::exists(directory.path() / ".git" / "REVIEW.md"));
#else
  SUCCEED("Windows only");
#endif
}

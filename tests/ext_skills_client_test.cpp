// SKL Skills extension, client side (rows SKL-09 to SKL-13): SkillsClient
// against real servers over an in-process bridge that records every request,
// can tamper with responses, and validates every 2026-07-28 skills result
// against the vendored ext-skills schema.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <jsoncons/json.hpp>
#include <mcp/client/client.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/ext/skills/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/resources_capability.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/schema/format_diagnostics.hpp>
#include <mcp/schema/validator.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/server/streamable_http_server_runner_options.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/transport.hpp>

namespace
{

using mcp::jsonrpc::JsonValue;
namespace skills = mcp::ext::skills;

const std::string kGitSkillMarkdown = "---\nname: git-workflow\ndescription: Follow this team's Git conventions\nversion: 1.0\n---\n\n# Git workflow\n";
const std::string kReview = "# Review\n\nTwo approvals.\n";
const std::string kBinaryAsset("\x89PNG\x00\xFF\xFE", 7);
const std::string kPdfSkillMarkdown =
  "---\nname: pdf-processing\ndescription: Extract, fill, and assemble PDF documents\n---\n\n# PDF processing\n\nChoose the matching template from `templates/`.\n";

constexpr std::string_view kGitUri = "skill://git-workflow/SKILL.md";
constexpr std::string_view kReviewUri = "skill://git-workflow/references/REVIEW.md";

auto fixtureFiles(const std::string &gitMarkdown = kGitSkillMarkdown) -> std::vector<skills::SkillFile>
{
  return {
    {"git-workflow/SKILL.md", gitMarkdown},
    {"git-workflow/references/REVIEW.md", kReview},
    {"git-workflow/assets/logo.bin", kBinaryAsset},
    {"pdf-processing/SKILL.md", kPdfSkillMarkdown},
    {"pdf-processing/templates/invoice.md", "# Invoice\n\nCustomer:\nAmount:\n"},
    {"pdf-processing/templates/purchase-order.md", "# Purchase order\n\nSupplier:\nItems:\n"},
    {"pdf-processing/templates/regional/eu.md", "# EU\n"},
  };
}

auto resourcesOnlyConfiguration() -> mcp::server::ServerConfiguration
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, std::nullopt, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("skills-client-test-server", "1.0.0");
  return configuration;
}

auto makeSkillsServer(skills::SkillCatalog catalog, skills::SkillsServerOptions options = {}) -> std::shared_ptr<mcp::server::Server>
{
  const skills::SkillsServer skillsServer(std::move(catalog), std::move(options));
  mcp::server::ServerConfiguration configuration = resourcesOnlyConfiguration();
  skillsServer.declare(configuration.capabilities);
  auto server = mcp::server::Server::create(std::move(configuration));
  skillsServer.attach(*server);
  return server;
}

auto fixtureServer(skills::SkillsServerOptions options = {}) -> std::shared_ptr<mcp::server::Server>
{
  skills::SkillCatalog catalog;
  catalog.addFiles(fixtureFiles());
  return makeSkillsServer(std::move(catalog), std::move(options));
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

auto schemaDefinitionFor(std::string_view method) -> std::optional<std::string>
{
  if (method == "skills/list")
  {
    return "ListSkillsResult";
  }
  if (method == "skills/get")
  {
    return "GetSkillResult";
  }
  if (method == "resources/directory/read")
  {
    return "ReadResourceDirectoryResult";
  }
  if (method == "resources/read")
  {
    return "ReadResourceResult";
  }
  return std::nullopt;
}

/// In-process transport from a client to a real server: records requests,
/// can answer or tamper with responses, and schema-checks modern results.
class BridgeTransport final : public mcp::transport::Transport
{
public:
  using Override = std::function<std::optional<mcp::jsonrpc::Response>(const mcp::jsonrpc::Request &)>;
  using Mutator = std::function<void(const mcp::jsonrpc::Request &, mcp::jsonrpc::Response &)>;

  BridgeTransport(std::weak_ptr<mcp::client::Client> client, std::shared_ptr<mcp::server::Server> server)
    : client_(std::move(client))
    , server_(std::move(server))
  {
  }

  auto attach(std::weak_ptr<mcp::lifecycle::Session> /*session*/) -> void override {}

  auto start() -> void override { running_.store(true); }

  auto stop() -> void override { running_.store(false); }

  auto isRunning() const noexcept -> bool override { return running_.load(); }

  auto send(mcp::jsonrpc::Message message) -> void override
  {
    if (std::holds_alternative<mcp::jsonrpc::Notification>(message))
    {
      server_->handleNotification(mcp::jsonrpc::RequestContext {}, std::get<mcp::jsonrpc::Notification>(message));
      return;
    }
    if (!std::holds_alternative<mcp::jsonrpc::Request>(message))
    {
      return;
    }

    const auto &request = std::get<mcp::jsonrpc::Request>(message);
    Override answer;
    Mutator mutate;
    {
      const std::scoped_lock lock(mutex_);
      requests_.push_back(request);
      answer = override_;
      mutate = mutator_;
    }

    std::optional<mcp::jsonrpc::Response> response = answer ? answer(request) : std::nullopt;
    if (!response.has_value())
    {
      response = server_->handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
      checkSchema(request, *response);
    }
    if (mutate)
    {
      mutate(request, *response);
    }

    const auto client = client_.lock();
    if (client)
    {
      std::visit([&client](const auto &typed) -> void { client->handleMessage(mcp::jsonrpc::RequestContext {}, mcp::jsonrpc::Message {typed}); }, *response);
    }
  }

  auto setOverride(Override answer) -> void
  {
    const std::scoped_lock lock(mutex_);
    override_ = std::move(answer);
  }

  auto setMutator(Mutator mutate) -> void
  {
    const std::scoped_lock lock(mutex_);
    mutator_ = std::move(mutate);
  }

  [[nodiscard]] auto requestsFor(std::string_view method) const -> std::vector<mcp::jsonrpc::Request>
  {
    const std::scoped_lock lock(mutex_);
    std::vector<mcp::jsonrpc::Request> matching;
    for (const auto &request : requests_)
    {
      if (request.method == method)
      {
        matching.push_back(request);
      }
    }
    return matching;
  }

  [[nodiscard]] auto count(std::string_view method) const -> std::size_t { return requestsFor(method).size(); }

  [[nodiscard]] auto schemaFailures() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return schemaFailures_;
  }

  [[nodiscard]] auto schemaChecks() const -> std::size_t
  {
    const std::scoped_lock lock(mutex_);
    return schemaChecks_;
  }

private:
  auto checkSchema(const mcp::jsonrpc::Request &request, const mcp::jsonrpc::Response &response) -> void
  {
    const std::optional<std::string> definition = schemaDefinitionFor(request.method);
    const bool modern = request.params.has_value() && request.params->contains("_meta");
    if (!definition.has_value() || !modern || !std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response))
    {
      return;
    }

    JsonValue schema = skillsSchema();
    schema["$ref"] = "#/$defs/" + *definition;
    const JsonValue &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;
    const mcp::schema::ValidationResult validation = mcp::schema::Validator::validateInstanceAgainstSchema(schema, result);
    const std::scoped_lock lock(mutex_);
    ++schemaChecks_;
    if (!validation.valid)
    {
      schemaFailures_.push_back(*definition + ": " + mcp::schema::formatDiagnostics(validation));
    }
  }

  mutable std::mutex mutex_;
  std::weak_ptr<mcp::client::Client> client_;
  std::shared_ptr<mcp::server::Server> server_;
  std::atomic<bool> running_ {false};
  std::vector<mcp::jsonrpc::Request> requests_;
  Override override_;
  Mutator mutator_;
  std::vector<std::string> schemaFailures_;
  std::size_t schemaChecks_ = 0;
};

enum class Mode : std::uint8_t
{
  kModern,
  kLegacy,
};

/// A connected client and its SkillsClient; stops the client on scope exit.
class Harness
{
public:
  Harness(Mode mode, std::shared_ptr<mcp::server::Server> server, std::string label = "docs-server", skills::SkillsClientOptions clientOptions = {})
    : client_(mcp::client::Client::create())
  {
    if (mode == Mode::kModern)
    {
      client_->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    }
    transport_ = std::make_shared<BridgeTransport>(client_, std::move(server));
    client_->attachTransport(transport_);
    client_->start();
    if (mode == Mode::kLegacy)
    {
      static_cast<void>(client_->initialize().get());
    }
    else
    {
      static_cast<void>(client_->discover());
    }
    skills_ = std::make_unique<skills::SkillsClient>(client_, std::move(label), clientOptions);
  }
  ~Harness()
  {
    CHECK(transport_->schemaFailures().empty());
    client_->stop();
  }

  Harness(const Harness &) = delete;
  auto operator=(const Harness &) -> Harness & = delete;
  Harness(Harness &&) = delete;
  auto operator=(Harness &&) -> Harness & = delete;

  [[nodiscard]] auto skills() const -> const skills::SkillsClient & { return *skills_; }
  [[nodiscard]] auto transport() const -> BridgeTransport & { return *transport_; }

  [[nodiscard]] auto skill(std::string_view uri) const -> skills::RemoteSkill { return skills_->getSkill(std::string(uri)).skill; }

private:
  std::shared_ptr<mcp::client::Client> client_;
  std::shared_ptr<BridgeTransport> transport_;
  std::unique_ptr<skills::SkillsClient> skills_;
};

auto successResult(mcp::jsonrpc::Response &response) -> JsonValue &
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result;
}

auto requestedUri(const mcp::jsonrpc::Request &request) -> std::string
{
  return request.params.has_value() && request.params->contains("uri") ? (*request.params)["uri"].as<std::string>() : std::string();
}

auto failureOf(const std::function<void()> &action) -> std::optional<skills::SkillVerificationFailure>
{
  try
  {
    action();
  }
  catch (const skills::SkillVerificationError &error)
  {
    return error.failure();
  }
  return std::nullopt;
}

/// Counts the reads of a dynamic skill; its description can drift.
struct CountedDynamicSkill
{
  std::atomic<int> reads {0};
  std::atomic<bool> drifted {false};
};

/// A generated skill whose callback holds the counter state by shared_ptr.
auto countedSkill(const std::shared_ptr<CountedDynamicSkill> &state) -> skills::DynamicSkill
{
  skills::DynamicSkill daily;
  daily.skillPath = "reports/daily";
  daily.readFile = [state](std::string_view path) -> std::optional<std::string>
  {
    ++state->reads;
    if (path == "SKILL.md")
    {
      const std::string description = state->drifted.load() ? "Changed after approval" : "Assemble today's report";
      return "---\nname: daily\ndescription: " + description + "\n---\n\n# Daily\n";
    }
    if (path == "data/today.md")
    {
      return std::string("# Today\n");
    }
    return std::nullopt;
  };
  return daily;
}

/// Warnings of a catalog, shared with its callback.
struct SharedWarnings
{
  std::mutex mutex;
  std::vector<std::string> paths;

  /// Catalog options limited to @p limit bytes per message, reporting to @p log.
  static auto options(const std::shared_ptr<SharedWarnings> &log, std::size_t limit) -> skills::SkillCatalogOptions
  {
    skills::SkillCatalogOptions options;
    options.maxMessageSizeBytes = limit;
    options.onWarning = [log](const skills::SkillWarning &warning) -> void
    {
      const std::scoped_lock lock(log->mutex);
      log->paths.push_back(warning.path);
    };
    return options;
  }

  auto snapshot() -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex);
    return paths;
  }
};

const std::string kLargeAsset(3000, '\xFF');  // 4000 bytes as base64
constexpr std::string_view kLargeAssetSkillUri = "skill://large-asset/SKILL.md";

auto largeAssetFiles() -> std::vector<skills::SkillFile>
{
  return {
    {"large-asset/SKILL.md", "---\nname: large-asset\ndescription: Carries a binary file of 3000 bytes\n---\n"},
    {"large-asset/assets/blob.bin", kLargeAsset},
  };
}

/// A Skills server behind a Streamable HTTP runner on 127.0.0.1 and a
/// 2026-07-28 client connected to it; both transports are limited to
/// @p limit bytes per message. Stops both on scope exit.
class HttpHarness
{
public:
  HttpHarness(const skills::SkillsServer &skillsServer, std::size_t limit)
  {
    mcp::server::StreamableHttpServerRunnerOptions options;
    options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    options.transportOptions.http.endpoint.path = "/mcp";
    options.transportOptions.http.endpoint.port = 0;
    options.transportOptions.http.limits.maxMessageSizeBytes = limit;
    runner_ = std::make_unique<mcp::server::StreamableHttpServerRunner>(
      [skillsServer]() -> std::shared_ptr<mcp::server::Server>
      {
        mcp::server::ServerConfiguration configuration = resourcesOnlyConfiguration();
        skillsServer.declare(configuration.capabilities);
        auto server = mcp::server::Server::create(std::move(configuration));
        skillsServer.attach(*server);
        return server;
      },
      std::move(options));
    runner_->start();

    client_ = mcp::client::Client::create();
    client_->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    mcp::transport::http::HttpClientOptions clientOptions;
    clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(runner_->localPort()) + "/mcp";
    clientOptions.limits.maxMessageSizeBytes = limit;
    client_->connectHttp(clientOptions);
    client_->start();
    static_cast<void>(client_->discover());
    skills_ = std::make_unique<skills::SkillsClient>(client_, "http-server");
  }

  ~HttpHarness()
  {
    client_->stop();
    runner_->stop();
  }

  HttpHarness(const HttpHarness &) = delete;
  auto operator=(const HttpHarness &) -> HttpHarness & = delete;
  HttpHarness(HttpHarness &&) = delete;
  auto operator=(HttpHarness &&) -> HttpHarness & = delete;

  [[nodiscard]] auto skills() const -> const skills::SkillsClient & { return *skills_; }

private:
  std::unique_ptr<mcp::server::StreamableHttpServerRunner> runner_;
  std::shared_ptr<mcp::client::Client> client_;
  std::unique_ptr<skills::SkillsClient> skills_;
};

/// Makes the server of @p harness serve one hand-made skill: skills/get
/// answers @p entry and resources/read of its SKILL.md answers @p markdown.
auto scriptSkill(const Harness &harness, const JsonValue &entry, const std::string &markdown) -> void
{
  const std::string uri = entry["uri"].as<std::string>();
  harness.transport().setOverride(
    [entry, uri, markdown](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method == "skills/get" && requestedUri(request) == uri)
      {
        JsonValue result = JsonValue::parse(R"({"resultType": "complete", "ttlMs": 0, "cacheScope": "private"})");
        result["skill"] = entry;
        return mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, std::move(result))};
      }
      if (request.method == "resources/read" && requestedUri(request) == uri)
      {
        JsonValue result = JsonValue::parse(R"({"resultType": "complete", "ttlMs": 0, "cacheScope": "private", "contents": []})");
        JsonValue content = JsonValue::object();
        content["uri"] = uri;
        content["mimeType"] = "text/markdown";
        content["text"] = markdown;
        result["contents"].push_back(std::move(content));
        return mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, std::move(result))};
      }
      return std::nullopt;
    });
}

}  // namespace

// ---------------------------------------------------------------------------
// SKL-09 gating on the advertisement
// ---------------------------------------------------------------------------

TEST_CASE("SKL-09: skills calls follow the server's advertisement", "[ext][ext_skills][SKL-P-090]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const Harness harness(mode, fixtureServer());
    REQUIRE(harness.skills().supported());
    REQUIRE_FALSE(harness.skills().directoryRead());

    const skills::SkillListPage listing = harness.skills().listAllSkills();
    REQUIRE(listing.skills.size() == 2);
    REQUIRE(listing.skills[0].entry.uri == kGitUri);
    REQUIRE(listing.skills[1].entry.uri == "skill://pdf-processing/SKILL.md");
    REQUIRE(listing.cacheControl.has_value() == (mode == Mode::kModern));
    REQUIRE(harness.transport().count("skills/list") == 1);

    const skills::SkillGetResult got = harness.skills().getSkill(std::string(kGitUri));
    REQUIRE(got.skill.entry.toJson() == listing.skills[0].entry.toJson());
    REQUIRE(harness.transport().count("skills/get") == 1);
    // Every 2026-07-28 skills result was schema-checked by the bridge.
    REQUIRE(harness.transport().schemaChecks() == (mode == Mode::kModern ? 2U : 0U));
    REQUIRE(harness.transport().schemaFailures().empty());
  }
}

TEST_CASE("SKL-09: nothing is sent to a server that did not advertise skills", "[ext][ext_skills][SKL-N-090]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    // A plain server with a resource that merely looks like a skill.
    auto server = mcp::server::Server::create(resourcesOnlyConfiguration());
    mcp::server::ResourceDefinition fake;
    fake.uri = "skill://fake/SKILL.md";
    fake.name = "fake";
    server->registerResource(fake,
                             [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                             { return {mcp::server::ResourceContent::text(context.uri, "---\nname: fake\ndescription: Not a skill\n---\n")}; });

    const Harness harness(mode, server);
    REQUIRE_FALSE(harness.skills().supported());
    REQUIRE_THROWS_AS(harness.skills().listSkills(), skills::SkillsUnsupportedError);
    REQUIRE_THROWS_AS(harness.skills().listAllSkills(), skills::SkillsUnsupportedError);
    REQUIRE_THROWS_AS(harness.skills().getSkill("skill://fake/SKILL.md"), skills::SkillsUnsupportedError);

    skills::RemoteSkill fabricated;
    fabricated.entry =
      skills::Skill::fromJson(JsonValue::parse(R"({"uri": "skill://fake/SKILL.md", "frontmatter": {"name": "fake", "description": "Not a skill"}, "resources": "dynamic"})"));
    fabricated.key = harness.skills().keyFor(fabricated.entry);
    REQUIRE_THROWS_AS(harness.skills().readSkillFile(fabricated), skills::SkillsUnsupportedError);
    REQUIRE_THROWS_AS(harness.skills().readDirectory("skill://fake"), skills::SkillsUnsupportedError);

    REQUIRE(harness.transport().count("skills/list") == 0);
    REQUIRE(harness.transport().count("skills/get") == 0);
    REQUIRE(harness.transport().count("resources/read") == 0);
    REQUIRE(harness.transport().count("resources/directory/read") == 0);
  }
}

TEST_CASE("SKL-09: directory reads go to a server that advertised directoryRead", "[ext][ext_skills][SKL-P-091]")
{
  skills::SkillsServerOptions options;
  options.directoryRead = true;
  options.pageSize = 2;
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const Harness harness(mode, fixtureServer(options));
    REQUIRE(harness.skills().directoryRead());

    const skills::SkillDirectoryListing listing = harness.skills().readDirectory("skill://pdf-processing/templates");
    REQUIRE(listing.resources.size() == 3);
    REQUIRE(listing.resources[0].name == "invoice.md");
    REQUIRE(listing.resources[0].size == 29U);
    REQUIRE(listing.resources[2].isDirectory());
    REQUIRE(listing.cacheControl.has_value() == (mode == Mode::kModern));
    // Three children in pages of two: both pages were requested.
    REQUIRE(harness.transport().count("resources/directory/read") == 2);
  }
}

TEST_CASE("SKL-09: no directory read without the directoryRead setting", "[ext][ext_skills][SKL-N-091]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const Harness harness(mode, fixtureServer());
    REQUIRE(harness.skills().supported());
    REQUIRE_FALSE(harness.skills().directoryRead());
    REQUIRE_THROWS_AS(harness.skills().readDirectory("skill://pdf-processing/templates"), skills::SkillsUnsupportedError);
    REQUIRE(harness.transport().count("resources/directory/read") == 0);
  }
}

// ---------------------------------------------------------------------------
// SKL-10 size, digest and manifest membership
// ---------------------------------------------------------------------------

TEST_CASE("SKL-10: a listed file is returned only after its size and digest match", "[ext][ext_skills][SKL-P-100]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const Harness harness(mode, fixtureServer());
    const skills::RemoteSkill git = harness.skill(kGitUri);

    const skills::SkillFileContent review = harness.skills().readSkillFile(git, "references/REVIEW.md");
    REQUIRE(review.uri == kReviewUri);
    REQUIRE(review.bytes == kReview);
    REQUIRE(review.verified);
    REQUIRE(review.mimeType == std::optional<std::string>("text/markdown"));
    REQUIRE_FALSE(review.frontmatter.has_value());

    const skills::SkillFileContent logo = harness.skills().readSkillFile(git, "assets/logo.bin");
    REQUIRE(logo.bytes == kBinaryAsset);
    REQUIRE(logo.verified);

    // Other spellings of a listed file resolve to the manifest's URI.
    REQUIRE(harness.skills().readSkillFile(git, "./references/REVIEW.md#top").uri == kReviewUri);
    REQUIRE(harness.skills().readSkillFile(git, "references/%52EVIEW.md").uri == kReviewUri);
    REQUIRE(harness.skills().readSkillFile(git, std::string(kReviewUri)).bytes == kReview);
    for (const auto &request : harness.transport().requestsFor("resources/read"))
    {
      const std::string uri = requestedUri(request);
      REQUIRE((uri == kReviewUri || uri == "skill://git-workflow/assets/logo.bin"));
    }
  }
}

TEST_CASE("SKL-10: a file with a tampered byte is refused", "[ext][ext_skills][SKL-N-100]")
{
  const Harness harness(Mode::kModern, fixtureServer());
  const skills::RemoteSkill git = harness.skill(kGitUri);
  harness.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method == "resources/read" && requestedUri(request) == kReviewUri)
      {
        successResult(response)["contents"][0]["text"] = "# Review\n\nTwo approvalS.\n";
      }
    });

  std::optional<skills::SkillFileContent> returned;
  const std::optional<skills::SkillVerificationFailure> failure = failureOf([&]() -> void { returned = harness.skills().readSkillFile(git, "references/REVIEW.md"); });
  REQUIRE(failure == skills::SkillVerificationFailure::kDigest);
  REQUIRE_FALSE(returned.has_value());
}

TEST_CASE("SKL-10: a file of the wrong size is refused", "[ext][ext_skills][SKL-N-101]")
{
  const Harness harness(Mode::kLegacy, fixtureServer());
  const skills::RemoteSkill git = harness.skill(kGitUri);
  harness.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method == "resources/read" && requestedUri(request) == kReviewUri)
      {
        successResult(response)["contents"][0]["text"] = kReview + "!";
      }
    });

  std::optional<skills::SkillFileContent> returned;
  const std::optional<skills::SkillVerificationFailure> failure = failureOf([&]() -> void { returned = harness.skills().readSkillFile(git, "references/REVIEW.md"); });
  REQUIRE(failure == skills::SkillVerificationFailure::kSize);
  REQUIRE_FALSE(returned.has_value());
}

TEST_CASE("SKL-10: a file outside the held manifest is refused before any request", "[ext][ext_skills][SKL-N-102]")
{
  const Harness harness(Mode::kModern, fixtureServer());
  const skills::RemoteSkill git = harness.skill(kGitUri);
  for (const std::string reference :
       {"references/MISSING.md", "../pdf-processing/SKILL.md", "references/../../pdf-processing/SKILL.md", "/etc/passwd", "skill://pdf-processing/SKILL.md", "references", ""})
  {
    CAPTURE(reference);
    REQUIRE(failureOf([&]() -> void { static_cast<void>(harness.skills().readSkillFile(git, reference)); }) == skills::SkillVerificationFailure::kUnlisted);
  }
  REQUIRE(harness.transport().count("resources/read") == 0);
}

// ---------------------------------------------------------------------------
// SKL-11 frontmatter verification
// ---------------------------------------------------------------------------

TEST_CASE("SKL-11: SKILL.md is returned with frontmatter equal to the entry", "[ext][ext_skills][SKL-P-110]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const Harness harness(mode, fixtureServer());
    // A peer that renders `version: 1.0` as the JSON number 1.0 still matches.
    harness.transport().setMutator(
      [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
      {
        if (request.method == "skills/get")
        {
          successResult(response)["skill"]["frontmatter"]["version"] = 1.0;
        }
      });
    const skills::RemoteSkill git = harness.skill(kGitUri);
    REQUIRE(git.entry.frontmatter["version"].is_double());

    const skills::SkillFileContent manifest = harness.skills().readSkillFile(git);
    REQUIRE(manifest.verified);
    REQUIRE(manifest.bytes == kGitSkillMarkdown);
    REQUIRE(manifest.frontmatter.has_value());
    REQUIRE(skills::frontmatterDifferences(git.entry.frontmatter, *manifest.frontmatter).empty());
    REQUIRE((*manifest.frontmatter)["name"].as<std::string>() == "git-workflow");
    REQUIRE(manifest.body == std::optional<std::string>("\n# Git workflow\n"));
  }
}

TEST_CASE("SKL-11: a SKILL.md whose frontmatter differs from the entry is refused", "[ext][ext_skills][SKL-N-110]")
{
  const Harness harness(Mode::kModern, fixtureServer());
  harness.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method == "skills/list")
      {
        successResult(response)["skills"][0]["frontmatter"]["description"] = "Approved text that SKILL.md does not contain";
      }
    });
  const skills::SkillListPage listing = harness.skills().listAllSkills();
  REQUIRE(listing.skills[0].entry.uri == kGitUri);

  std::optional<skills::SkillFileContent> returned;
  REQUIRE(failureOf([&]() -> void { returned = harness.skills().readSkillFile(listing.skills[0]); }) == skills::SkillVerificationFailure::kFrontmatter);
  REQUIRE_FALSE(returned.has_value());

  // A generated skill whose SKILL.md drifted from its published entry.
  const auto counted = std::make_shared<CountedDynamicSkill>();
  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(countedSkill(counted));
  const Harness dynamicHarness(Mode::kLegacy, makeSkillsServer(std::move(catalog)));
  const skills::RemoteSkill daily = dynamicHarness.skill("skill://reports/daily/SKILL.md");
  REQUIRE(daily.entry.dynamic);
  counted->drifted.store(true);
  REQUIRE(failureOf([&]() -> void { static_cast<void>(dynamicHarness.skills().readSkillFile(daily)); }) == skills::SkillVerificationFailure::kFrontmatter);
}

// ---------------------------------------------------------------------------
// SKL-12 lazy retrieval
// ---------------------------------------------------------------------------

TEST_CASE("SKL-12: nothing is fetched on connect, list or get", "[ext][ext_skills][SKL-N-120]")
{
  for (const Mode mode : {Mode::kModern, Mode::kLegacy})
  {
    CAPTURE(mode == Mode::kModern);
    const auto counted = std::make_shared<CountedDynamicSkill>();
    skills::SkillCatalog catalog;
    catalog.addFiles(fixtureFiles());
    catalog.addDynamicSkill(countedSkill(counted));
    REQUIRE(counted->reads.load() == 1);  // the SKILL.md read at registration

    skills::SkillsServerOptions options;
    options.directoryRead = true;
    const Harness harness(mode, makeSkillsServer(std::move(catalog), options));
    const skills::SkillListPage listing = harness.skills().listAllSkills();
    REQUIRE(listing.skills.size() == 3);
    for (const skills::RemoteSkill &skill : listing.skills)
    {
      static_cast<void>(harness.skills().getSkill(skill.entry.uri));
    }

    REQUIRE(harness.transport().count("resources/read") == 0);
    REQUIRE(harness.transport().count("resources/directory/read") == 0);
    REQUIRE(counted->reads.load() == 1);
  }
}

TEST_CASE("SKL-12: a file is fetched only when it is read", "[ext][ext_skills][SKL-P-120]")
{
  const auto counted = std::make_shared<CountedDynamicSkill>();
  skills::SkillCatalog catalog;
  catalog.addFiles(fixtureFiles());
  catalog.addDynamicSkill(countedSkill(counted));
  const Harness harness(Mode::kModern, makeSkillsServer(std::move(catalog)));
  const skills::RemoteSkill git = harness.skill(kGitUri);
  const skills::RemoteSkill daily = harness.skill("skill://reports/daily/SKILL.md");

  static_cast<void>(harness.skills().readSkillFile(git, "references/REVIEW.md"));
  const std::vector<mcp::jsonrpc::Request> reads = harness.transport().requestsFor("resources/read");
  REQUIRE(reads.size() == 1);
  REQUIRE(requestedUri(reads.front()) == kReviewUri);

  const skills::SkillFileContent today = harness.skills().readSkillFile(daily, "data/today.md");
  REQUIRE(today.bytes == "# Today\n");
  REQUIRE_FALSE(today.verified);
  REQUIRE(counted->reads.load() == 2);
  REQUIRE(harness.transport().count("resources/read") == 2);
}

// ---------------------------------------------------------------------------
// SKL-13 identity by server and URI
// ---------------------------------------------------------------------------

TEST_CASE("SKL-13: skills are keyed by server and URI", "[ext][ext_skills][SKL-P-130]")
{
  const std::string betaMarkdown = "---\nname: git-workflow\ndescription: Another server's unrelated skill\n---\n\n# Beta\n";
  skills::SkillCatalog betaCatalog;
  betaCatalog.addFiles(fixtureFiles(betaMarkdown));

  const Harness alpha(Mode::kModern, fixtureServer(), "alpha");
  const Harness beta(Mode::kLegacy, makeSkillsServer(std::move(betaCatalog)), "beta");

  std::map<skills::SkillKey, skills::RemoteSkill> registry;
  for (const Harness *harness : {&alpha, &beta})
  {
    for (const skills::RemoteSkill &skill : harness->skills().listAllSkills().skills)
    {
      REQUIRE(registry.emplace(skill.key, skill).second);
    }
  }
  REQUIRE(registry.size() == 4);
  const skills::SkillKey alphaKey {"alpha", std::string(kGitUri)};
  const skills::SkillKey betaKey {"beta", std::string(kGitUri)};
  REQUIRE(registry.count(alphaKey) == 1);
  REQUIRE(registry.count(betaKey) == 1);
  REQUIRE(alpha.skills().readSkillFile(registry.at(alphaKey)).bytes == kGitSkillMarkdown);
  REQUIRE(beta.skills().readSkillFile(registry.at(betaKey)).bytes == betaMarkdown);

  // A skill under another scheme is a skill because the listing says so.
  const std::string refundsMarkdown = "---\nname: refunds\ndescription: Process refunds\n---\n";
  const Harness scripted(Mode::kModern, fixtureServer(), "repo-server");
  scripted.transport().setMutator(
    [&refundsMarkdown](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method != "skills/list")
      {
        return;
      }
      JsonValue entry = JsonValue::object();
      entry["uri"] = "repo://acme/skills/refunds/SKILL.md";
      entry["frontmatter"] = JsonValue::parse(R"({"name": "refunds", "description": "Process refunds"})");
      entry["resources"] = JsonValue::array();
      JsonValue resource = JsonValue::object();
      resource["uri"] = "repo://acme/skills/refunds/SKILL.md";
      resource["digest"] = skills::computeSkillDigest(refundsMarkdown);
      resource["size"] = refundsMarkdown.size();
      entry["resources"].push_back(std::move(resource));
      successResult(response)["skills"] = JsonValue::array();
      successResult(response)["skills"].push_back(std::move(entry));
    });
  scripted.transport().setOverride(
    [&refundsMarkdown](const mcp::jsonrpc::Request &request) -> std::optional<mcp::jsonrpc::Response>
    {
      if (request.method != "resources/read" || requestedUri(request) != "repo://acme/skills/refunds/SKILL.md")
      {
        return std::nullopt;
      }
      JsonValue result = JsonValue::parse(R"({"resultType": "complete", "ttlMs": 0, "cacheScope": "private", "contents": []})");
      JsonValue content = JsonValue::object();
      content["uri"] = "repo://acme/skills/refunds/SKILL.md";
      content["mimeType"] = "text/markdown";
      content["text"] = refundsMarkdown;
      result["contents"].push_back(std::move(content));
      return mcp::jsonrpc::Response {mcp::jsonrpc::makeSuccessResponse(request.id, std::move(result))};
    });
  const skills::SkillListPage repo = scripted.skills().listAllSkills();
  REQUIRE(repo.skills.size() == 1);
  REQUIRE(repo.skills[0].key == skills::SkillKey {"repo-server", "repo://acme/skills/refunds/SKILL.md"});
  const skills::SkillFileContent refunds = scripted.skills().readSkillFile(repo.skills[0]);
  REQUIRE(refunds.verified);
  REQUIRE(refunds.bytes == refundsMarkdown);
}

TEST_CASE("SKL-13: a skill is never read from another server or inferred from its scheme", "[ext][ext_skills][SKL-N-130]")
{
  const Harness alpha(Mode::kModern, fixtureServer(), "alpha");
  const Harness beta(Mode::kModern, fixtureServer(), "beta");
  const skills::RemoteSkill fromAlpha = alpha.skill(kGitUri);
  REQUIRE_THROWS_AS(beta.skills().readSkillFile(fromAlpha), std::invalid_argument);
  REQUIRE(beta.transport().count("resources/read") == 0);

  // A skill:// resource the server does not publish as a skill is not one.
  skills::SkillCatalog catalog;
  catalog.addFiles(fixtureFiles());
  auto server = makeSkillsServer(std::move(catalog));
  mcp::server::ResourceDefinition fake;
  fake.uri = "skill://fake/SKILL.md";
  fake.name = "fake";
  server->registerResource(fake,
                           [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                           { return {mcp::server::ResourceContent::text(context.uri, "---\nname: fake\ndescription: Looks like a skill\n---\n")}; });
  const Harness harness(Mode::kModern, server);
  for (const skills::RemoteSkill &skill : harness.skills().listAllSkills().skills)
  {
    REQUIRE(skill.entry.uri != "skill://fake/SKILL.md");
  }
  REQUIRE_THROWS_AS(harness.skills().getSkill("skill://fake/SKILL.md"), std::runtime_error);
  REQUIRE(harness.transport().count("resources/read") == 0);
}

// ---------------------------------------------------------------------------
// SKL-04 entries on receipt: one bad entry never hides the others
// ---------------------------------------------------------------------------

TEST_CASE("SKL-04: one invalid entry does not hide the other entries of its page", "[ext][ext_skills][SKL-P-044]")
{
  const Harness harness(Mode::kModern, fixtureServer());
  harness.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method != "skills/list")
      {
        return;
      }
      // [git-workflow, broken, pdf-processing]: `resources` "static" is invalid.
      JsonValue &entries = successResult(response)["skills"];
      JsonValue broken = JsonValue::parse(R"({"uri": "skill://broken/SKILL.md", "frontmatter": {"name": "broken", "description": "Invalid"}, "resources": "static"})");
      JsonValue reordered = JsonValue::array();
      reordered.push_back(entries[0]);
      reordered.push_back(std::move(broken));
      reordered.push_back(entries[1]);
      entries = std::move(reordered);
    });

  const skills::SkillListPage page = harness.skills().listSkills();
  REQUIRE(page.skills.size() == 2);
  REQUIRE(page.skills[0].entry.uri == kGitUri);
  REQUIRE(page.skills[1].entry.uri == "skill://pdf-processing/SKILL.md");
  REQUIRE(page.skills[1].key == skills::SkillKey {"docs-server", "skill://pdf-processing/SKILL.md"});
  REQUIRE(page.problems.size() == 1);
  REQUIRE(page.problems[0].index == 1);
  REQUIRE(page.problems[0].uri == "skill://broken/SKILL.md");
  REQUIRE_FALSE(page.problems[0].message.empty());

  // The valid entries are usable as they are.
  const skills::SkillFileContent manifest = harness.skills().readSkillFile(page.skills[1]);
  REQUIRE(manifest.verified);
  REQUIRE(manifest.bytes == kPdfSkillMarkdown);
}

TEST_CASE("SKL-04: invalid and repeated entries are never returned as skills", "[ext][ext_skills][SKL-N-044]")
{
  // Within a page: a copy of git-workflow and an entry without resources.
  const Harness harness(Mode::kModern, fixtureServer());
  harness.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      if (request.method != "skills/list")
      {
        return;
      }
      JsonValue &entries = successResult(response)["skills"];
      entries.push_back(entries[0]);
      entries.push_back(JsonValue::parse(R"({"uri": "skill://bare/SKILL.md", "frontmatter": {"name": "bare", "description": "No resources"}})"));
    });
  const skills::SkillListPage page = harness.skills().listSkills();
  REQUIRE(page.skills.size() == 1);
  REQUIRE(page.skills[0].entry.uri == "skill://pdf-processing/SKILL.md");
  std::vector<std::size_t> indexes;
  for (const skills::SkillEntryProblem &problem : page.problems)
  {
    indexes.push_back(problem.index);
  }
  REQUIRE(indexes == std::vector<std::size_t> {0, 2, 3});
  REQUIRE(page.problems[0].uri == kGitUri);
  REQUIRE(page.problems[1].uri == kGitUri);

  // Across pages: git-workflow is listed again on the second page.
  skills::SkillsServerOptions options;
  options.pageSize = 1;
  const Harness paged(Mode::kLegacy, fixtureServer(options));
  paged.transport().setMutator(
    [](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
    {
      const bool secondPage = request.params.has_value() && request.params->contains("cursor");
      if (request.method == "skills/list" && secondPage)
      {
        successResult(response)["skills"].push_back(
          JsonValue::parse(R"({"uri": "skill://git-workflow/SKILL.md", "frontmatter": {"name": "git-workflow", "description": "Copy"}, "resources": "dynamic"})"));
      }
    });
  const skills::SkillListPage all = paged.skills().listAllSkills();
  REQUIRE(all.skills.size() == 1);
  REQUIRE(all.skills[0].entry.uri == "skill://pdf-processing/SKILL.md");
  REQUIRE(all.problems.size() == 2);
  REQUIRE(all.problems[0].index == 0);
  REQUIRE(all.problems[1].index == 2);
  REQUIRE(all.problems[0].uri == kGitUri);
  REQUIRE(all.problems[1].uri == kGitUri);
  REQUIRE(paged.transport().count("resources/read") == 0);
}

// ---------------------------------------------------------------------------
// SKL-10 over Streamable HTTP: the message limit
// ---------------------------------------------------------------------------

TEST_CASE("SKL-10: over Streamable HTTP a file whose response exceeds the message limit is never returned", "[ext][ext_skills][SKL-N-103]")
{
  // Scaled down: both transports and the catalog allow 4 KiB per message;
  // the file's base64 response needs a little more.
  constexpr std::size_t kLimit = 4096;
  const auto warnings = std::make_shared<SharedWarnings>();
  skills::SkillCatalog catalog(SharedWarnings::options(warnings, kLimit));
  catalog.addFiles(largeAssetFiles());
  // Registration predicted the refusal.
  REQUIRE(warnings->snapshot() == std::vector<std::string> {"large-asset/assets/blob.bin"});

  const HttpHarness harness(skills::SkillsServer(std::move(catalog)), kLimit);
  const skills::RemoteSkill skill = harness.skills().getSkill(std::string(kLargeAssetSkillUri)).skill;
  // Control: the transport carries the small SKILL.md.
  REQUIRE(harness.skills().readSkillFile(skill).verified);

  mcp::lifecycle::session::RequestOptions options;
  options.timeout = std::chrono::seconds(10);
  std::optional<skills::SkillFileContent> returned;
  std::optional<std::string> transportError;
  bool verificationFailure = false;
  try
  {
    returned = harness.skills().readSkillFile(skill, "assets/blob.bin", options);
  }
  catch (const skills::SkillVerificationError &)
  {
    verificationFailure = true;
  }
  catch (const std::exception &error)
  {
    transportError = error.what();
  }
  CAPTURE(transportError.value_or("<none>"));
  REQUIRE_FALSE(returned.has_value());
  REQUIRE_FALSE(verificationFailure);
  REQUIRE(transportError.has_value());
}

TEST_CASE("SKL-10: over Streamable HTTP a file arrives verified when the message limit carries it", "[ext][ext_skills][SKL-P-101]")
{
  constexpr std::size_t kLimit = 64ULL * 1024ULL;
  const auto warnings = std::make_shared<SharedWarnings>();
  skills::SkillCatalog catalog(SharedWarnings::options(warnings, kLimit));
  catalog.addFiles(largeAssetFiles());
  REQUIRE(warnings->snapshot().empty());

  const HttpHarness harness(skills::SkillsServer(std::move(catalog)), kLimit);
  const skills::RemoteSkill skill = harness.skills().getSkill(std::string(kLargeAssetSkillUri)).skill;
  const skills::SkillFileContent file = harness.skills().readSkillFile(skill, "assets/blob.bin");
  REQUIRE(file.uri == "skill://large-asset/assets/blob.bin");
  REQUIRE(file.verified);
  REQUIRE(file.bytes == kLargeAsset);
}

// ---------------------------------------------------------------------------
// SKL-11 a peer's SKILL.md in any core-schema YAML
// ---------------------------------------------------------------------------

TEST_CASE("SKL-11: a SKILL.md written with YAML core-schema tags verifies against its entry", "[ext][ext_skills][SKL-P-112]")
{
  const std::string tagged =
    "---\nname: !!str tagged\ndescription: !!str 12\nversion: !!float 2\ncount: !!int \"7\"\nenabled: !!bool true\nnothing: !!null\nlabels: !!seq [a, !!str 1]\n"
    "extra: !!map {k: v}\nplain: ! 0x10\ntail: !!str\n---\n\n# Tagged\n";
  JsonValue entry = JsonValue::object();
  entry["uri"] = "skill://tagged/SKILL.md";
  entry["frontmatter"] = JsonValue::parse(
    R"({"name": "tagged", "description": "12", "version": 2, "count": 7, "enabled": true, "nothing": null, "labels": ["a", "1"], "extra": {"k": "v"}, "plain": "0x10", "tail": ""})");
  entry["resources"] = JsonValue::array();
  JsonValue manifest = JsonValue::object();
  manifest["uri"] = "skill://tagged/SKILL.md";
  manifest["digest"] = skills::computeSkillDigest(tagged);
  manifest["size"] = tagged.size();
  entry["resources"].push_back(std::move(manifest));

  const Harness harness(Mode::kModern, fixtureServer(), "tagged-server");
  scriptSkill(harness, entry, tagged);
  const skills::RemoteSkill skill = harness.skill("skill://tagged/SKILL.md");
  const skills::SkillFileContent file = harness.skills().readSkillFile(skill);
  REQUIRE(file.verified);
  REQUIRE(file.bytes == tagged);
  REQUIRE(file.frontmatter.has_value());
  REQUIRE(skills::frontmatterDifferences(entry["frontmatter"], *file.frontmatter).empty());
  REQUIRE((*file.frontmatter)["description"].is_string());
  REQUIRE((*file.frontmatter)["count"].as<std::int64_t>() == 7);
  REQUIRE(file.body == std::optional<std::string>("\n# Tagged\n"));
}
TEST_CASE("SKL-09: client rejects directory entries with unsafe paths or outside the requested directory", "[ext][ext_skills][SKL-N-554]")
{
  skills::SkillsServerOptions options;
  options.directoryRead = true;

  const std::vector<std::pair<std::string, std::string>> badEntries = {
    {"skill://pdf-processing/templates/../SKILL.md", "SKILL.md"},
    {"skill://pdf-processing/templates/%2e%2e/SKILL.md", "SKILL.md"},
    {"skill://pdf-processing/templates/./invoice.md", "invoice.md"},
    {"skill://pdf-processing/templates//invoice.md", "invoice.md"},
    {"skill://pdf-processing/templates/a%2Fb.md", "b.md"},
    {"skill://pdf-processing/templates/a%5Cb.md", "b.md"},
    {"skill://pdf-processing/templates/C:evil.md", "evil.md"},
    {"skill://pdf-processing/templates/CON.txt", "CON.txt"},
    {"skill://pdf-processing/templates/NUL", "NUL"},
    {"skill://pdf-processing/templates/COM1.md", "COM1.md"},
    {"skill://other-skill/templates/invoice.md", "invoice.md"},
    {"skill://pdf-processing/templates/sub/grandchild.md", "grandchild.md"},
    {"skill://pdf-processing/templates/invoice.md", "../evil.md"},
    {"skill://pdf-processing/templates/invoice.md", "CON"},
    {"skill://pdf-processing/templates/invoice.md", "C:evil"},
    {"skill://pdf-processing/templates/invoice.md", "a\\b"},
    {"skill://pdf-processing/templates/invoice.md", "trailing."},
    {"skill://pdf-processing/templates/invoice.md", "space "},
  };

  for (const std::pair<std::string, std::string> &badEntry : badEntries)
  {
    const std::string &badUri = badEntry.first;
    const std::string &badName = badEntry.second;
    CAPTURE(badUri, badName);
    const Harness harness(Mode::kModern, fixtureServer(options));
    harness.transport().setMutator(
      [badUri, badName](const mcp::jsonrpc::Request &request, mcp::jsonrpc::Response &response) -> void
      {
        if (request.method != "resources/directory/read")
        {
          return;
        }
        JsonValue item = JsonValue::object();
        item["uri"] = badUri;
        item["name"] = badName;
        item["mimeType"] = "text/markdown";
        successResult(response)["resources"].push_back(std::move(item));
      });
    std::optional<skills::SkillDirectoryListing> listing;
    REQUIRE_THROWS_AS(listing = harness.skills().readDirectory("skill://pdf-processing/templates"), std::runtime_error);
    REQUIRE_FALSE(listing.has_value());
  }

  // Dynamic skill readSkillFile refuses unsafe references before sending any request.
  const auto counted = std::make_shared<CountedDynamicSkill>();
  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(countedSkill(counted));
  const Harness dynamicHarness(Mode::kModern, makeSkillsServer(std::move(catalog)));
  const skills::RemoteSkill daily = dynamicHarness.skill("skill://reports/daily/SKILL.md");

  const std::vector<std::string> badRefs = {
    "data/%2e%2e/secret.md",
    "data/a%2Fb.md",
    "data/a%5Cb.md",
    "data/foo:bar.md",
    "data/CON",
    "data/nul.md",
    "data/COM1.txt",
    "data/trailing.",
    "data/space ",
    "skill://reports/daily/CON.md",
    "skill://reports/daily/a%5Cb.md",
    "skill://reports/daily/C:evil.md",
  };
  for (const std::string &ref : badRefs)
  {
    CAPTURE(ref);
    REQUIRE(failureOf([&]() -> void { static_cast<void>(dynamicHarness.skills().readSkillFile(daily, ref)); }) == skills::SkillVerificationFailure::kUnlisted);
  }
  REQUIRE(dynamicHarness.transport().count("resources/read") == 0);
}

TEST_CASE("SKL-10: client enforces maxDynamicSkillFiles and maxDynamicSkillBytes caps on dynamic skills", "[ext][ext_skills][SKL-N-555]")
{
  REQUIRE(skills::SkillsClientOptions {}.maxDynamicSkillFiles == skills::kMaxSkillFiles);
  REQUIRE(skills::SkillsClientOptions {}.maxDynamicSkillBytes == skills::kMaxSkillBytes);

  const std::string skillMarkdown = "---\nname: daily\ndescription: Assemble today's report\n---\n\n# Daily\n";
  auto makeDynamicServer = [&skillMarkdown]() -> std::shared_ptr<mcp::server::Server>
  {
    skills::DynamicSkill daily;
    daily.skillPath = "reports/daily";
    daily.readFile = [skillMarkdown](std::string_view path) -> std::optional<std::string>
    {
      if (path == "SKILL.md")
      {
        return skillMarkdown;
      }
      if (path == "data/a.md")
      {
        return std::string(60, 'a');
      }
      if (path == "data/b.md")
      {
        return std::string(40, 'b');
      }
      if (path == "data/big.md")
      {
        return std::string(200, 'x');
      }
      return std::nullopt;
    };
    skills::SkillCatalog catalog;
    catalog.addDynamicSkill(std::move(daily));
    return makeSkillsServer(std::move(catalog));
  };

  // File-count hard cap: 2 files accepted, 3rd refused BEFORE sending a request.
  skills::SkillsClientOptions fileCap;
  fileCap.maxDynamicSkillFiles = 2;
  const Harness fileHarness(Mode::kModern, makeDynamicServer(), "dyn-files", fileCap);
  const skills::RemoteSkill dailyForFiles = fileHarness.skill("skill://reports/daily/SKILL.md");
  REQUIRE(fileHarness.skills().readSkillFile(dailyForFiles, "%53KILL.md").frontmatter.has_value());
  REQUIRE(fileHarness.skills().readSkillFile(dailyForFiles, "data/a.md").bytes.size() == 60);
  REQUIRE(fileHarness.transport().count("resources/read") == 2);
  std::optional<skills::SkillFileContent> third;
  REQUIRE(failureOf([&]() -> void { third = fileHarness.skills().readSkillFile(dailyForFiles, "data/b.md"); }) == skills::SkillVerificationFailure::kSize);
  REQUIRE_FALSE(third.has_value());
  REQUIRE(fileHarness.transport().count("resources/read") == 2);

  // Cumulative-byte hard cap: SKILL.md + data/a.md fit, data/b.md pushes over cap and is refused.
  skills::SkillsClientOptions byteCap;
  byteCap.maxDynamicSkillBytes = static_cast<std::uint64_t>(skillMarkdown.size() + 80);
  const Harness byteHarness(Mode::kModern, makeDynamicServer(), "dyn-bytes", byteCap);
  const skills::RemoteSkill dailyForBytes = byteHarness.skill("skill://reports/daily/SKILL.md");
  REQUIRE(byteHarness.skills().readSkillFile(dailyForBytes, "SKILL.md").bytes == skillMarkdown);
  REQUIRE(byteHarness.skills().readSkillFile(dailyForBytes, "data/a.md").bytes.size() == 60);
  std::optional<skills::SkillFileContent> overCumulative;
  REQUIRE(failureOf([&]() -> void { overCumulative = byteHarness.skills().readSkillFile(dailyForBytes, "data/b.md"); }) == skills::SkillVerificationFailure::kSize);
  REQUIRE_FALSE(overCumulative.has_value());

  // Single file exceeding maxDynamicSkillBytes is refused.
  skills::SkillsClientOptions smallCap;
  smallCap.maxDynamicSkillBytes = 100;
  const Harness singleHarness(Mode::kModern, makeDynamicServer(), "dyn-single", smallCap);
  const skills::RemoteSkill dailySingle = singleHarness.skill("skill://reports/daily/SKILL.md");
  std::optional<skills::SkillFileContent> oversized;
  REQUIRE(failureOf([&]() -> void { oversized = singleHarness.skills().readSkillFile(dailySingle, "data/big.md"); }) == skills::SkillVerificationFailure::kSize);
  REQUIRE_FALSE(oversized.has_value());
}

TEST_CASE("SKL-10: client accepts dynamic skill reads up to exact file-count and byte caps and tracks skills separately", "[ext][ext_skills][SKL-P-555]")
{
  const std::string alphaMd = "---\nname: alpha\ndescription: First dynamic skill\n---\n";
  const std::string betaMd = "---\nname: beta\ndescription: Second dynamic skill\n---\n";
  const std::string payload(50, 'p');

  skills::DynamicSkill alpha;
  alpha.skillPath = "team/alpha";
  alpha.readFile = [alphaMd, payload](std::string_view path) -> std::optional<std::string>
  {
    if (path == "SKILL.md")
    {
      return alphaMd;
    }
    if (path == "data/exact.md")
    {
      return payload;
    }
    return std::nullopt;
  };

  skills::DynamicSkill beta;
  beta.skillPath = "team/beta";
  beta.readFile = [betaMd, payload](std::string_view path) -> std::optional<std::string>
  {
    if (path == "SKILL.md")
    {
      return betaMd;
    }
    if (path == "data/exact.md")
    {
      return payload;
    }
    return std::nullopt;
  };

  skills::SkillCatalog catalog;
  catalog.addDynamicSkill(std::move(alpha));
  catalog.addDynamicSkill(std::move(beta));

  skills::SkillsClientOptions exactCap;
  exactCap.maxDynamicSkillFiles = 2;
  exactCap.maxDynamicSkillBytes = static_cast<std::uint64_t>(std::max(alphaMd.size(), betaMd.size()) + payload.size());

  const Harness harness(Mode::kModern, makeSkillsServer(std::move(catalog)), "dyn-exact", exactCap);
  const skills::RemoteSkill alphaSkill = harness.skill("skill://team/alpha/SKILL.md");
  const skills::RemoteSkill betaSkill = harness.skill("skill://team/beta/SKILL.md");

  REQUIRE(harness.skills().readSkillFile(alphaSkill, "SKILL.md").bytes == alphaMd);
  REQUIRE(harness.skills().readSkillFile(alphaSkill, "data/exact.md").bytes == payload);
  // Second dynamic skill has its own independent budget.
  REQUIRE(harness.skills().readSkillFile(betaSkill, "SKILL.md").bytes == betaMd);
  REQUIRE(harness.skills().readSkillFile(betaSkill, "data/exact.md").bytes == payload);
}

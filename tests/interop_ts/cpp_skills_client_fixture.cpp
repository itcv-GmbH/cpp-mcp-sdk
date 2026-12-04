// C++ Skills client fixture for the L4 interop lane: SkillsClient against the
// TypeScript Skills server (ts_skills_server.mjs) over Streamable HTTP, on a
// 2026-07-28 connection (server/discover) or a legacy 2025-11-25 session
// (initialize). Files are compared with the local copy of the fixture skill.
//
// Usage: cpp_skills_client_fixture --endpoint <url> --protocol <2026-07-28|2025-11-25>
//          --skills-dir <dir> --case <verify|tampered>
//
// Cases:
//   verify    list, get, read and verify every file, compare the entry's
//             frontmatter with this SDK's parse of the local SKILL.md, read
//             the skill's directories, check that no file was read before it
//             was asked for, and check the raw result shape per revision.
//   tampered  the server serves references/GUIDE.md with bytes that do not
//             match the manifest digest and publishes a SKILL.md entry whose
//             frontmatter differs from the file: both reads are refused.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/client.hpp>
#include <mcp/ext/skills/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace skills = mcp::ext::skills;

constexpr std::string_view kServerLabel = "ts-skills-server";
constexpr std::string_view kSkillName = "interop-skill";
constexpr std::string_view kSkillRoot = "skill://interop-skill";
constexpr std::string_view kSkillUri = "skill://interop-skill/SKILL.md";
constexpr std::string_view kTamperedFile = "references/GUIDE.md";
constexpr std::int64_t kExpectedTtlMs = 60000;

struct Options
{
  std::string endpoint;
  std::string protocol;
  std::filesystem::path skillsDir;
  std::string scenario;
};

auto parseOptions(int argc, char **argv) -> Options
{
  Options options;
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int index = 1; index < argc; ++index)
  {
    arguments.emplace_back(argv[index]);
  }

  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string_view argument = arguments[index];
    if (index + 1 >= arguments.size())
    {
      throw std::invalid_argument("Missing value for argument: " + std::string(argument));
    }
    std::string value = arguments[++index];
    if (argument == "--endpoint")
    {
      options.endpoint = std::move(value);
    }
    else if (argument == "--protocol")
    {
      options.protocol = std::move(value);
    }
    else if (argument == "--skills-dir")
    {
      options.skillsDir = value;
    }
    else if (argument == "--case")
    {
      options.scenario = std::move(value);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.endpoint.empty() || options.skillsDir.empty() || options.scenario.empty()
      || (options.protocol != mcp::sdk::kProtocolVersion20260728 && options.protocol != mcp::sdk::kProtocolVersion20251125))
  {
    throw std::invalid_argument("--endpoint, --skills-dir, --case and --protocol 2026-07-28|2025-11-25 are required");
  }
  return options;
}

auto check(bool condition, const std::string &message) -> void
{
  if (!condition)
  {
    throw std::runtime_error(message);
  }
}

auto readBytes(const std::filesystem::path &file) -> std::string
{
  std::ifstream stream(file, std::ios::binary);
  check(stream.good(), "cannot read " + file.string());
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// Every regular file of the local skill, keyed by its '/'-separated relative path.
auto localSkillFiles(const std::filesystem::path &skillDir) -> std::map<std::string, std::string>
{
  std::map<std::string, std::string> files;
  for (const std::filesystem::directory_entry &entry : std::filesystem::recursive_directory_iterator(skillDir))
  {
    if (entry.is_regular_file())
    {
      files.emplace(entry.path().lexically_relative(skillDir).generic_string(), readBytes(entry.path()));
    }
  }
  return files;
}

/// The value of one hexadecimal digit, or -1.
auto hexValue(char digit) -> int
{
  constexpr int kLetterOffset = 10;
  if (digit >= '0' && digit <= '9')
  {
    return digit - '0';
  }
  if (digit >= 'a' && digit <= 'f')
  {
    return digit - 'a' + kLetterOffset;
  }
  if (digit >= 'A' && digit <= 'F')
  {
    return digit - 'A' + kLetterOffset;
  }
  return -1;
}

/// The percent-decoded path of a skill file URI below the skill root.
auto relativePathOf(const std::string &uri) -> std::string
{
  const std::string prefix = std::string(kSkillRoot) + "/";
  check(uri.compare(0, prefix.size(), prefix) == 0, uri + " is not below " + std::string(kSkillRoot));
  std::string decoded;
  for (std::size_t index = prefix.size(); index < uri.size(); ++index)
  {
    if (uri[index] == '%' && index + 2 < uri.size() && hexValue(uri[index + 1]) >= 0 && hexValue(uri[index + 2]) >= 0)
    {
      constexpr int kHexBase = 16;
      decoded.push_back(static_cast<char>((hexValue(uri[index + 1]) * kHexBase) + hexValue(uri[index + 2])));
      index += 2;
    }
    else
    {
      decoded.push_back(uri[index]);
    }
  }
  return decoded;
}

auto connect(const Options &options) -> std::shared_ptr<mcp::client::Client>
{
  const auto client = mcp::client::Client::create();
  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = options.protocol;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
  configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-skills-interop-client", "1.0.0");
  client->setInitializeConfiguration(std::move(configuration));

  mcp::transport::http::HttpClientOptions transportOptions;
  transportOptions.endpointUrl = options.endpoint;
  transportOptions.enableGetListen = false;
  client->connectHttp(transportOptions);
  client->start();

  if (options.protocol == mcp::sdk::kProtocolVersion20260728)
  {
    static_cast<void>(client->discover());
    check(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kStateless && client->selectedProtocolVersion() == mcp::sdk::kProtocolVersion20260728,
          "server/discover did not select stateless protocol revision 2026-07-28");
  }
  else
  {
    const mcp::jsonrpc::Response response = client->initialize().get();
    check(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response), "initialize failed");
    check(client->activeProtocolMode() == mcp::client::ClientProtocolMode::kLegacy && client->negotiatedProtocolVersion() == mcp::sdk::kProtocolVersion20251125,
          "initialize did not negotiate protocol revision 2025-11-25");
  }
  return client;
}

/// How many skill files the TypeScript catalog has read since it was loaded.
auto serverFileReads(mcp::client::Client &client) -> std::uint64_t
{
  const mcp::server::CallToolResult result = client.callTool("skill_file_reads");
  check(result.content.is_array() && !result.content.empty() && result.content[0].contains("text"), "skill_file_reads returned no text");
  return std::stoull(result.content[0]["text"].as<std::string>());
}

auto checkCacheControl(const std::string &label, const std::optional<mcp::server::CacheControl> &cacheControl, bool modern) -> void
{
  if (modern)
  {
    check(cacheControl.has_value() && cacheControl->ttl.count() == kExpectedTtlMs && cacheControl->scope == mcp::server::CacheScope::kPublic,
          label + ": expected ttlMs 60000 and cacheScope public");
  }
  else
  {
    check(!cacheControl.has_value(), label + ": a legacy result carried ttlMs/cacheScope");
  }
}

auto joined(const std::vector<std::string> &values) -> std::string
{
  std::string text;
  for (const std::string &value : values)
  {
    text += (text.empty() ? "" : "; ") + value;
  }
  return text;
}

/// The raw result of @p method has the shape of the negotiated revision.
auto checkRawShape(mcp::client::Client &client, const std::string &method, mcp::jsonrpc::JsonValue params, const std::set<std::string> &bareKeys, bool modern) -> void
{
  const mcp::jsonrpc::Response response = client.sendRequest(method, std::move(params)).get();
  check(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response), method + " failed");
  const mcp::jsonrpc::JsonValue &result = std::get<mcp::jsonrpc::SuccessResponse>(response).result;

  std::vector<std::string> keys;
  for (const auto &member : result.object_range())
  {
    keys.emplace_back(member.key());
  }
  std::cout << method << " result keys:";
  for (const std::string &key : keys)
  {
    std::cout << ' ' << key;
  }
  std::cout << '\n';

  if (modern)
  {
    const auto isString = [&result](const char *key, std::string_view expected) -> bool
    { return result.contains(key) && result[key].is_string() && result[key].as_string_view() == expected; };
    check(isString("resultType", "complete"), method + ": 2026-07-28 result without resultType \"complete\"");
    check(result.contains("ttlMs") && result["ttlMs"].is<std::int64_t>() && result["ttlMs"].as<std::int64_t>() == kExpectedTtlMs && isString("cacheScope", "public"),
          method + ": 2026-07-28 result without the configured ttlMs/cacheScope");
    return;
  }
  for (const std::string &key : keys)
  {
    check(bareKeys.count(key) == 1, method + ": legacy result carries \"" + key + "\" beyond the bare shape");
  }
}

auto verifyCase(const std::shared_ptr<mcp::client::Client> &client, const skills::SkillsClient &skillsClient, const std::map<std::string, std::string> &local, bool modern) -> void
{
  check(skillsClient.directoryRead(), "the server did not advertise directoryRead");
  check(serverFileReads(*client) == 0, "skill files were read on connect");

  const skills::SkillListPage page = skillsClient.listAllSkills();
  check(page.skills.size() == 1 && page.skills.front().entry.uri == kSkillUri, "skills/list did not return exactly " + std::string(kSkillUri));
  checkCacheControl("skills/list", page.cacheControl, modern);
  const skills::RemoteSkill &listed = page.skills.front();
  check(listed.key == skills::SkillKey {std::string(kServerLabel), std::string(kSkillUri)}, "the skill is not keyed by (server label, URI)");

  // The manifest lists exactly the fixture files with their sizes and the
  // digests this SDK computes over the local bytes.
  check(listed.entry.resources.size() == local.size(), "the manifest does not list every fixture file");
  for (const skills::SkillResource &resource : listed.entry.resources)
  {
    const std::string relative = relativePathOf(resource.uri);
    const auto file = local.find(relative);
    check(file != local.end(), "the manifest lists " + resource.uri + ", which the fixture does not have");
    check(resource.size == file->second.size(), relative + ": manifest size " + std::to_string(resource.size) + ", file has " + std::to_string(file->second.size()));
    check(resource.digest == skills::computeSkillDigest(file->second), relative + ": manifest digest " + resource.digest + " differs from the file's");
  }

  // The TypeScript server's YAML typing of the frontmatter equals this SDK's.
  const skills::SkillMarkdown localMarkdown = skills::SkillMarkdown::parse(local.at("SKILL.md"));
  const std::vector<std::string> differences = skills::frontmatterDifferences(listed.entry.frontmatter, localMarkdown.frontmatter);
  check(differences.empty(), "entry frontmatter differs from the local SKILL.md: " + joined(differences));

  const skills::SkillGetResult got = skillsClient.getSkill(std::string(kSkillUri));
  check(got.skill.key == listed.key && got.skill.entry.toJson() == listed.entry.toJson(), "skills/get returned another entry than skills/list");
  checkCacheControl("skills/get", got.cacheControl, modern);
  check(serverFileReads(*client) == 0, "skill files were read by skills/list or skills/get");

  // Every file by its path relative to the skill root, verified by SkillsClient.
  for (const auto &[relative, bytes] : local)
  {
    const skills::SkillFileContent file = skillsClient.readSkillFile(listed, relative);
    check(file.verified, relative + " was not verified");
    check(file.bytes == bytes, relative + ": bytes read differ from the fixture");
    if (relative == "SKILL.md")
    {
      check(file.mimeType == std::string(skills::kSkillMarkdownMimeType), "SKILL.md is not served as text/markdown");
      check(file.frontmatter.has_value() && *file.frontmatter == listed.entry.frontmatter, "SKILL.md frontmatter was not returned as the entry's");
      check(file.body == localMarkdown.body, "SKILL.md body differs from the local file's");
    }
    else
    {
      check(!file.frontmatter.has_value(), relative + " was treated as the manifest");
    }
  }
  const std::uint64_t reads = serverFileReads(*client);
  check(reads == local.size(), "expected one server read per requested file (" + std::to_string(local.size()) + "), got " + std::to_string(reads));

  const skills::SkillDirectoryListing root = skillsClient.readDirectory(std::string(kSkillRoot));
  checkCacheControl("resources/directory/read", root.cacheControl, modern);
  std::map<std::string, skills::SkillDirectoryEntry> children;
  for (const skills::SkillDirectoryEntry &entry : root.resources)
  {
    children.emplace(relativePathOf(entry.uri), entry);
  }
  check(children.size() == 3 && children.count("SKILL.md") == 1 && children.count("Q&A.md") == 1 && children.count("references") == 1,
        "the skill root does not list SKILL.md, Q&A.md and references");
  check(children.at("references").isDirectory() && !children.at("SKILL.md").isDirectory(), "directory children have the wrong MIME types");
  const skills::SkillDirectoryListing references = skillsClient.readDirectory(std::string(kSkillRoot) + "/references");
  check(references.resources.size() == 1 && relativePathOf(references.resources.front().uri) == "references/GUIDE.md", "references does not list GUIDE.md alone");

  mcp::jsonrpc::JsonValue getParams = mcp::jsonrpc::JsonValue::object();
  getParams["uri"] = std::string(kSkillUri);
  mcp::jsonrpc::JsonValue directoryParams = mcp::jsonrpc::JsonValue::object();
  directoryParams["uri"] = std::string(kSkillRoot);
  checkRawShape(*client, std::string(skills::kSkillsListMethod), mcp::jsonrpc::JsonValue::object(), {"skills", "nextCursor"}, modern);
  checkRawShape(*client, std::string(skills::kSkillsGetMethod), std::move(getParams), {"skill"}, modern);
  checkRawShape(*client, std::string(skills::kResourcesDirectoryReadMethod), std::move(directoryParams), {"resources", "nextCursor"}, modern);

  std::cout << "verified " << local.size() << " files, " << root.resources.size() << " root children and the frontmatter of " << kSkillUri << '\n';
}

auto failureName(skills::SkillVerificationFailure failure) -> std::string_view
{
  switch (failure)
  {
    case skills::SkillVerificationFailure::kInvalidEntry:
      return "invalid-entry";
    case skills::SkillVerificationFailure::kUnlisted:
      return "unlisted";
    case skills::SkillVerificationFailure::kSize:
      return "size";
    case skills::SkillVerificationFailure::kDigest:
      return "digest";
    case skills::SkillVerificationFailure::kFrontmatter:
      return "frontmatter";
    case skills::SkillVerificationFailure::kInvalidContent:
      return "invalid-content";
  }
  return "unknown";
}

auto expectRefusal(const skills::SkillsClient &skillsClient, const skills::RemoteSkill &skill, std::string_view reference, skills::SkillVerificationFailure expected) -> void
{
  try
  {
    static_cast<void>(skillsClient.readSkillFile(skill, reference));
  }
  catch (const skills::SkillVerificationError &error)
  {
    check(error.failure() == expected,
          std::string(reference) + " was refused for " + std::string(failureName(error.failure())) + " instead of " + std::string(failureName(expected)) + ": " + error.what());
    std::cout << reference << " refused (" << failureName(error.failure()) << "): " << error.what() << '\n';
    return;
  }
  throw std::runtime_error(std::string(reference) + " was returned to the caller");
}

auto tamperedCase(const skills::SkillsClient &skillsClient, const std::map<std::string, std::string> &local) -> void
{
  const skills::SkillListPage page = skillsClient.listAllSkills();
  check(page.skills.size() == 1 && page.skills.front().entry.uri == kSkillUri, "skills/list did not return exactly " + std::string(kSkillUri));
  const skills::RemoteSkill &listed = page.skills.front();

  // The untampered file of the same entry verifies: the refusals below are
  // the checks, not a broken connection.
  const skills::SkillFileContent untouched = skillsClient.readSkillFile(listed, "Q&A.md");
  check(untouched.verified && untouched.bytes == local.at("Q&A.md"), "Q&A.md did not verify");

  expectRefusal(skillsClient, listed, kTamperedFile, skills::SkillVerificationFailure::kDigest);
  expectRefusal(skillsClient, listed, "SKILL.md", skills::SkillVerificationFailure::kFrontmatter);
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    const bool modern = options.protocol == mcp::sdk::kProtocolVersion20260728;
    const std::map<std::string, std::string> local = localSkillFiles(options.skillsDir / std::string(kSkillName));
    const std::shared_ptr<mcp::client::Client> client = connect(options);

    const skills::SkillsClient skillsClient(client, std::string(kServerLabel));
    check(skillsClient.supported(), "the server did not advertise io.modelcontextprotocol/skills");

    if (options.scenario == "verify")
    {
      verifyCase(client, skillsClient, local, modern);
    }
    else if (options.scenario == "tampered")
    {
      tamperedCase(skillsClient, local);
    }
    else
    {
      throw std::invalid_argument("unknown --case " + options.scenario);
    }

    client->stop();
    std::cout << "cpp skills client: " << options.scenario << " passed on " << options.protocol << '\n';
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_skills_client_fixture failed: " << error.what() << '\n';
    return 1;
  }
}

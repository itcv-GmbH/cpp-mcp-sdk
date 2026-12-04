#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/ext/skills/skills_client.hpp"

#include <jsoncons/json.hpp>

#include "mcp/client/client.hpp"
#include "mcp/client/client_protocol_mode.hpp"
#include "mcp/ext/skills/constants.hpp"
#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/digest.hpp"
#include "mcp/ext/skills/frontmatter_error.hpp"
#include "mcp/ext/skills/remote_skill.hpp"
#include "mcp/ext/skills/skill.hpp"
#include "mcp/ext/skills/skill_directory_entry.hpp"
#include "mcp/ext/skills/skill_directory_listing.hpp"
#include "mcp/ext/skills/skill_entry_problem.hpp"
#include "mcp/ext/skills/skill_file_content.hpp"
#include "mcp/ext/skills/skill_get_result.hpp"
#include "mcp/ext/skills/skill_key.hpp"
#include "mcp/ext/skills/skill_list_page.hpp"
#include "mcp/ext/skills/skill_markdown.hpp"
#include "mcp/ext/skills/skill_resource.hpp"
#include "mcp/ext/skills/skill_verification_error.hpp"
#include "mcp/ext/skills/skills_client_options.hpp"
#include "mcp/ext/skills/skills_unsupported_error.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/server/cache_control.hpp"

namespace mcp::ext::skills
{

static constexpr std::string_view kResourcesReadMethod = "resources/read";

/// What readSkillFile requests and checks.
struct ReadTarget
{
  std::string uri;
  std::optional<SkillResource> listed;
  bool manifest = false;
};
struct DynamicUsage
{
  std::size_t files = 0;
  std::uint64_t bytes = 0;
};

struct SkillsClient::DynamicBudgetState
{
  std::mutex mutex;
  std::map<std::string, DynamicUsage> usageBySkill;
};

SkillsClient::SkillsClient(std::shared_ptr<client::Client> client, std::string serverLabel, SkillsClientOptions options)
  : client_(std::move(client))
  , serverLabel_(std::move(serverLabel))
  , options_(options)
  , dynamicState_(std::make_shared<DynamicBudgetState>())
{
  if (!client_)
  {
    throw std::invalid_argument("SkillsClient requires a client");
  }
  if (serverLabel_.empty())
  {
    throw std::invalid_argument("SkillsClient requires the host's label for the server");
  }
}

SkillsClient::~SkillsClient() = default;
SkillsClient::SkillsClient(const SkillsClient &other) = default;
auto SkillsClient::operator=(const SkillsClient &other) -> SkillsClient & = default;
SkillsClient::SkillsClient(SkillsClient &&other) noexcept = default;
auto SkillsClient::operator=(SkillsClient &&other) noexcept -> SkillsClient & = default;

auto SkillsClient::serverLabel() const noexcept -> const std::string &
{
  return serverLabel_;
}

auto SkillsClient::options() const noexcept -> const SkillsClientOptions &
{
  return options_;
}
auto SkillsClient::supported() const -> bool
{
  return client_->serverSupportsExtension(kSkillsExtensionId);
}

auto SkillsClient::directoryRead() const -> bool
{
  const std::optional<jsoncons::json> settings = client_->serverExtensionSettings(kSkillsExtensionId);
  return settings.has_value() && settings->contains(kDirectoryReadSetting) && (*settings)[kDirectoryReadSetting].is_bool() && (*settings)[kDirectoryReadSetting].as<bool>();
}

auto SkillsClient::keyFor(const Skill &entry) const -> SkillKey
{
  return SkillKey {serverLabel_, entry.uri};
}

auto SkillsClient::requireSupported(std::string_view method) const -> void
{
  if (!supported())
  {
    throw SkillsUnsupportedError("the server does not advertise " + std::string(kSkillsExtensionId) + " (required for " + std::string(method) + ")");
  }
}

// ---------------------------------------------------------------------------
// Requests and result envelopes
// ---------------------------------------------------------------------------

static auto requestResult(client::Client &client, std::string_view method, jsoncons::json params, const lifecycle::session::RequestOptions &options) -> jsoncons::json
{
  const jsonrpc::Response response = client.sendRequest(std::string(method), std::move(params), options).get();
  if (std::holds_alternative<jsonrpc::ErrorResponse>(response))
  {
    const auto &error = std::get<jsonrpc::ErrorResponse>(response).error;
    std::ostringstream message;
    message << "Request '" << method << "' failed with code " << error.code;
    if (!error.message.empty())
    {
      message << ": " << error.message;
    }
    throw std::runtime_error(message.str());
  }

  jsoncons::json result = std::get<jsonrpc::SuccessResponse>(response).result;
  if (!result.is_object())
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: result must be an object");
  }
  // Throws for a missing (2026-07-28) or unrecognized resultType.
  if (client.validateResultType(method, result) != sdk::kResultTypeComplete)
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: resultType must be \"complete\"");
  }
  return result;
}

static auto isModernSession(const client::Client &client) -> bool
{
  return client.activeProtocolMode() == client::ClientProtocolMode::kStateless;
}

/// `ttlMs` / `cacheScope`: required on 2026-07-28, read when present otherwise.
static auto cacheControlOf(const jsoncons::json &result, std::string_view method, bool modern) -> std::optional<server::CacheControl>
{
  const bool hasTtl = result.contains("ttlMs");
  const bool hasScope = result.contains("cacheScope");
  if (!hasTtl && !hasScope && !modern)
  {
    return std::nullopt;
  }

  const bool validTtl = hasTtl && result["ttlMs"].is_uint64();
  const std::optional<server::CacheScope> scope = hasScope && result["cacheScope"].is_string() ? server::parseCacheScope(result["cacheScope"].as_string_view()) : std::nullopt;
  if (!validTtl || !scope.has_value())
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: ttlMs must be a non-negative integer and cacheScope 'public' or 'private'");
  }

  server::CacheControl cacheControl;
  cacheControl.ttl = std::chrono::milliseconds(static_cast<std::int64_t>(result["ttlMs"].as<std::uint64_t>()));
  cacheControl.scope = *scope;
  return cacheControl;
}

static auto nextCursorOf(const jsoncons::json &result, std::string_view method) -> std::optional<std::string>
{
  if (!result.contains("nextCursor"))
  {
    return std::nullopt;
  }
  if (!result["nextCursor"].is_string())
  {
    throw std::runtime_error("Invalid '" + std::string(method) + "' response: nextCursor must be a string");
  }
  return result["nextCursor"].as<std::string>();
}

/// The `uri` of a received entry, for reporting; empty when it has none.
static auto reportedUri(const jsoncons::json &value) -> std::string
{
  return value.is_object() && value.contains("uri") && value["uri"].is_string() ? value["uri"].as<std::string>() : std::string();
}

/// The valid entries of a listing. An invalid entry is not loaded (spec
/// "Resources") and every copy of a URI listed more than once is left out
/// (none can be preferred); each goes to @p problems, in listing order, and
/// the other entries stay usable.
static auto parseEntries(const jsoncons::json &values, const SkillsClient &owner, std::vector<SkillEntryProblem> &problems) -> std::vector<RemoteSkill>
{
  std::vector<std::pair<std::size_t, Skill>> parsed;
  std::map<std::string, std::size_t> copies;
  std::size_t index = 0;
  for (const jsoncons::json &value : values.array_range())
  {
    try
    {
      Skill entry = Skill::fromJson(value);
      ++copies[detail::canonicalizeUri(entry.uri).value_or(entry.uri)];
      parsed.emplace_back(index, std::move(entry));
    }
    catch (const std::invalid_argument &error)
    {
      problems.push_back(SkillEntryProblem {index, reportedUri(value), error.what()});
    }
    ++index;
  }

  std::vector<RemoteSkill> skills;
  skills.reserve(parsed.size());
  for (auto &[position, entry] : parsed)
  {
    if (copies[detail::canonicalizeUri(entry.uri).value_or(entry.uri)] > 1)
    {
      problems.push_back(SkillEntryProblem {position, entry.uri, "the same uri is listed more than once"});
      continue;
    }
    SkillKey key = owner.keyFor(entry);
    skills.push_back(RemoteSkill {std::move(key), std::move(entry)});
  }
  std::sort(problems.begin(), problems.end(), [](const SkillEntryProblem &lhs, const SkillEntryProblem &rhs) -> bool { return lhs.index < rhs.index; });
  return skills;
}

/// One `skills/list` page as received, its entries not yet validated.
struct ReceivedSkillPage
{
  jsoncons::json entries = jsoncons::json::array();
  std::optional<std::string> nextCursor;
  std::optional<server::CacheControl> cacheControl;
};

static auto receiveSkillPage(client::Client &client, std::optional<std::string> cursor, const lifecycle::session::RequestOptions &options) -> ReceivedSkillPage
{
  jsoncons::json params = jsoncons::json::object();
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  jsoncons::json result = requestResult(client, kSkillsListMethod, std::move(params), options);
  if (!result.contains("skills") || !result["skills"].is_array())
  {
    throw std::runtime_error("Invalid 'skills/list' response: skills must be an array");
  }

  ReceivedSkillPage page;
  page.cacheControl = cacheControlOf(result, kSkillsListMethod, isModernSession(client));
  page.nextCursor = nextCursorOf(result, kSkillsListMethod);
  page.entries = std::move(result["skills"]);
  return page;
}

// ---------------------------------------------------------------------------
// skills/list, skills/get, resources/directory/read
// ---------------------------------------------------------------------------

auto SkillsClient::listSkills(std::optional<std::string> cursor, const lifecycle::session::RequestOptions &options) const -> SkillListPage
{
  requireSupported(kSkillsListMethod);

  ReceivedSkillPage received = receiveSkillPage(*client_, std::move(cursor), options);
  SkillListPage page;
  page.cacheControl = received.cacheControl;
  page.nextCursor = std::move(received.nextCursor);
  page.skills = parseEntries(received.entries, *this, page.problems);
  return page;
}

auto SkillsClient::listAllSkills(const lifecycle::session::RequestOptions &options) const -> SkillListPage
{
  requireSupported(kSkillsListMethod);

  // Validated as one listing, so a URI on two pages is a repeat like any other.
  jsoncons::json entries = jsoncons::json::array();
  SkillListPage all;
  bool first = true;
  client_->forEachPage([this, &options](const std::optional<std::string> &cursor) -> ReceivedSkillPage { return receiveSkillPage(*client_, cursor, options); },
                       [&entries, &all, &first](const ReceivedSkillPage &page) -> void
                       {
                         if (first)
                         {
                           all.cacheControl = page.cacheControl;
                           first = false;
                         }
                         for (const jsoncons::json &entry : page.entries.array_range())
                         {
                           entries.push_back(entry);
                         }
                       });
  all.skills = parseEntries(entries, *this, all.problems);
  return all;
}

auto SkillsClient::getSkill(const std::string &uri, const lifecycle::session::RequestOptions &options) const -> SkillGetResult
{
  requireSupported(kSkillsGetMethod);

  jsoncons::json params = jsoncons::json::object();
  params["uri"] = uri;
  const jsoncons::json result = requestResult(*client_, kSkillsGetMethod, std::move(params), options);
  if (!result.contains("skill"))
  {
    throw std::runtime_error("Invalid 'skills/get' response: skill is required");
  }

  Skill entry;
  try
  {
    entry = Skill::fromJson(result["skill"]);
  }
  catch (const std::invalid_argument &error)
  {
    throw SkillVerificationError(SkillVerificationFailure::kInvalidEntry, uri, std::string("skills/get returned an invalid entry for ") + uri + ": " + error.what());
  }

  const std::string root = entry.rootUri();
  if (detail::fileKey(root, entry.uri) != detail::fileKey(root, uri))
  {
    throw SkillVerificationError(SkillVerificationFailure::kInvalidEntry, uri, "skills/get for " + uri + " returned " + entry.uri);
  }

  SkillGetResult got;
  got.cacheControl = cacheControlOf(result, kSkillsGetMethod, isModernSession(*client_));
  got.skill.key = keyFor(entry);
  got.skill.entry = std::move(entry);
  return got;
}

/// One `resources/directory/read` page, walked by Client::forEachPage.
struct DirectoryPage
{
  std::vector<SkillDirectoryEntry> resources;
  std::optional<std::string> nextCursor;
  std::optional<server::CacheControl> cacheControl;
};

static auto readDirectoryPage(client::Client &client, const std::string &uri, const std::optional<std::string> &cursor, const lifecycle::session::RequestOptions &options)
  -> DirectoryPage
{
  jsoncons::json params = jsoncons::json::object();
  params["uri"] = uri;
  if (cursor.has_value())
  {
    params["cursor"] = *cursor;
  }
  const jsoncons::json result = requestResult(client, kResourcesDirectoryReadMethod, std::move(params), options);
  if (!result.contains("resources") || !result["resources"].is_array())
  {
    throw std::runtime_error("Invalid 'resources/directory/read' response: resources must be an array");
  }

  DirectoryPage page;
  page.nextCursor = nextCursorOf(result, kResourcesDirectoryReadMethod);
  page.cacheControl = cacheControlOf(result, kResourcesDirectoryReadMethod, isModernSession(client));
  for (const jsoncons::json &value : result["resources"].array_range())
  {
    try
    {
      SkillDirectoryEntry entry = SkillDirectoryEntry::fromJson(value);
      if (!detail::isDirectChildOf(uri, entry.uri))
      {
        throw std::invalid_argument("directory entry \"" + entry.uri + "\" is not a direct child of " + uri);
      }
      page.resources.push_back(std::move(entry));
    }
    catch (const std::invalid_argument &error)
    {
      throw std::runtime_error(std::string("Invalid 'resources/directory/read' response: ") + error.what());
    }
  }
  return page;
}

auto SkillsClient::readDirectory(const std::string &uri, const lifecycle::session::RequestOptions &options) const -> SkillDirectoryListing
{
  requireSupported(kResourcesDirectoryReadMethod);
  if (!directoryRead())
  {
    throw SkillsUnsupportedError("the server does not advertise directoryRead for " + std::string(kSkillsExtensionId) + " (required for "
                                 + std::string(kResourcesDirectoryReadMethod) + ")");
  }
  if (!detail::canonicalizeUri(uri).has_value())
  {
    throw std::invalid_argument("directory URI \"" + uri + "\" is invalid or contains an unsafe path segment");
  }

  SkillDirectoryListing listing;
  bool first = true;
  client_->forEachPage([this, &uri, &options](const std::optional<std::string> &cursor) -> DirectoryPage { return readDirectoryPage(*client_, uri, cursor, options); },
                       [&listing, &first](const DirectoryPage &page) -> void
                       {
                         if (first)
                         {
                           listing.cacheControl = page.cacheControl;
                           first = false;
                         }
                         listing.resources.insert(listing.resources.end(), page.resources.begin(), page.resources.end());
                       });
  return listing;
}

// ---------------------------------------------------------------------------
// resources/read with verification
// ---------------------------------------------------------------------------

/// Resolves @p reference against the skill root without leaving it.
static auto resolveReference(const std::string &root, std::string_view reference) -> std::optional<std::string>
{
  const std::string_view withoutFragment = reference.substr(0, reference.find('#'));
  if (withoutFragment.empty() || withoutFragment.find('?') != std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::size_t colon = withoutFragment.find(':');
  const std::size_t slash = withoutFragment.find('/');
  if (colon != std::string_view::npos && (slash == std::string_view::npos || colon < slash))
  {
    if (!detail::isWithinRoot(root, withoutFragment))
    {
      return std::nullopt;
    }
    return std::string(withoutFragment);
  }
  if (withoutFragment.front() == '/')
  {
    return std::nullopt;
  }

  std::vector<std::string> decodedSegments;
  for (const std::string &segment : detail::splitPath(withoutFragment))
  {
    if (segment == ".")
    {
      continue;
    }
    const std::string decoded = detail::percentDecode(segment);
    if (!detail::isSafePathSegment(decoded))
    {
      return std::nullopt;
    }
    decodedSegments.push_back(decoded);
  }
  if (decodedSegments.empty())
  {
    return std::nullopt;
  }

  std::string uri = root;
  for (const std::string &decoded : decodedSegments)
  {
    uri.push_back('/');
    uri += detail::percentEncodePathSegment(decoded);
  }
  return uri;
}

static auto resolveTarget(const Skill &entry, std::string_view reference) -> ReadTarget
{
  const std::string root = entry.rootUri();
  const std::optional<std::string> candidate = resolveReference(root, reference);
  const std::string shown = candidate.value_or(std::string(reference));
  if (!candidate.has_value())
  {
    throw SkillVerificationError(SkillVerificationFailure::kUnlisted, shown, std::string(reference) + " is not a file of the skill " + entry.uri);
  }

  ReadTarget target;
  target.manifest = detail::fileKey(root, *candidate) == detail::fileKey(root, entry.uri);
  if (entry.dynamic)
  {
    if (!target.manifest && !detail::isWithinRoot(root, *candidate))
    {
      throw SkillVerificationError(SkillVerificationFailure::kUnlisted, shown, shown + " is not a file of the skill " + entry.uri);
    }
    target.uri = target.manifest ? entry.uri : *candidate;
    return target;
  }

  // While acting on a skill, only files of the held manifest may be read.
  target.listed = entry.findResource(*candidate);
  if (!target.listed.has_value())
  {
    throw SkillVerificationError(SkillVerificationFailure::kUnlisted, shown, shown + " is not listed in the manifest of " + entry.uri);
  }
  target.uri = target.listed->uri;
  return target;
}

struct FetchedContent
{
  std::string bytes;
  std::optional<std::string> mimeType;
};

static auto fetchContent(client::Client &client, const std::string &root, const std::string &uri, const lifecycle::session::RequestOptions &options) -> FetchedContent
{
  jsoncons::json params = jsoncons::json::object();
  params["uri"] = uri;
  const jsoncons::json result = requestResult(client, kResourcesReadMethod, std::move(params), options);
  if (!result.contains("contents") || !result["contents"].is_array())
  {
    throw SkillVerificationError(SkillVerificationFailure::kInvalidContent, uri, "resources/read returned no contents for " + uri);
  }

  const std::string key = detail::fileKey(root, uri);
  for (const jsoncons::json &content : result["contents"].array_range())
  {
    if (!content.is_object() || !content.contains("uri") || !content["uri"].is_string() || detail::fileKey(root, content["uri"].as_string_view()) != key)
    {
      continue;
    }

    FetchedContent fetched;
    if (content.contains("mimeType") && content["mimeType"].is_string())
    {
      fetched.mimeType = content["mimeType"].as<std::string>();
    }
    if (content.contains("text") && content["text"].is_string())
    {
      fetched.bytes = content["text"].as<std::string>();
      return fetched;
    }
    if (content.contains("blob") && content["blob"].is_string())
    {
      std::optional<std::string> decoded = detail::decodeStandardBase64(content["blob"].as_string_view());
      if (!decoded.has_value())
      {
        throw SkillVerificationError(SkillVerificationFailure::kInvalidContent, uri, "resources/read returned an invalid base64 blob for " + uri);
      }
      fetched.bytes = std::move(*decoded);
      return fetched;
    }
  }
  throw SkillVerificationError(SkillVerificationFailure::kInvalidContent, uri, "resources/read returned no contents for " + uri);
}

static auto checkDynamicBudget(const SkillsClientOptions &options, const DynamicUsage &usage, std::uint64_t addBytes, const std::string &skillUri, const std::string &targetUri)
  -> void
{
  if (usage.files >= options.maxDynamicSkillFiles)
  {
    throw SkillVerificationError(
      SkillVerificationFailure::kSize, targetUri, "dynamic skill " + skillUri + " reached the client limit of " + std::to_string(options.maxDynamicSkillFiles) + " files");
  }
  if (addBytes > options.maxDynamicSkillBytes || usage.bytes > options.maxDynamicSkillBytes - addBytes)
  {
    throw SkillVerificationError(
      SkillVerificationFailure::kSize, targetUri, "dynamic skill " + skillUri + " exceeded the client limit of " + std::to_string(options.maxDynamicSkillBytes) + " bytes");
  }
}

static auto verifyManifestFrontmatter(const Skill &entry, const std::string &targetUri, SkillFileContent &file) -> void
{
  SkillMarkdown markdown;
  try
  {
    markdown = SkillMarkdown::parseRemote(file.bytes);
  }
  catch (const FrontmatterError &error)
  {
    throw SkillVerificationError(SkillVerificationFailure::kFrontmatter, targetUri, "the frontmatter of " + targetUri + " cannot be read: " + error.what());
  }

  const std::vector<std::string> differences = frontmatterDifferences(entry.frontmatter, markdown.frontmatter);
  if (!differences.empty())
  {
    std::string message = "the frontmatter of " + targetUri + " differs from the skill entry:";
    for (const std::string &difference : differences)
    {
      message += " " + difference + ";";
    }
    throw SkillVerificationError(SkillVerificationFailure::kFrontmatter, targetUri, message);
  }

  file.frontmatter = std::move(markdown.frontmatter);
  file.body = std::move(markdown.body);
}

auto SkillsClient::readSkillFile(const RemoteSkill &skill, std::string_view reference, const lifecycle::session::RequestOptions &options) const -> SkillFileContent
{
  requireSupported(kResourcesReadMethod);

  // A skill served by another server never causes a read here.
  if (skill.key.server != serverLabel_)
  {
    throw std::invalid_argument("skill " + skill.key.uri + " belongs to server \"" + skill.key.server + "\", not \"" + serverLabel_ + "\"");
  }
  if (skill.key.uri != skill.entry.uri)
  {
    throw std::invalid_argument("skill key " + skill.key.uri + " does not match its entry " + skill.entry.uri);
  }
  const std::vector<std::string> problems = skill.entry.problems();
  if (!problems.empty())
  {
    throw std::invalid_argument(skill.entry.uri + " is not a valid skill entry: " + problems.front());
  }

  const ReadTarget target = resolveTarget(skill.entry, reference);
  const std::string budgetKey = skill.entry.dynamic ? detail::canonicalizeUri(skill.entry.uri).value_or(skill.entry.uri) : std::string();
  if (skill.entry.dynamic)
  {
    const std::scoped_lock lock(dynamicState_->mutex);
    checkDynamicBudget(options_, dynamicState_->usageBySkill[budgetKey], 0U, skill.entry.uri, target.uri);
  }

  FetchedContent fetched = fetchContent(*client_, skill.entry.rootUri(), target.uri, options);

  if (target.listed.has_value())
  {
    if (static_cast<std::uint64_t>(fetched.bytes.size()) != target.listed->size)
    {
      throw SkillVerificationError(SkillVerificationFailure::kSize,
                                   target.uri,
                                   target.uri + " is " + std::to_string(fetched.bytes.size()) + " bytes; the skill entry lists " + std::to_string(target.listed->size));
    }
    const std::string digest = computeSkillDigest(fetched.bytes);
    if (digest != target.listed->digest)
    {
      throw SkillVerificationError(SkillVerificationFailure::kDigest, target.uri, target.uri + " has digest " + digest + "; the skill entry lists " + target.listed->digest);
    }
  }
  else if (skill.entry.dynamic)
  {
    const std::scoped_lock lock(dynamicState_->mutex);
    checkDynamicBudget(options_, dynamicState_->usageBySkill[budgetKey], static_cast<std::uint64_t>(fetched.bytes.size()), skill.entry.uri, target.uri);
  }

  SkillFileContent file;
  file.uri = target.uri;
  file.mimeType = std::move(fetched.mimeType);
  file.verified = target.listed.has_value();
  file.bytes = std::move(fetched.bytes);
  if (target.manifest)
  {
    verifyManifestFrontmatter(skill.entry, target.uri, file);
  }

  if (skill.entry.dynamic)
  {
    const auto acceptedBytes = static_cast<std::uint64_t>(file.bytes.size());
    const std::scoped_lock lock(dynamicState_->mutex);
    DynamicUsage &usage = dynamicState_->usageBySkill[budgetKey];
    checkDynamicBudget(options_, usage, acceptedBytes, skill.entry.uri, target.uri);
    ++usage.files;
    usage.bytes += acceptedBytes;
  }

  return file;
}

}  // namespace mcp::ext::skills

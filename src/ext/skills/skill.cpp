#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "mcp/ext/skills/skill.hpp"

#include <jsoncons/json.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include "mcp/ext/skills/constants.hpp"
#include "mcp/ext/skills/detail/skill_uri.hpp"
#include "mcp/ext/skills/digest.hpp"
#include "mcp/ext/skills/skill_directory_entry.hpp"
#include "mcp/ext/skills/skill_resource.hpp"

namespace mcp::ext::skills
{

static constexpr std::size_t kDigestHexLength = 64;
static constexpr std::size_t kMaxNameLength = 64;
static constexpr std::size_t kMaxDescriptionLength = 1024;
static constexpr std::size_t kMaxCompatibilityLength = 500;
static constexpr double kMaxExactJsonInteger = 9007199254740992.0;  // 2^53
static constexpr std::string_view kLowerHexDigits = "0123456789abcdef";
static constexpr unsigned kNibbleBits = 4U;
static constexpr unsigned kNibbleMask = 0x0FU;

auto computeSkillDigest(std::string_view bytes) -> std::string
{
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest {};
  unsigned int digestLength = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digestLength, EVP_sha256(), nullptr) != 1 || digestLength != digest.size())
  {
    throw std::runtime_error("SHA-256 digest computation failed");
  }

  std::string out(kDigestPrefix);
  out.reserve(kDigestPrefix.size() + kDigestHexLength);
  for (const unsigned char byte : digest)
  {
    const auto value = static_cast<unsigned>(byte);
    out.push_back(kLowerHexDigits[(value >> kNibbleBits) & kNibbleMask]);
    out.push_back(kLowerHexDigits[value & kNibbleMask]);
  }
  return out;
}

auto isValidSkillDigest(std::string_view digest) noexcept -> bool
{
  if (digest.size() != kDigestPrefix.size() + kDigestHexLength || digest.substr(0, kDigestPrefix.size()) != kDigestPrefix)
  {
    return false;
  }
  const std::string_view hex = digest.substr(kDigestPrefix.size());
  return std::all_of(hex.begin(), hex.end(), [](char character) -> bool { return kLowerHexDigits.find(character) != std::string_view::npos; });
}

static auto isValidSkillName(std::string_view name) -> bool
{
  if (name.empty() || name.size() > kMaxNameLength || name.front() == '-' || name.back() == '-' || name.find("--") != std::string_view::npos)
  {
    return false;
  }
  return std::all_of(
    name.begin(), name.end(), [](char character) -> bool { return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '-'; });
}

/// A JSON number that is a non-negative integer of at most 2^53 (sizes).
static auto nonNegativeInteger(const jsoncons::json &value) -> std::optional<std::uint64_t>
{
  if (value.is_uint64())
  {
    return value.as<std::uint64_t>();
  }
  if (value.is_double())
  {
    const double number = value.as<double>();
    if (number >= 0.0 && number <= kMaxExactJsonInteger && std::floor(number) == number)
    {
      return static_cast<std::uint64_t>(number);
    }
  }
  return std::nullopt;
}

static auto checkFrontmatterFields(const jsoncons::json &frontmatter, std::string_view rootUri, std::vector<std::string> &problems) -> void
{
  const std::string name = frontmatter.contains("name") && frontmatter["name"].is_string() ? frontmatter["name"].as<std::string>() : std::string();
  if (!isValidSkillName(name))
  {
    problems.push_back("frontmatter name \"" + name + "\" must be 1-64 lowercase letters, digits and single hyphens");
  }
  else if (detail::lastSegmentOf(rootUri) != name)
  {
    problems.push_back("frontmatter name \"" + name + "\" must equal the last skill path segment \"" + detail::lastSegmentOf(rootUri) + "\"");
  }

  const std::string description = frontmatter.contains("description") && frontmatter["description"].is_string() ? frontmatter["description"].as<std::string>() : std::string();
  if (description.empty() || detail::countCodePoints(description) > kMaxDescriptionLength)
  {
    problems.emplace_back("frontmatter description must be 1-1024 characters");
  }

  if (frontmatter.contains("compatibility"))
  {
    const jsoncons::json &compatibility = frontmatter["compatibility"];
    if (!compatibility.is_string() || compatibility.as_string_view().empty() || detail::countCodePoints(compatibility.as_string_view()) > kMaxCompatibilityLength)
    {
      problems.emplace_back("frontmatter compatibility must be a string of 1-500 characters");
    }
  }

  if (frontmatter.contains("metadata"))
  {
    const jsoncons::json &metadata = frontmatter["metadata"];
    const bool stringMap =
      metadata.is_object() && std::all_of(metadata.object_range().begin(), metadata.object_range().end(), [](const auto &member) -> bool { return member.value().is_string(); });
    if (!stringMap)
    {
      problems.emplace_back("frontmatter metadata must map strings to strings");
    }
  }
}

static auto checkManifest(const Skill &skill, const std::string &rootUri, std::vector<std::string> &problems) -> void
{
  const std::string selfKey = detail::fileKey(rootUri, skill.uri);
  std::set<std::string> seen;
  bool hasSelf = false;
  for (const SkillResource &resource : skill.resources)
  {
    if (!isValidSkillDigest(resource.digest))
    {
      problems.push_back("resource \"" + resource.uri + "\" has a digest that is not sha256: and 64 lowercase hex characters");
    }
    if (resource.uri.find_first_of("?#") != std::string::npos)
    {
      problems.push_back("resource \"" + resource.uri + "\" must not have a query or fragment");
      continue;
    }
    if (!detail::isWithinRoot(rootUri, resource.uri))
    {
      problems.push_back("resource \"" + resource.uri + "\" is outside the skill directory " + rootUri + " or contains an unsafe path segment");
      continue;
    }

    const std::string key = detail::fileKey(rootUri, resource.uri);
    if (!seen.insert(key).second)
    {
      problems.push_back("resource \"" + resource.uri + "\" is listed more than once");
    }

    if (key == selfKey)
    {
      hasSelf = true;
    }
  }

  if (!hasSelf)
  {
    problems.push_back("resources must include " + skill.uri);
  }
}

auto Skill::problems() const -> std::vector<std::string>
{
  std::vector<std::string> found;
  const std::optional<std::string> root = detail::skillRootUri(uri);
  if (!root.has_value())
  {
    found.push_back("uri \"" + uri + "\" must be a URI ending in /SKILL.md inside a named directory");
    return found;
  }

  if (!frontmatter.is_object())
  {
    found.emplace_back("frontmatter must be an object");
    return found;
  }

  checkFrontmatterFields(frontmatter, *root, found);
  if (!dynamic)
  {
    checkManifest(*this, *root, found);
  }
  return found;
}

auto Skill::rootUri() const -> std::string
{
  return detail::skillRootUri(uri).value_or(std::string());
}

auto Skill::findResource(std::string_view fileUri) const -> std::optional<SkillResource>
{
  const std::string root = rootUri();
  if (root.empty())
  {
    return std::nullopt;
  }

  const std::string key = detail::fileKey(root, fileUri);
  const auto match = std::find_if(resources.begin(), resources.end(), [&root, &key](const SkillResource &resource) -> bool { return detail::fileKey(root, resource.uri) == key; });
  if (match == resources.end())
  {
    return std::nullopt;
  }
  return *match;
}

auto Skill::toJson() const -> jsoncons::json
{
  jsoncons::json value = jsoncons::json::object();
  value["uri"] = uri;
  value["frontmatter"] = frontmatter;
  if (dynamic)
  {
    value["resources"] = std::string(kDynamicResources);
  }
  else
  {
    jsoncons::json manifest = jsoncons::json::array();
    manifest.reserve(resources.size());
    for (const SkillResource &resource : resources)
    {
      jsoncons::json entry = jsoncons::json::object();
      entry["uri"] = resource.uri;
      entry["digest"] = resource.digest;
      entry["size"] = resource.size;
      manifest.push_back(std::move(entry));
    }
    value["resources"] = std::move(manifest);
  }
  if (meta.has_value())
  {
    value["_meta"] = *meta;
  }
  return value;
}

static auto parseResources(const jsoncons::json &resources, Skill &skill, std::vector<std::string> &problems) -> void
{
  if (resources.is_string() && resources.as_string_view() == kDynamicResources)
  {
    skill.dynamic = true;
    return;
  }
  if (!resources.is_array())
  {
    problems.emplace_back("resources must be an array or the string \"dynamic\"");
    return;
  }

  for (const jsoncons::json &item : resources.array_range())
  {
    const bool shaped = item.is_object() && item.contains("uri") && item["uri"].is_string() && item.contains("digest") && item["digest"].is_string() && item.contains("size");
    const std::optional<std::uint64_t> size = shaped ? nonNegativeInteger(item["size"]) : std::nullopt;
    if (!shaped || !size.has_value())
    {
      problems.emplace_back("every resource must be an object with string uri, string digest and a non-negative integer size");
      continue;
    }
    skill.resources.push_back(SkillResource {item["uri"].as<std::string>(), item["digest"].as<std::string>(), *size});
  }
}

auto Skill::fromJson(const jsoncons::json &value) -> Skill
{
  std::vector<std::string> problems;
  Skill skill;
  if (!value.is_object())
  {
    throw std::invalid_argument("skill entry must be an object");
  }

  if (value.contains("uri") && value["uri"].is_string())
  {
    skill.uri = value["uri"].as<std::string>();
  }
  else
  {
    problems.emplace_back("uri must be a string");
  }

  const bool frontmatterShaped = value.contains("frontmatter") && value["frontmatter"].is_object() && value["frontmatter"].contains("name")
    && value["frontmatter"]["name"].is_string() && value["frontmatter"].contains("description") && value["frontmatter"]["description"].is_string();
  if (frontmatterShaped)
  {
    skill.frontmatter = value["frontmatter"];
  }
  else
  {
    problems.emplace_back("frontmatter must be an object with string name and description");
  }

  if (value.contains("resources"))
  {
    parseResources(value["resources"], skill, problems);
  }
  else
  {
    problems.emplace_back("resources is required");
  }

  if (value.contains("_meta"))
  {
    if (value["_meta"].is_object())
    {
      skill.meta = value["_meta"];
    }
    else
    {
      problems.emplace_back("_meta must be an object");
    }
  }

  if (problems.empty())
  {
    problems = skill.problems();
  }

  if (!problems.empty())
  {
    std::string message = "invalid skill entry";
    if (!skill.uri.empty())
    {
      message += " " + skill.uri;
    }
    for (const std::string &problem : problems)
    {
      message += "; " + problem;
    }
    throw std::invalid_argument(message);
  }
  return skill;
}

auto SkillDirectoryEntry::isDirectory() const -> bool
{
  return mimeType.has_value() && *mimeType == kDirectoryMimeType;
}

auto SkillDirectoryEntry::toJson() const -> jsoncons::json
{
  jsoncons::json value = jsoncons::json::object();
  value["uri"] = uri;
  value["name"] = name;
  if (mimeType.has_value())
  {
    value["mimeType"] = *mimeType;
  }
  if (size.has_value())
  {
    value["size"] = *size;
  }
  return value;
}

auto SkillDirectoryEntry::fromJson(const jsoncons::json &value) -> SkillDirectoryEntry
{
  if (!value.is_object() || !value.contains("uri") || !value["uri"].is_string() || !value.contains("name") || !value["name"].is_string())
  {
    throw std::invalid_argument("directory entry must be an object with string uri and name");
  }

  SkillDirectoryEntry entry;
  entry.uri = value["uri"].as<std::string>();
  entry.name = value["name"].as<std::string>();
  if (!detail::canonicalizeUri(entry.uri).has_value())
  {
    throw std::invalid_argument("directory entry uri \"" + entry.uri + "\" is invalid or contains an unsafe path segment");
  }
  if (!detail::isSafePathSegment(entry.name))
  {
    throw std::invalid_argument("directory entry name \"" + entry.name + "\" is not a safe path segment");
  }
  if (value.contains("mimeType"))
  {
    if (!value["mimeType"].is_string())
    {
      throw std::invalid_argument("directory entry mimeType must be a string");
    }
    entry.mimeType = value["mimeType"].as<std::string>();
  }
  if (value.contains("size"))
  {
    entry.size = nonNegativeInteger(value["size"]);
    if (!entry.size.has_value())
    {
      throw std::invalid_argument("directory entry size must be a non-negative integer");
    }
  }
  return entry;
}

}  // namespace mcp::ext::skills

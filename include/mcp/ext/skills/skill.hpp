#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/skills/skill_resource.hpp>

namespace mcp::ext::skills
{

/**
 * @brief The entry for one skill (`Skill` of the Skills extension), as served
 * by `skills/list` and `skills/get`.
 *
 * `frontmatter` is the SKILL.md YAML frontmatter rendered as a JSON object.
 * `resources` is the complete manifest (SKILL.md and every supporting file)
 * unless `dynamic` is true, in which case the wire value is the string
 * "dynamic" and `resources` is empty.
 */
struct MCP_SDK_EXPORT Skill
{
  std::string uri;
  jsoncons::json frontmatter = jsoncons::json::object();
  std::vector<SkillResource> resources;
  bool dynamic = false;
  /// The entry's `_meta` object, if any.
  std::optional<jsoncons::json> meta;

  /// The wire form of this entry.
  [[nodiscard]] auto toJson() const -> jsoncons::json;

  /**
   * @brief Parses and validates an entry received from a peer.
   * @throws std::invalid_argument naming every problem: wrong member types, a
   * malformed digest, a `uri` that is not a `.../SKILL.md` URI whose last
   * directory segment equals `frontmatter.name`, an Agent Skills rule broken,
   * or a manifest that misses SKILL.md, repeats a file or lists a file
   * outside the skill directory.
   */
  [[nodiscard]] static auto fromJson(const jsoncons::json &value) -> Skill;

  /// Every rule this entry breaks (see fromJson); empty when it is valid.
  [[nodiscard]] auto problems() const -> std::vector<std::string>;

  /// The skill's root directory URI: `uri` without the `/SKILL.md` suffix;
  /// empty when `uri` is not a SKILL.md URI.
  [[nodiscard]] auto rootUri() const -> std::string;

  /// The manifest entry for @p fileUri, matched however either side
  /// percent-encodes the file name; std::nullopt when it is not listed.
  [[nodiscard]] auto findResource(std::string_view fileUri) const -> std::optional<SkillResource>;
};

}  // namespace mcp::ext::skills

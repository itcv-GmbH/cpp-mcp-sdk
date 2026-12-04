#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/ext/skills/dynamic_skill.hpp>
#include <mcp/ext/skills/skill.hpp>
#include <mcp/ext/skills/skill_catalog_options.hpp>
#include <mcp/ext/skills/skill_directory_entry.hpp>
#include <mcp/ext/skills/skill_file.hpp>
#include <mcp/server/resource_content.hpp>

namespace mcp::ext::skills
{

/**
 * @brief The skills a server publishes, built from a directory on disk, from
 * memory, or from generators (SKL-07).
 *
 * A skill is a directory holding a `SKILL.md`; its path below the tree root
 * becomes its URI, `skill://<skill-path>/SKILL.md`, and every file below the
 * directory (nested skills' files included) is in its manifest with the
 * SHA-256 digest and size of the exact bytes served. Names starting with `.`
 * are skipped. A skill above 512 files or 16 MiB is registered and reported
 * through SkillCatalogOptions::onWarning, as is every file or skill entry
 * whose response would exceed SkillCatalogOptions::maxMessageSizeBytes.
 *
 * Every add is all or nothing and throws std::invalid_argument naming each
 * problem: malformed or missing frontmatter, a `name` that breaks the Agent
 * Skills rules or differs from the directory name, a path that leaves its
 * tree (`..`, an absolute path, backslash, `:`, Windows reserved device
 * names, trailing `.`/space, or a symlink or special file on disk), a
 * `SKILL.md` at the tree root, a URI another skill already uses, or a
 * directory exceeding SkillCatalogOptions::maxDirectoryFiles or
 * SkillCatalogOptions::maxDirectoryBytes. Disk-backed files are hashed at
 * registration and re-checked on every read through a bounded, no-follow
 * descriptor/handle reader; a file that changed since is not served.
 *
 * Not thread-safe while being built; a SkillsServer holds it read-only and
 * reads it from concurrent request threads, so the SkillCatalogOptions and
 * DynamicSkill callbacks must be thread-safe.
 */
class MCP_SDK_EXPORT SkillCatalog
{
public:
  explicit SkillCatalog(SkillCatalogOptions options = {});
  ~SkillCatalog();

  SkillCatalog(const SkillCatalog &) = delete;
  auto operator=(const SkillCatalog &) -> SkillCatalog & = delete;
  SkillCatalog(SkillCatalog &&other) noexcept;
  auto operator=(SkillCatalog &&other) noexcept -> SkillCatalog &;

  /// Registers every skill below @p root.
  /// @throws std::runtime_error when @p root cannot be read.
  auto addDirectory(const std::filesystem::path &root) -> void;

  /// Registers every skill of an in-memory tree.
  auto addFiles(const std::vector<SkillFile> &files) -> void;

  /// Registers a generated skill (entry `resources` is "dynamic").
  auto addDynamicSkill(DynamicSkill skill) -> void;

  /// Every entry, sorted by URI.
  [[nodiscard]] auto skills() const -> std::vector<Skill>;

  [[nodiscard]] auto options() const noexcept -> const SkillCatalogOptions &;

  /// The entry whose SKILL.md URI is @p uri.
  [[nodiscard]] auto findSkill(std::string_view uri) const -> std::optional<Skill>;

  /**
   * @brief The content served for the skill file @p uri: text when its bytes
   * are valid UTF-8, a base64 blob otherwise. std::nullopt when no skill
   * serves @p uri (directories included).
   * @throws server::ResourceReadError (-32603) when a disk-backed file no
   * longer matches its manifest entry or cannot be read.
   */
  [[nodiscard]] auto readFile(std::string_view uri) const -> std::optional<server::ResourceContent>;

  /// Direct children of the directory resource @p uri (a skill root or a
  /// directory inside a skill), sorted by URI; std::nullopt when @p uri is
  /// not one.
  [[nodiscard]] auto readDirectory(std::string_view uri) const -> std::optional<std::vector<SkillDirectoryEntry>>;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::ext::skills

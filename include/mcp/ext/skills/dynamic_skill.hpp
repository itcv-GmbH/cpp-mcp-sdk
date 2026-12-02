#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::ext::skills
{

/**
 * @brief A skill whose content is generated, so its entry carries
 * `"resources": "dynamic"` instead of a manifest with digests.
 *
 * `skillPath` is the `/`-separated skill path (`reports/daily`); its last
 * segment must equal the frontmatter `name`. `readFile` returns the current
 * bytes of a file given its `/`-separated path relative to the skill root
 * (`SKILL.md`, `templates/a.md`), or std::nullopt when there is no such file.
 * The frontmatter published in the entry is read from `SKILL.md` when the
 * skill is added; hosts compare it with every SKILL.md they read, so the
 * generator must keep the frontmatter stable.
 *
 * `listDirectory` (optional) returns the direct children of a directory
 * given its relative path (empty for the skill root), directories with a
 * trailing `/`, or std::nullopt when it is not a directory. Without it the
 * skill's directories are not readable through `resources/directory/read`.
 */
struct DynamicSkill
{
  std::string skillPath;
  std::function<std::optional<std::string>(std::string_view relativePath)> readFile;
  std::function<std::optional<std::vector<std::string>>(std::string_view relativeDirectory)> listDirectory;
};

}  // namespace mcp::ext::skills

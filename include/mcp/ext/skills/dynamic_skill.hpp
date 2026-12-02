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
 * A listed name that is not a safe path segment (empty, `.`, `..`, with
 * `/`, `\`, `:` or NUL, or refused by the device rule below) is left out.
 *
 * Paths reaching either callback come from requests, decoded from the URI,
 * and are checked first: valid UTF-8 with no empty, `.` or `..` segment and
 * no `\`, `:` or NUL, so they never name a drive, a share or a parent; and
 * no segment that is a reserved DOS device name in any case and with any
 * extension (`CON`, `nul.md`, `COM1`, `LPT` with a superscript digit,
 * `CONIN$`) or that ends in `.` or a space. Any other path is answered as an
 * unknown resource (-32602 on 2026-07-28) without a call. A path is still
 * untrusted input: map it to content without passing it to the file system
 * unchecked. Both callbacks are called from concurrent request threads and
 * must be thread-safe.
 */
struct DynamicSkill
{
  std::string skillPath;
  std::function<std::optional<std::string>(std::string_view relativePath)> readFile;
  std::function<std::optional<std::vector<std::string>>(std::string_view relativeDirectory)> listDirectory;
};

}  // namespace mcp::ext::skills

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/**
 * @brief A SKILL.md split into its YAML frontmatter (as JSON) and markdown body.
 *
 * Scalar typing follows the YAML 1.2 core schema, the typing the TypeScript
 * SDK and the conformance suite use: a plain (unquoted) scalar is `null`
 * (`~`, `null`, empty), a boolean (`true`/`false` in lower, title or upper
 * case), an integer (decimal, `0o` octal, `0x` hex) or a float; everything
 * else, and every quoted or block scalar, is a string. A float with an
 * integral value is rendered as a JSON integer (`1.0` -> `1`, as JavaScript
 * does); `.inf` and `.nan` have no JSON form and are refused. YAML 1.1 words
 * such as `yes`, `no`, `on` and `off` stay strings.
 *
 * parse() is strict, for skills this SDK publishes: anchors, aliases,
 * explicit tags, duplicate keys, non-string keys, more than one document,
 * NUL bytes, invalid UTF-8 and nesting deeper than 32 levels are refused, so
 * the JSON never differs from what another YAML 1.2 reader would produce.
 */
struct MCP_SDK_EXPORT SkillMarkdown
{
  jsoncons::json frontmatter = jsoncons::json::object();
  std::string body;

  /**
   * @brief Splits @p markdown at its `---` lines and parses the frontmatter.
   * A UTF-8 byte order mark and CRLF line endings are accepted.
   * @throws FrontmatterError when there is no frontmatter, it is malformed
   * or not a mapping, or it breaks a rule above.
   */
  [[nodiscard]] static auto parse(std::string_view markdown) -> SkillMarkdown;

  /**
   * @brief As parse(), for a SKILL.md read from a server (SKL-11): the
   * explicit tags of the YAML 1.2 core schema (`!!str`, `!!int`, `!!float`,
   * `!!bool`, `!!null`, `!!map`, `!!seq` and the non-specific `!`) are
   * accepted and resolve as that schema defines.
   *
   * The extension does not constrain the skill format (spec "Skill Format")
   * and only a discrepancy with the entry fails verification (spec
   * "Frontmatter Verification"), so a peer's valid YAML is not refused for
   * style. Still refused: other tags (no JSON form is defined for them);
   * `.inf` and `.nan` (no JSON form, so no entry can equal them); anchors and
   * aliases (an alias multiplies untrusted input on expansion); and the
   * structural rules of parse().
   * @throws FrontmatterError as parse(), and for a value its tag does not
   * accept (`!!int abc`, `!!map [a]`).
   */
  [[nodiscard]] static auto parseRemote(std::string_view markdown) -> SkillMarkdown;
};

/**
 * @brief Field-by-field differences between a skill entry's frontmatter and
 * the frontmatter parsed from its SKILL.md: every key both ways, arrays in
 * order, numbers by value, no type coercion. Empty when they are identical.
 */
MCP_SDK_EXPORT auto frontmatterDifferences(const jsoncons::json &entry, const jsoncons::json &parsed) -> std::vector<std::string>;

}  // namespace mcp::ext::skills

#pragma once

#include <optional>
#include <string>

#include <jsoncons/json.hpp>

namespace mcp::ext::skills
{

/// A skill file read and checked by SkillsClient::readSkillFile.
struct SkillFileContent
{
  /// The URI requested: the manifest's spelling of the file.
  std::string uri;
  std::optional<std::string> mimeType;
  /// Exactly the bytes the manifest digest covers.
  std::string bytes;
  /// Size and digest were checked against the manifest; false only for a
  /// skill whose `resources` is "dynamic".
  bool verified = false;
  /// The skill's own SKILL.md only: its frontmatter, equal to the entry's.
  std::optional<jsoncons::json> frontmatter;
  /// The skill's own SKILL.md only: the markdown after the frontmatter.
  std::optional<std::string> body;
};

}  // namespace mcp::ext::skills

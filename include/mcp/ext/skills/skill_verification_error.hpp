#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/// Why SkillsClient refused an entry or a file.
enum class SkillVerificationFailure : std::uint8_t
{
  /// The server sent an entry that breaks the Skill rules.
  kInvalidEntry,
  /// The file is not in the held manifest, or not inside the skill (nothing was requested).
  kUnlisted,
  /// The bytes read differ in length from the manifest `size`, or a dynamic
  /// skill exceeded SkillsClientOptions::maxDynamicSkillFiles / maxDynamicSkillBytes.
  kSize,
  /// The bytes read have another SHA-256 digest than the manifest.
  kDigest,
  /// SKILL.md frontmatter is unreadable or differs from the entry's.
  kFrontmatter,
  /// The `resources/read` result has no usable content for the file.
  kInvalidContent,
};

/// A verification failure: the content must not be used. Treat it as a
/// changed skill and refresh the entry with `skills/get`.
class MCP_SDK_EXPORT SkillVerificationError final : public std::runtime_error
{
public:
  SkillVerificationError(SkillVerificationFailure failure, std::string uri, const std::string &message)
    : std::runtime_error(message)
    , failure_(failure)
    , uri_(std::move(uri))
  {
  }

  [[nodiscard]] auto failure() const noexcept -> SkillVerificationFailure { return failure_; }
  [[nodiscard]] auto uri() const noexcept -> const std::string & { return uri_; }

private:
  SkillVerificationFailure failure_;
  std::string uri_;
};

}  // namespace mcp::ext::skills

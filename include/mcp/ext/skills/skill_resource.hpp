#pragma once

#include <cstdint>
#include <string>

namespace mcp::ext::skills
{

/// One file of a skill's manifest: its URI, the SHA-256 digest of its raw
/// bytes (`sha256:` + 64 lowercase hex characters) and their length.
struct SkillResource
{
  std::string uri;
  std::string digest;
  std::uint64_t size = 0;

  friend auto operator==(const SkillResource &lhs, const SkillResource &rhs) -> bool { return lhs.uri == rhs.uri && lhs.digest == rhs.digest && lhs.size == rhs.size; }
  friend auto operator!=(const SkillResource &lhs, const SkillResource &rhs) -> bool { return !(lhs == rhs); }
};

}  // namespace mcp::ext::skills

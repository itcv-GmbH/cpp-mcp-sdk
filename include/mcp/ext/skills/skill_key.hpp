#pragma once

#include <string>
#include <tuple>

namespace mcp::ext::skills
{

/// The identity of an MCP-served skill: the host's label for the server
/// that serves it and the skill's SKILL.md URI (SKL-13). Two servers can
/// serve the same URI as two unrelated skills, so never key on `uri` alone.
struct SkillKey
{
  std::string server;
  std::string uri;

  friend auto operator==(const SkillKey &lhs, const SkillKey &rhs) -> bool { return lhs.server == rhs.server && lhs.uri == rhs.uri; }
  friend auto operator!=(const SkillKey &lhs, const SkillKey &rhs) -> bool { return !(lhs == rhs); }
  friend auto operator<(const SkillKey &lhs, const SkillKey &rhs) -> bool { return std::tie(lhs.server, lhs.uri) < std::tie(rhs.server, rhs.uri); }
};

}  // namespace mcp::ext::skills

#pragma once

#include <mcp/ext/skills/skill.hpp>
#include <mcp/ext/skills/skill_key.hpp>

namespace mcp::ext::skills
{

/// A validated skill entry received from a server, with its identity
/// (server label, URI). SkillsClient reads files only of entries it holds.
struct RemoteSkill
{
  SkillKey key;
  Skill entry;
};

}  // namespace mcp::ext::skills

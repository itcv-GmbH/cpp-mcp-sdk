#pragma once

#include <cstddef>
#include <cstdint>

#include <mcp/ext/skills/constants.hpp>

namespace mcp::ext::skills
{

/// Options of a SkillsClient.
struct SkillsClientOptions
{
  /**
   * @brief Hard caps on what SkillsClient::readSkillFile() accepts per
   * `"dynamic"` skill (whose entry carries no static manifest).
   *
   * Defaults match the per-skill specification limits (512 files, 16 MiB).
   * Counting is per dynamic skill across calls on the client (including its
   * `SKILL.md`): hitting either cap throws SkillVerificationError with
   * SkillVerificationFailure::kSize and returns no content (once the file
   * count cap is reached, no further `resources/read` request is sent). Zero
   * refuses every read of a dynamic skill (it does not mean unlimited).
   */
  std::size_t maxDynamicSkillFiles = kMaxSkillFiles;
  std::uint64_t maxDynamicSkillBytes = kMaxSkillBytes;
};

}  // namespace mcp::ext::skills

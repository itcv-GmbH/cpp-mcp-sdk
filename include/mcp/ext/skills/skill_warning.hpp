#pragma once

#include <string>

namespace mcp::ext::skills
{

/// A condition worth reporting that does not stop registration or serving:
/// a skill above the 512-file or 16 MiB limit, a file or skill entry whose
/// response would exceed SkillCatalogOptions::maxMessageSizeBytes, an entry
/// that is skipped, or a served file that changed on disk. `path` is
/// relative to the tree root.
struct SkillWarning
{
  std::string path;
  std::string message;
};

}  // namespace mcp::ext::skills

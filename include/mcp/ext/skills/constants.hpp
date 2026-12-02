#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mcp::ext::skills
{

/// Extension identifier of Skills over MCP (ext-skills `specification/beta/skills.mdx`).
inline constexpr std::string_view kSkillsExtensionId = "io.modelcontextprotocol/skills";

inline constexpr std::string_view kSkillsListMethod = "skills/list";
inline constexpr std::string_view kSkillsGetMethod = "skills/get";
/// Served only while the server advertises `directoryRead: true`.
inline constexpr std::string_view kResourcesDirectoryReadMethod = "resources/directory/read";

/// Setting of the extension's settings object.
inline constexpr std::string_view kDirectoryReadSetting = "directoryRead";

inline constexpr std::string_view kSkillUriScheme = "skill://";
inline constexpr std::string_view kSkillManifestFileName = "SKILL.md";
inline constexpr std::string_view kSkillMarkdownMimeType = "text/markdown";
inline constexpr std::string_view kDirectoryMimeType = "inode/directory";
/// The `resources` value of a skill whose content cannot carry stable digests.
inline constexpr std::string_view kDynamicResources = "dynamic";
inline constexpr std::string_view kDigestPrefix = "sha256:";

/// Per-skill limits every conforming host supports (spec "Limits").
inline constexpr std::size_t kMaxSkillFiles = 512;
inline constexpr std::uint64_t kMaxSkillBytes = 16ULL * 1024ULL * 1024ULL;

/// Default `skills/list` and `resources/directory/read` page size.
inline constexpr std::size_t kDefaultSkillsPageSize = 100;

}  // namespace mcp::ext::skills

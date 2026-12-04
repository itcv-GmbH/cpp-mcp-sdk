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

/// Default hard caps enforced by SkillCatalog::addDirectory() when walking
/// a directory tree (16 maximum-size skills).
inline constexpr std::size_t kDefaultMaxDirectoryFiles = static_cast<std::size_t>(16U) * kMaxSkillFiles;
inline constexpr std::uint64_t kDefaultMaxDirectoryBytes = 16ULL * kMaxSkillBytes;

/**
 * @brief The `limits.maxMessageSizeBytes` both peers need for every skill
 * within those limits: 24 MiB.
 *
 * Each file travels whole in one `resources/read` response, as base64 when
 * its bytes are not UTF-8 (a 16 MiB file becomes 21.3 MiB) and as JSON text
 * otherwise, where every quote, backslash and line break costs two bytes and
 * other control characters six. The SDK's default limit,
 * security::kDefaultMaxMessageSizeBytes (1 MiB), is far lower: with it a
 * binary file above about 750 KiB cannot be read. Hosts **MUST** support
 * skills up to 16 MiB (spec "Limits"), so a host configures its client
 * transport (`HttpClientOptions::limits`, `StdioClientOptions::limits`) and a
 * server its transport and SkillCatalogOptions::maxMessageSizeBytes to at
 * least this value.
 */
inline constexpr std::size_t kRequiredMaxMessageSizeBytes = 24ULL * 1024ULL * 1024ULL;

/// Default `skills/list` and `resources/directory/read` page size.
inline constexpr std::size_t kDefaultSkillsPageSize = 100;

}  // namespace mcp::ext::skills

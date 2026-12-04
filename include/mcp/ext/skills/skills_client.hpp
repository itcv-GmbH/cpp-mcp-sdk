#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/client/client.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/skills/remote_skill.hpp>
#include <mcp/ext/skills/skill_directory_listing.hpp>
#include <mcp/ext/skills/skill_file_content.hpp>
#include <mcp/ext/skills/skill_get_result.hpp>
#include <mcp/ext/skills/skill_key.hpp>
#include <mcp/ext/skills/skill_list_page.hpp>
#include <mcp/ext/skills/skills_client_options.hpp>
#include <mcp/lifecycle/session/request_options.hpp>
namespace mcp::ext::skills
{

/**
 * @brief Host side of the Skills extension for one connected server
 * (SKL-09 to SKL-13).
 *
 * Use it after the client negotiated (`initialize` or `server/discover`).
 * Every call requires the server's advertisement of the extension and throws
 * SkillsUnsupportedError without sending anything otherwise; readDirectory
 * also requires `directoryRead: true`. Entries are validated on receipt and
 * keyed by (server label, URI). Listing and getting never read a file;
 * readSkillFile reads exactly the file asked for, only if the held entry
 * lists it, and returns it only after its size, SHA-256 digest and (for the
 * skill's SKILL.md) frontmatter match the entry. Approval, origin tagging
 * and caching policy stay with the host.
 *
 * Message size: each file arrives whole in one `resources/read` response,
 * and the client's transport refuses a response above its
 * `limits.maxMessageSizeBytes`, by default 1 MiB. Hosts **MUST** support
 * skills of up to 16 MiB (spec "Limits"); configure the transport the client
 * connects with (`HttpClientOptions::limits`, `StdioClientOptions::limits`)
 * to at least kRequiredMaxMessageSizeBytes. With a lower limit a larger file
 * is never returned: over Streamable HTTP the call fails with
 * std::runtime_error (error -32603); over stdio the response is dropped and
 * the call ends only at its RequestOptions::timeout, so set one.
 */
class MCP_SDK_EXPORT SkillsClient
{
public:
  /// @p serverLabel is the host's own label for the server (never the
  /// server's self-reported name). @throws std::invalid_argument when
  /// @p client is null or @p serverLabel is empty.
  SkillsClient(std::shared_ptr<client::Client> client, std::string serverLabel, SkillsClientOptions options = {});
  ~SkillsClient();
  SkillsClient(const SkillsClient &other);
  auto operator=(const SkillsClient &other) -> SkillsClient &;
  SkillsClient(SkillsClient &&other) noexcept;
  auto operator=(SkillsClient &&other) noexcept -> SkillsClient &;

  [[nodiscard]] auto serverLabel() const noexcept -> const std::string &;
  [[nodiscard]] auto options() const noexcept -> const SkillsClientOptions &;

  [[nodiscard]] auto supported() const -> bool;

  /// The server advertised `directoryRead: true`.
  [[nodiscard]] auto directoryRead() const -> bool;

  /// The identity of @p entry when served by this client's server.
  [[nodiscard]] auto keyFor(const Skill &entry) const -> SkillKey;

  /**
   * @brief One `skills/list` page.
   *
   * An invalid entry, or every copy of a URI the page lists more than once,
   * is left out of `skills` and reported in `problems`; the page's other
   * entries are returned.
   * @throws SkillsUnsupportedError, std::runtime_error for an error response,
   * a result without a `skills` array, or a 2026-07-28 page without
   * `resultType`, `ttlMs` or `cacheScope`.
   */
  [[nodiscard]] auto listSkills(std::optional<std::string> cursor = std::nullopt, const lifecycle::session::RequestOptions &options = {}) const -> SkillListPage;

  /// Every `skills/list` page walked into one (cycle and page-count
  /// bounded). As within a page, every copy of a URI listed more than once
  /// is left out and reported in `problems`.
  [[nodiscard]] auto listAllSkills(const lifecycle::session::RequestOptions &options = {}) const -> SkillListPage;

  /// The entry for the skill whose SKILL.md is @p uri, listed or not.
  /// @throws as listSkills, and SkillVerificationError when the server
  /// answers with another skill.
  [[nodiscard]] auto getSkill(const std::string &uri, const lifecycle::session::RequestOptions &options = {}) const -> SkillGetResult;

  /**
   * @brief Reads and verifies one file of @p skill.
   *
   * @p reference is a path relative to the skill root (`references/GUIDE.md`)
   * or an absolute URI; a fragment is ignored. The file must be listed in
   * the held entry (checked before any request, whatever percent-encoding
   * either side uses) and is requested by the entry's URI. For a "dynamic"
   * skill any safe file path inside the skill directory may be read, bounded
   * by SkillsClientOptions::maxDynamicSkillFiles and maxDynamicSkillBytes;
   * size and digest cannot be checked (`verified` is false) but SKILL.md
   * frontmatter is.
   * @throws SkillVerificationError (kUnlisted before any request; kSize for
   * manifest size mismatch or dynamic skill cap hit; kDigest, kFrontmatter,
   * kInvalidContent after read), SkillsUnsupportedError,
   * std::invalid_argument when @p skill was obtained from another server or
   * is not a valid entry.
   */
  [[nodiscard]] auto readSkillFile(const RemoteSkill &skill, std::string_view reference = "SKILL.md", const lifecycle::session::RequestOptions &options = {}) const
    -> SkillFileContent;

  /// The direct children of directory @p uri, every page walked. Refuses
  /// entries with unsafe URIs/names or outside @p uri.
  /// @throws SkillsUnsupportedError when `directoryRead` is not advertised.
  [[nodiscard]] auto readDirectory(const std::string &uri, const lifecycle::session::RequestOptions &options = {}) const -> SkillDirectoryListing;

private:
  struct DynamicBudgetState;

  auto requireSupported(std::string_view method) const -> void;

  std::shared_ptr<client::Client> client_;
  std::string serverLabel_;
  SkillsClientOptions options_;
  std::shared_ptr<DynamicBudgetState> dynamicState_;
};

}  // namespace mcp::ext::skills

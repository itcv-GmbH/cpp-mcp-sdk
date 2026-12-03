#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include <mcp/ext/skills/constants.hpp>
#include <mcp/ext/skills/skill_warning.hpp>
#include <mcp/security/runtime_limits.hpp>

namespace mcp::ext::skills
{

/// Options of a SkillCatalog.
struct SkillCatalogOptions
{
  /**
   * @brief Receives every SkillWarning. Unset: warnings go to standard error.
   *
   * Called on the registering thread while skills are added, and later from
   * the request threads of every server the catalog is attached to (a disk
   * file that changed is reported by the read that noticed it), possibly
   * concurrently: the callback must be thread-safe.
   */
  std::function<void(const SkillWarning &)> onWarning;

  /// A skill with more files or more bytes than these is still registered and
  /// served, but reported through onWarning: hosts need not accept it.
  std::size_t warnFileCount = kMaxSkillFiles;
  std::uint64_t warnTotalBytes = kMaxSkillBytes;

  /**
   * @brief Hard caps on one SkillCatalog::addDirectory() walk.
   *
   * Unlike `warnFileCount` and `warnTotalBytes` (per-skill advisory
   * warnings), exceeding `maxDirectoryFiles` (regular files visited) or
   * `maxDirectoryBytes` (cumulative bytes across visited regular files)
   * stops the walk immediately and fails addDirectory() with
   * std::invalid_argument without registering any skill. Zero allows zero
   * files/bytes (it does not mean unlimited).
   */
  std::size_t maxDirectoryFiles = kDefaultMaxDirectoryFiles;
  std::uint64_t maxDirectoryBytes = kDefaultMaxDirectoryBytes;

  /**
   * @brief The `limits.maxMessageSizeBytes` of the transports that serve
   * this catalog (and of the hosts reading it).
   *
   * A message above it is refused by the SDK's transports. Registration
   * reports through onWarning every file whose `resources/read` response and
   * every skill whose `skills/get` response would exceed it; a SkillsServer
   * cuts its pages to fit it. The default is the SDK's default limit
   * (1 MiB), lower than the kRequiredMaxMessageSizeBytes a skill of 16 MiB
   * may need: raise both together. Files of dynamic skills are generated per
   * read and not checked.
   */
  std::size_t maxMessageSizeBytes = security::kDefaultMaxMessageSizeBytes;
};

}  // namespace mcp::ext::skills

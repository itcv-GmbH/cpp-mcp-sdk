#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/// One direct child of a directory resource, as listed by
/// `resources/directory/read`. A child directory has the MIME type
/// `inode/directory`.
struct MCP_SDK_EXPORT SkillDirectoryEntry
{
  std::string uri;
  std::string name;
  std::optional<std::string> mimeType;
  std::optional<std::uint64_t> size;

  [[nodiscard]] auto isDirectory() const -> bool;

  /// The wire form (a `Resource` object).
  [[nodiscard]] auto toJson() const -> jsoncons::json;

  /// @throws std::invalid_argument when @p value is not a valid `Resource`.
  [[nodiscard]] static auto fromJson(const jsoncons::json &value) -> SkillDirectoryEntry;
};

}  // namespace mcp::ext::skills

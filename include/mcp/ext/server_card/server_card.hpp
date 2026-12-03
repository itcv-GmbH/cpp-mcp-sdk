#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/server_card/remote.hpp>
#include <mcp/ext/server_card/repository.hpp>
#include <mcp/lifecycle/session/icon.hpp>
#include <mcp/lifecycle/session/implementation.hpp>

namespace mcp::ext::server_card
{

/// Extension identifier of MCP Server Cards (SEP-2127). Server Cards are not
/// negotiated: nothing is advertised in `capabilities.extensions`.
inline constexpr std::string_view kServerCardExtensionId = "io.modelcontextprotocol/server-card";
/// The only valid `$schema` value of a v1 card.
inline constexpr std::string_view kServerCardSchemaUrl = "https://static.modelcontextprotocol.io/schemas/v1/server-card.schema.json";
inline constexpr std::string_view kServerCardMediaType = "application/mcp-server-card+json";
/// Appended to the Streamable HTTP endpoint path: `GET <endpoint>/server-card`.
inline constexpr std::string_view kServerCardPathSuffix = "/server-card";
inline constexpr std::string_view kAiCatalogMediaType = "application/ai-catalog+json";
inline constexpr std::string_view kAiCatalogPath = "/.well-known/ai-catalog.json";
/// AI Catalog version this SDK produces (Agent-Card/ai-catalog v0.9.0).
inline constexpr std::string_view kAiCatalogSpecVersion = "0.9";
/// Maximum JSON document size accepted by ServerCard::parse() (1 MiB).
inline constexpr std::size_t kMaxServerCardDocumentBytes = std::size_t {1024} * 1024;
/// Maximum JSON nesting depth accepted when parsing Server Cards and AI Catalogs.
inline constexpr int kMaxServerCardJsonNestingDepth = 64;

/**
 * @brief A validated MCP Server Card.
 *
 * Instances exist only for documents that satisfy the v1 Server Card schema
 * with `schema.ts` semantics (fractional numbers and `null` are valid JSON
 * values inside `_meta` and `extensionsInfo`). Unknown members are kept in
 * `toJson()`. Build one with ServerCardBuilder or parse one with fromJson().
 */
class MCP_SDK_EXPORT ServerCard
{
public:
  /// Validates @p document and returns the card; throws ServerCardError
  /// (kInvalidDocument) listing every problem.
  [[nodiscard]] static auto fromJson(const jsoncons::json &document) -> ServerCard;

  /// Parses JSON text, then fromJson(); malformed JSON is kInvalidDocument.
  [[nodiscard]] static auto parse(std::string_view text) -> ServerCard;

  /// Every schema violation in @p document, as "<json path>: <problem>";
  /// empty for a valid card.
  [[nodiscard]] static auto validate(const jsoncons::json &document) -> std::vector<std::string>;

  [[nodiscard]] auto name() const noexcept -> const std::string &;
  [[nodiscard]] auto version() const noexcept -> const std::string &;
  [[nodiscard]] auto description() const noexcept -> const std::string &;
  [[nodiscard]] auto title() const noexcept -> const std::optional<std::string> &;
  [[nodiscard]] auto websiteUrl() const noexcept -> const std::optional<std::string> &;
  [[nodiscard]] auto repository() const noexcept -> const std::optional<Repository> &;
  [[nodiscard]] auto icons() const noexcept -> const std::vector<lifecycle::session::Icon> &;
  [[nodiscard]] auto remotes() const noexcept -> const std::vector<Remote> &;
  [[nodiscard]] auto meta() const noexcept -> const std::optional<jsoncons::json> &;

  /// The card document, unknown members included.
  [[nodiscard]] auto toJson() const noexcept -> const jsoncons::json &;

  /// Compact JSON text of toJson().
  [[nodiscard]] auto serialize() const -> std::string;

  /**
   * @brief Fields of this card that contradict the values `server/discover`
   * reports: @p serverInfo (the `io.modelcontextprotocol/serverInfo`
   * identity) and @p supportedVersions.
   *
   * A field contradicts when both sides set it and the values differ; the
   * name only when @p serverInfo's name is itself a reverse-DNS card name; a
   * remote's `supportedProtocolVersions` when it lists a version missing
   * from @p supportedVersions. Empty when nothing contradicts.
   */
  [[nodiscard]] auto contradictions(const lifecycle::session::Implementation &serverInfo, const std::vector<std::string> &supportedVersions) const -> std::vector<std::string>;

private:
  ServerCard() = default;

  jsoncons::json document_;
  std::string name_;
  std::string version_;
  std::string description_;
  std::optional<std::string> title_;
  std::optional<std::string> websiteUrl_;
  std::optional<Repository> repository_;
  std::vector<lifecycle::session::Icon> icons_;
  std::vector<Remote> remotes_;
  std::optional<jsoncons::json> meta_;
};

}  // namespace mcp::ext::server_card

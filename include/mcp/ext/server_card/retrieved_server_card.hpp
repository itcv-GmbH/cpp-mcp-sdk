#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/server_card/remote_input_values.hpp>
#include <mcp/ext/server_card/server_card.hpp>

namespace mcp::ext::server_card
{

/// Whether a remote's `extensionsInfo` may be relied on for a security
/// decision (docs/discovery.md, "Consistency with Runtime Behavior").
enum class ExtensionsInfoTrust : std::uint8_t
{
  /// Retrieved over HTTPS from the remote's origin without a cross-origin
  /// redirect, and not embedded in a catalog entry.
  kTrusted,
  /// The card was embedded inline in an AI Catalog entry.
  kInlineCatalogEntry,
  /// The card, or a redirect hop on the way to it, was fetched over plain HTTP.
  kNotHttps,
  /// A redirect on the way to the card changed origin.
  kCrossOriginRedirect,
  /// The card was served from another origin than the remote's URL (after
  /// variable substitution).
  kDifferentOrigin,
};

/**
 * @brief A validated ServerCard plus where it came from.
 *
 * Produced only by ServerCardClient, so the provenance that decides whether
 * `extensionsInfo` is trusted cannot be forged. The card's runtime fields are
 * advisory: reconcile them with `server/discover` (reconcileWithDiscover).
 */
class MCP_SDK_EXPORT RetrievedServerCard
{
public:
  [[nodiscard]] auto card() const noexcept -> const ServerCard &;

  /// Requested URL followed by every redirect target, in order. Empty for a
  /// card embedded in a catalog entry.
  [[nodiscard]] auto urlChain() const noexcept -> const std::vector<std::string> &;

  /// URL the card was finally served from; empty for an inline entry.
  [[nodiscard]] auto retrievedFrom() const -> std::optional<std::string>;

  [[nodiscard]] auto fromInlineCatalogEntry() const noexcept -> bool;

  /// The AI Catalog that listed this card, when discovered through one.
  [[nodiscard]] auto catalogUrl() const noexcept -> const std::optional<std::string> &;
  [[nodiscard]] auto catalogEntryIdentifier() const noexcept -> const std::optional<std::string> &;

  /// Entity tag the card was served with.
  [[nodiscard]] auto etag() const noexcept -> const std::optional<std::string> &;

  /// Evaluates the four trust conditions for remote @p remoteIndex, whose URL
  /// is resolved with @p values (only `variables` is used). Throws
  /// std::out_of_range for a bad index and ServerCardError
  /// (kUnresolvedInput) when the URL cannot be resolved.
  [[nodiscard]] auto extensionsInfoTrust(std::size_t remoteIndex, const RemoteInputValues &values = {}) const -> ExtensionsInfoTrust;

  /// The remote's `extensionsInfo` (empty map when it has none) when
  /// extensionsInfoTrust() is kTrusted, otherwise std::nullopt. Presence of
  /// an entry never means the server supports that extension.
  [[nodiscard]] auto trustedExtensionsInfo(std::size_t remoteIndex, const RemoteInputValues &values = {}) const -> std::optional<std::map<std::string, jsoncons::json>>;

private:
  friend class ServerCardClient;

  explicit RetrievedServerCard(ServerCard card);

  ServerCard card_;
  std::vector<std::string> urlChain_;
  bool inlineCatalogEntry_ = false;
  std::optional<std::string> catalogUrl_;
  std::optional<std::string> catalogEntryIdentifier_;
  std::optional<std::string> etag_;
};

}  // namespace mcp::ext::server_card

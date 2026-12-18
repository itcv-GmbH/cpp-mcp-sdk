#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/ext/server_card/catalog_discovery_result.hpp>
#include <mcp/ext/server_card/retrieved_server_card.hpp>
#include <mcp/ext/server_card/server_card_client_options.hpp>
#include <mcp/ext/server_card/unresolved_catalog_entry.hpp>

namespace mcp::ext::server_card
{

/**
 * @brief Fetches, validates and caches MCP Server Cards and AI Catalogs.
 *
 * Requests go through the injectable `auth::DiscoveryHttpFetcher` under an
 * `auth::DiscoverySecurityPolicy`. Cards are cached per requested URL, at
 * most `maxCachedCards` of them (least recently used evicted first): a
 * fresh copy (`Cache-Control: max-age`) is returned without a request; a
 * stale copy with an `ETag` is revalidated with `If-None-Match` and reused on
 * `304`; `no-store` is never cached and `no-cache` is always revalidated.
 * Thread-safe. Its calls may be made from any thread, a thread of a runtime or
 * the one that drives a manual runtime included, and while the process exits:
 * the SDK's fetcher exchanges on the calling thread. A system DNS lookup runs
 * on a lookup thread of `runtime::Runtime::shared()` (which it creates when
 * there is none yet), and the policy's request deadline bounds the wait for
 * it; once the shared runtime has ended at process exit, the lookup runs on
 * the calling thread and the system resolver alone bounds it.
 */
class MCP_SDK_EXPORT ServerCardClient
{
public:
  explicit ServerCardClient(ServerCardClientOptions options = {});
  ~ServerCardClient();

  ServerCardClient(const ServerCardClient &) = delete;
  auto operator=(const ServerCardClient &) -> ServerCardClient & = delete;
  ServerCardClient(ServerCardClient &&other) noexcept;
  auto operator=(ServerCardClient &&other) noexcept -> ServerCardClient &;

  /// Fetches and validates the card at @p cardUrl, sending
  /// `Accept: application/mcp-server-card+json`. Throws ServerCardError:
  /// kSecurityPolicy, kHttpFailure or kInvalidDocument.
  [[nodiscard]] auto fetch(const std::string &cardUrl) -> RetrievedServerCard;

  /// Fetches the AI Catalog at @p catalogUrl (`specVersion` major 0, or
  /// "1.0" from older producers) and the Server Card entries it lists: the
  /// first `maxCatalogEntryFetches` `url` entries are fetched, later ones
  /// are returned unresolved. Throws ServerCardError when the catalog itself
  /// cannot be used.
  [[nodiscard]] auto discoverCatalog(const std::string &catalogUrl) -> CatalogDiscoveryResult;

  /// fetch() of an entry discoverCatalog() returned unresolved; the card
  /// records the entry's catalog URL and identifier.
  [[nodiscard]] auto fetchCatalogEntry(const UnresolvedCatalogEntry &entry) -> RetrievedServerCard;

  /// discoverCatalog() of `https://<domain>/.well-known/ai-catalog.json`.
  [[nodiscard]] auto discoverDomain(std::string_view domain) -> CatalogDiscoveryResult;

  /// The reserved card location of a Streamable HTTP endpoint:
  /// `<endpointUrl>/server-card` with trailing slashes, query and fragment
  /// removed. Throws ServerCardError (kInvalidArgument) for a URL that is
  /// not absolute `http(s)`.
  [[nodiscard]] static auto serverCardUrl(std::string_view endpointUrl) -> std::string;

private:
  struct Impl;

  /// Only ServerCardClient sets provenance (RetrievedServerCard befriends it).
  static auto withProvenance(ServerCard card, std::vector<std::string> urlChain, bool inlineCatalogEntry, std::optional<std::string> etag) -> RetrievedServerCard;
  static auto withCatalog(RetrievedServerCard card, std::string catalogUrl, std::string identifier) -> RetrievedServerCard;

  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::ext::server_card

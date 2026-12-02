#pragma once

#include <chrono>
#include <cstddef>
#include <functional>

#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/discovery_security_policy.hpp>

namespace mcp::ext::server_card
{

inline constexpr std::size_t kDefaultMaxServerCardDocumentBytes = std::size_t {1024} * 1024;
inline constexpr std::size_t kDefaultMaxCatalogEntryFetches = 16;
inline constexpr std::size_t kDefaultMaxCachedServerCards = 64;

struct ServerCardClientOptions
{
  /// Performs each GET (one call per hop; redirects are followed by the
  /// client). Each request carries its deadline (`timeout`) and
  /// `maxDocumentBytes` (`maxResponseBytes`); a custom fetcher should honour
  /// both. Unset: the SDK HTTP client with TLS peer verification, which does.
  auth::DiscoveryHttpFetcher httpFetcher;

  /// Resolves host names for the private-address check. Unset: system DNS.
  auth::DiscoveryDnsResolver dnsResolver;

  /// Applied to every hop: HTTPS (plain `http` to a loopback host too when
  /// `allowLoopbackHttp` is set), redirect limit, same-origin redirects and
  /// private addresses. `allowLoopbackHttp` holds only when the URL the
  /// caller passed (the card or AI Catalog URL; for fetchCatalogEntry() the
  /// entry's `catalogUrl`) is itself a loopback host, so a remote catalog
  /// never reaches local ports. `requestTimeout` bounds one fetch, redirects
  /// included: each hop is sent with the time left, and none once it has
  /// passed. With `requireSameOriginRedirects = false` a cross-origin
  /// redirect is followed, but the card's `extensionsInfo` is then never
  /// trusted; neither is it for a card served over plain `http`.
  auth::DiscoverySecurityPolicy securityPolicy;

  /// Largest accepted card or catalog body; the built-in fetcher stops
  /// reading a longer one.
  std::size_t maxDocumentBytes = kDefaultMaxServerCardDocumentBytes;

  /// Most Server Card `url` entries one discoverCatalog() call fetches,
  /// failed fetches included. Later `url` entries are returned in
  /// CatalogDiscoveryResult::unresolved without a request; 0 returns every
  /// `url` entry unresolved, so the caller picks which to fetch.
  std::size_t maxCatalogEntryFetches = kDefaultMaxCatalogEntryFetches;

  /// Most cards the client caches; storing one more evicts the least
  /// recently used. 0 disables the cache. The cache holds at most this many
  /// cards of at most `maxDocumentBytes` each.
  std::size_t maxCachedCards = kDefaultMaxCachedServerCards;

  /// Clock for `Cache-Control` freshness. Unset: std::chrono::steady_clock.
  std::function<std::chrono::steady_clock::time_point()> clock;
};

}  // namespace mcp::ext::server_card

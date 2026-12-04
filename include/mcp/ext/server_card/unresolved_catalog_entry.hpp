#pragma once

#include <string>

namespace mcp::ext::server_card
{

/**
 * @brief A Server Card `url` entry of an AI Catalog that discoverCatalog()
 * did not fetch (ServerCardClientOptions::maxCatalogEntryFetches).
 *
 * The fields come from the catalog and are untrusted. Fetch the entries you
 * want with ServerCardClient::fetchCatalogEntry(), which applies the same
 * security policy as discovery did.
 */
struct UnresolvedCatalogEntry
{
  /// URL the AI Catalog was finally served from. The loopback opt-in
  /// (DiscoverySecurityPolicy::allowLoopbackHttp) applies to the entry only
  /// when this is a loopback host.
  std::string catalogUrl;

  /// The entry's `identifier`.
  std::string identifier;

  /// The entry's `url`, as listed in the catalog.
  std::string url;
};

}  // namespace mcp::ext::server_card

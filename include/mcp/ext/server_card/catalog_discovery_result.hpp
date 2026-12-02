#pragma once

#include <string>
#include <vector>

#include <mcp/ext/server_card/retrieved_server_card.hpp>
#include <mcp/ext/server_card/unresolved_catalog_entry.hpp>

namespace mcp::ext::server_card
{

/// MCP Server Cards found through an AI Catalog.
struct CatalogDiscoveryResult
{
  /// Valid cards, in catalog order: fetched `url` entries, and `data`
  /// entries read inline (RetrievedServerCard::fromInlineCatalogEntry()).
  std::vector<RetrievedServerCard> cards;

  /// Server Card `url` entries beyond
  /// ServerCardClientOptions::maxCatalogEntryFetches, in catalog order, not
  /// requested. Fetch them with ServerCardClient::fetchCatalogEntry().
  std::vector<UnresolvedCatalogEntry> unresolved;

  /// One message per Server Card entry that could not be used (malformed
  /// entry, failed fetch, invalid card). Other entry types are ignored.
  std::vector<std::string> problems;
};

}  // namespace mcp::ext::server_card

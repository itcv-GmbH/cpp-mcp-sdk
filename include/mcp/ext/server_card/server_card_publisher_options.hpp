#pragma once

#include <optional>
#include <string>

namespace mcp::ext::server_card
{

struct ServerCardPublisherOptions
{
  /// Also serve an AI Catalog (`/.well-known/ai-catalog.json`,
  /// `specVersion` "0.9") whose single entry is this card.
  bool publishAiCatalog = false;

  /// Catalog entry identifier, for example
  /// "urn:air:example.com:mcp:weather". Required with publishAiCatalog.
  std::string catalogEntryIdentifier;

  /// Absolute URL of the published card for the catalog entry's `url`. When
  /// unset the entry embeds the card as `data`; clients then never rely on
  /// its `extensionsInfo` for security decisions.
  std::optional<std::string> catalogCardUrl;

  /// `Cache-Control` sent with both documents.
  std::string cacheControl = "public, max-age=3600";

  /// Allow loopback, private, link-local and single-label hosts in the
  /// card's URLs. For local development only: a published card must not
  /// disclose internal topology.
  bool allowPrivateAddresses = false;
};

}  // namespace mcp::ext::server_card

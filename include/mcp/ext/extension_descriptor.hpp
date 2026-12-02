#pragma once

#include <string>
#include <vector>

#include <mcp/ext/mcp_name_mapping.hpp>
#include <mcp/ext/result_type_mapping.hpp>

namespace mcp::ext
{

/**
 * @brief What one side knows about an extension it implements; registered in
 * an ExtensionRegistry (`server::Server::extensionRegistry()`,
 * `client::Client::extensionRegistry()`).
 *
 * Registering a descriptor never enables the extension: a server enables it
 * by advertising it in its capabilities, a client by declaring it
 * (`ClientCapabilities::setExtension`, `Client::declareExtension`).
 */
struct ExtensionDescriptor
{
  /// Extension identifier (`_meta` key rules with a mandatory prefix).
  std::string id;

  /// Settings `revision` strings this side implements (SEP-3392). Settings
  /// without `revision` are the initial revision and always known; a peer
  /// that sends a `revision` not listed here does not get the extension
  /// enabled.
  std::vector<std::string> knownRevisions;

  /// JSON-RPC requests and notifications this extension defines. A server
  /// answers bound requests with -32601 and drops bound notifications unless
  /// it advertises the extension.
  std::vector<std::string> methods;

  /// Streamable HTTP `Mcp-Name` sources for some of `methods`.
  std::vector<McpNameMapping> mcpNameMappings;

  /// Extra `resultType` values the extension defines (client side).
  std::vector<ResultTypeMapping> resultTypes;
};

}  // namespace mcp::ext

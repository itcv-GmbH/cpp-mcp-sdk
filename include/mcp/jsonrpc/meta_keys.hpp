#pragma once

#include <string_view>

#include <mcp/sdk/meta.hpp>

namespace mcp::jsonrpc::meta
{

// Canonical key constants live in mcp::sdk; these are value aliases so the
// reserved key names have a single source of truth.

/// Reserved `_meta` key carrying the protocol revision used for a request
/// (2026-07-28 revision; required on every modern request).
inline constexpr std::string_view kProtocolVersionKey = mcp::sdk::kMetaProtocolVersionKey;
/// Reserved `_meta` key carrying the client capabilities for a request
/// (2026-07-28 revision; required on every modern request).
inline constexpr std::string_view kClientCapabilitiesKey = mcp::sdk::kMetaClientCapabilitiesKey;
/// Reserved `_meta` key identifying the client software (2026-07-28 revision;
/// optional on modern requests).
inline constexpr std::string_view kClientInfoKey = mcp::sdk::kMetaClientInfoKey;
/// Reserved `_meta` key identifying the server software (2026-07-28 revision;
/// echoed in modern result `_meta`).
inline constexpr std::string_view kServerInfoKey = mcp::sdk::kMetaServerInfoKey;
/// Reserved `_meta` key carrying the per-request log level (2026-07-28
/// revision; optional). Replaces the removed `logging/setLevel` RPC.
inline constexpr std::string_view kLogLevelKey = mcp::sdk::kMetaLogLevelKey;

/// Result-level field (not a `_meta` key) classifying every modern result.
inline constexpr std::string_view kResultTypeKey = mcp::sdk::kResultTypeKey;
/// ResultType value for ordinary modern results.
inline constexpr std::string_view kResultTypeComplete = mcp::sdk::kResultTypeComplete;
/// ResultType value for MRTR interim results.
inline constexpr std::string_view kResultTypeInputRequired = mcp::sdk::kResultTypeInputRequired;

}  // namespace mcp::jsonrpc::meta

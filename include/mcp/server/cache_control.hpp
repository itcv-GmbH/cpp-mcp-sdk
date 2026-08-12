#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace mcp::server
{

/**
 * @brief Scope of a cacheable MCP result, analogous to HTTP Cache-Control
 * public/private (spec revision 2026-07-28, server/utilities/caching).
 *
 * - kPublic: the result does not contain user-specific data; any client,
 *   shared gateway, or caching proxy may store and serve it to any user.
 * - kPrivate: the result contains private data; caches must not share it
 *   across authorization contexts.
 */
enum class CacheScope : std::uint8_t
{
  kPublic,
  kPrivate,
};

/**
 * @brief Caching hints for cacheable MCP results (ttlMs / cacheScope).
 *
 * Mirrors the wire fields of the 2026-07-28 caching spec:
 * - ttlMs: how long (in milliseconds) the client MAY consider the result
 *   fresh. Zero means immediately stale; servers must emit values >= 0.
 * - cacheScope: "public" or "private".
 *
 * The default (ttl 0, private) describes a result that is not worth caching
 * and must never be shared across authorization contexts, which is the
 * conservative interpretation of an absent/legacy hint.
 */
struct CacheControl
{
  std::chrono::milliseconds ttl {0};
  CacheScope scope {CacheScope::kPrivate};
};

/**
 * @brief Serializes a CacheScope to its wire representation.
 */
inline auto cacheScopeToString(CacheScope scope) -> std::string_view
{
  switch (scope)
  {
    case CacheScope::kPublic:
      return "public";
    case CacheScope::kPrivate:
      return "private";
  }
  return "private";
}

/**
 * @brief Parses a CacheScope from its wire representation.
 *
 * @return std::nullopt when the value is not a recognized scope.
 */
inline auto parseCacheScope(std::string_view value) -> std::optional<CacheScope>
{
  if (value == "public")
  {
    return CacheScope::kPublic;
  }
  if (value == "private")
  {
    return CacheScope::kPrivate;
  }
  return std::nullopt;
}

}  // namespace mcp::server

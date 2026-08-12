#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <mcp/client/detail/cached_page.hpp>
#include <mcp/server/cache_control.hpp>

namespace mcp::client::detail
{

// Golden-ratio constant and rotate width used by the page-key hash combine
// (Boost-style hash_combine).
inline constexpr std::size_t kPageKeyHashGoldenRatio = 0x9e3779b9U;
inline constexpr std::size_t kPageKeyHashRotateWidth = 6U;

/**
 * @brief Client-side cache for cacheable MCP results (tools/list,
 * prompts/list, resources/list, resources/templates/list, resources/read).
 *
 * Scoped by (method, request parameters that affect the result, authorization
 * context):
 * - private responses live in the authorization-context bucket of the request
 *   and are never served to a different context;
 * - public responses live in a dedicated shared store that any authorization
 *   context may read (the spec permits sharing public results across callers);
 * - each page carries its own TTL and is fresh independently;
 * - results produced by requests carrying MRTR state (inputResponses /
 *   requestState) or with resultType "input_required" are never stored.
 *
 * Entries with ttlMs <= 0 are not stored at all (immediately stale).
 *
 * @par Thread Safety
 * All methods are thread-safe.
 */
class ClientResultCache
{
public:
  /**
   * @brief Stores a page when its TTL is positive.
   *
   * Servers MUST apply the same cacheScope to all pages of a list request.
   * When a stored page's scope conflicts with an existing same-method page
   * under a DIFFERENT request-parameter key, the whole method is discarded
   * first so a violation never silently mixes scopes. Re-storing the SAME
   * key with a different scope is kept alongside the existing entry (lookup
   * prefers the authorization-scoped entry).
   */
  auto store(std::string_view method, std::string_view paramsKey, std::string_view authContext, server::CacheControl cacheControl, jsonrpc::JsonValue resultJson) -> void
  {
    if (cacheControl.ttl.count() <= 0)
    {
      return;
    }

    const PageKey key {std::string(method), std::string(paramsKey)};

    const std::scoped_lock lock(mutex_);

    if (hasCrossKeyScopeConflictLocked(key, method, cacheControl.scope))
    {
      // The list violated the same-scope-per-list rule: discard every cached
      // page of the method across both stores, then store the new page.
      eraseMethodLocked(publicEntries_, method);
      for (auto &bucket : privateEntries_)
      {
        eraseMethodLocked(bucket.second, method);
      }
    }
    else
    {
      purgeExpiredLocked(publicEntries_);
      if (cacheControl.scope == server::CacheScope::kPublic)
      {
        dropScopeMismatchLocked(publicEntries_, method, cacheControl.scope);
      }
      else
      {
        EntryMap &bucket = privateEntries_[std::string(authContext)];
        purgeExpiredLocked(bucket);
        dropScopeMismatchLocked(bucket, method, cacheControl.scope);
      }
    }

    if (cacheControl.scope == server::CacheScope::kPublic)
    {
      storeLocked(publicEntries_, key, std::move(resultJson), cacheControl);
      return;
    }

    storeLocked(privateEntries_[std::string(authContext)], key, std::move(resultJson), cacheControl);
  }

  /**
   * @brief Returns the stored page when one exists and is still fresh.
   *
   * Checks the request's own authorization bucket first, then the shared
   * public store (public results may be served across authorization
   * contexts).
   */
  auto lookup(std::string_view method, std::string_view paramsKey, std::string_view authContext) const -> std::optional<CachedPage>
  {
    const PageKey key {std::string(method), std::string(paramsKey)};
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

    const std::scoped_lock lock(mutex_);

    const auto bucketIter = privateEntries_.find(std::string(authContext));
    if (bucketIter != privateEntries_.end())
    {
      if (const auto page = findFreshPage(bucketIter->second, key, now); page.has_value())
      {
        return page;
      }
    }

    if (const auto page = findFreshPublicPage(publicEntries_, key, now); page.has_value())
    {
      return page;
    }

    return std::nullopt;
  }

  /**
   * @brief Invalidates every cached page for a method across all buckets.
   *
   * Used when a list-changed notification arrives or a previously valid
   * cursor fails: the underlying list changed, so all pages (including
   * pages already fetched for other cursors) are stale.
   */
  auto invalidateMethod(std::string_view method) -> void
  {
    const std::scoped_lock lock(mutex_);
    eraseMethodLocked(publicEntries_, method);
    for (auto &bucket : privateEntries_)
    {
      eraseMethodLocked(bucket.second, method);
    }
  }

  auto clear() -> void
  {
    const std::scoped_lock lock(mutex_);
    publicEntries_.clear();
    privateEntries_.clear();
  }

  /**
   * @brief Discards every private entry (all authorization buckets), keeping
   * public entries intact.
   *
   * Used when the transport credentials change: private entries scoped to the
   * previous authorization context must not be served to the new one.
   */
  auto clearPrivateEntries() -> void
  {
    const std::scoped_lock lock(mutex_);
    privateEntries_.clear();
  }

private:
  struct PageKey
  {
    std::string method;
    std::string paramsKey;

    auto operator==(const PageKey &other) const -> bool { return method == other.method && paramsKey == other.paramsKey; }
  };

  struct PageKeyHash
  {
    auto operator()(const PageKey &key) const -> std::size_t
    {
      std::size_t seed = std::hash<std::string> {}(key.method);
      seed ^= std::hash<std::string> {}(key.paramsKey) + kPageKeyHashGoldenRatio + (seed << kPageKeyHashRotateWidth) + (seed >> 2U);
      return seed;
    }
  };

  using EntryMap = std::unordered_map<PageKey, CachedPage, PageKeyHash>;

  /// True when any stored same-method page has a conflicting scope under a
  /// DIFFERENT params key (a list may not mix cache scopes).
  auto hasCrossKeyScopeConflictLocked(const PageKey &incomingKey, std::string_view method, server::CacheScope scope) const -> bool
  {
    if (hasCrossKeyScopeConflictInLocked(publicEntries_, incomingKey, method, scope))
    {
      return true;
    }

    return std::any_of(privateEntries_.begin(),
                       privateEntries_.end(),
                       [&incomingKey, method, scope](const auto &bucket) -> bool { return hasCrossKeyScopeConflictInLocked(bucket.second, incomingKey, method, scope); });
  }

  static auto hasCrossKeyScopeConflictInLocked(const EntryMap &entries, const PageKey &incomingKey, std::string_view method, server::CacheScope scope) -> bool
  {
    return std::any_of(entries.begin(),
                       entries.end(),
                       [&incomingKey, method, scope](const auto &entry) -> bool
                       { return entry.first.method == method && entry.second.cacheControl.scope != scope && entry.first.paramsKey != incomingKey.paramsKey; });
  }

  static auto storeLocked(EntryMap &entries, const PageKey &key, jsonrpc::JsonValue resultJson, server::CacheControl cacheControl) -> void
  {
    CachedPage page;
    page.resultJson = std::move(resultJson);
    page.receivedAt = std::chrono::steady_clock::now();
    page.cacheControl = cacheControl;
    entries[key] = std::move(page);
  }

  static auto findFreshPage(const EntryMap &entries, const PageKey &key, std::chrono::steady_clock::time_point now) -> std::optional<CachedPage>
  {
    const auto iter = entries.find(key);
    if (iter == entries.end())
    {
      return std::nullopt;
    }

    const auto &page = iter->second;
    if (page.cacheControl.ttl.count() <= 0 || now >= page.receivedAt + page.cacheControl.ttl)
    {
      return std::nullopt;
    }

    return page;
  }

  static auto findFreshPublicPage(const EntryMap &entries, const PageKey &key, std::chrono::steady_clock::time_point now) -> std::optional<CachedPage>
  {
    const auto iter = entries.find(key);
    if (iter == entries.end())
    {
      return std::nullopt;
    }

    const auto &page = iter->second;
    if (page.cacheControl.scope != server::CacheScope::kPublic)
    {
      return std::nullopt;
    }
    if (page.cacheControl.ttl.count() <= 0 || now >= page.receivedAt + page.cacheControl.ttl)
    {
      return std::nullopt;
    }

    return page;
  }

  static auto purgeExpiredLocked(EntryMap &entries) -> void
  {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    for (auto iter = entries.begin(); iter != entries.end();)
    {
      const auto &page = iter->second;
      if (page.cacheControl.ttl.count() <= 0 || now >= page.receivedAt + page.cacheControl.ttl)
      {
        iter = entries.erase(iter);
      }
      else
      {
        ++iter;
      }
    }
  }

  static auto dropScopeMismatchLocked(EntryMap &entries, std::string_view method, server::CacheScope scope) -> void
  {
    for (auto iter = entries.begin(); iter != entries.end();)
    {
      if (iter->first.method == method && iter->second.cacheControl.scope != scope)
      {
        iter = entries.erase(iter);
      }
      else
      {
        ++iter;
      }
    }
  }

  static auto eraseMethodLocked(EntryMap &entries, std::string_view method) -> void
  {
    for (auto iter = entries.begin(); iter != entries.end();)
    {
      if (iter->first.method == method)
      {
        iter = entries.erase(iter);
      }
      else
      {
        ++iter;
      }
    }
  }

  mutable std::mutex mutex_;
  EntryMap publicEntries_;
  std::unordered_map<std::string, EntryMap> privateEntries_;
};

}  // namespace mcp::client::detail

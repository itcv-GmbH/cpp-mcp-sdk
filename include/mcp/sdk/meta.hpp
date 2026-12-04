#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <jsoncons/json.hpp>

namespace mcp::sdk
{

/**
 * @brief Central constants and codec helpers for MCP `_meta` metadata.
 *
 * The 2026-07-28 revision carries protocol metadata in every request's
 * `_meta` field and in result `_meta` on the way back. This header owns the
 * reserved key names, the name-validation rules from the specification's
 * `_meta` section, and small safe accessors that never throw on malformed
 * input.
 *
 * @section Key naming rules (spec "basic/index.md" §`_meta`)
 * - A key has an optional prefix (dot-separated labels ending in `/`) and a
 *   name.
 * - Prefix labels start with a letter, end with a letter or digit, and use
 *   letters, digits, or hyphens inside.
 * - A non-empty name starts and ends with an alphanumeric character and may
 *   contain hyphens, underscores, dots, and alphanumerics in between; the
 *   name may be empty.
 * - Extension identifiers are `_meta` keys with a mandatory prefix.
 */

// Reserved io.modelcontextprotocol/* request fields.
inline constexpr std::string_view kMetaProtocolVersionKey = "io.modelcontextprotocol/protocolVersion";
inline constexpr std::string_view kMetaClientCapabilitiesKey = "io.modelcontextprotocol/clientCapabilities";
inline constexpr std::string_view kMetaClientInfoKey = "io.modelcontextprotocol/clientInfo";
inline constexpr std::string_view kMetaLogLevelKey = "io.modelcontextprotocol/logLevel";
inline constexpr std::string_view kMetaSubscriptionIdKey = "io.modelcontextprotocol/subscriptionId";

// Reserved io.modelcontextprotocol/* result field.
inline constexpr std::string_view kMetaServerInfoKey = "io.modelcontextprotocol/serverInfo";

// Result-type fields (MRTR). Every modern success result carries
// resultType: "complete" | "input_required"; the tasks extension adds "task".
inline constexpr std::string_view kResultTypeKey = "resultType";
inline constexpr std::string_view kResultTypeComplete = "complete";
inline constexpr std::string_view kResultTypeInputRequired = "input_required";
inline constexpr std::string_view kResultTypeTask = "task";

// Official extension identifiers the SDK negotiates.
inline constexpr std::string_view kExtensionTasksId = "io.modelcontextprotocol/tasks";
inline constexpr std::string_view kExtensionUiId = "io.modelcontextprotocol/ui";
inline constexpr std::string_view kExtensionOAuthClientCredentialsId = "io.modelcontextprotocol/oauth-client-credentials";
inline constexpr std::string_view kExtensionEnterpriseManagedAuthorizationId = "io.modelcontextprotocol/enterprise-managed-authorization";

/**
 * @brief Settings map for the `extensions` capability field.
 *
 * Maps extension identifiers to per-extension settings objects. An empty
 * object means the extension is supported with no settings. Keys must be
 * valid prefixed `_meta` key names (see isValidExtensionIdentifier).
 */
using ExtensionsMap = std::map<std::string, jsoncons::json, std::less<>>;

namespace detail
{
inline auto isMetaAlpha(const char c) noexcept -> bool
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline auto isMetaDigit(const char c) noexcept -> bool
{
  return c >= '0' && c <= '9';
}

inline auto isMetaAlnum(const char c) noexcept -> bool
{
  return isMetaAlpha(c) || isMetaDigit(c);
}
}  // namespace detail

/**
 * @brief Validates one dot-separated prefix label.
 *
 * A label must start with a letter, end with a letter or digit, and contain
 * only letters, digits, or hyphens in between.
 */
inline auto isValidMetaLabel(std::string_view label) noexcept -> bool
{
  if (label.empty() || !detail::isMetaAlpha(label.front()) || !detail::isMetaAlnum(label.back()))
  {
    return false;
  }

  return std::all_of(label.begin(), label.end(), [](const char character) -> bool { return detail::isMetaAlnum(character) || character == '-'; });
}

/**
 * @brief Validates a meta key prefix: dot-separated labels ending in `/`.
 */
inline auto isValidMetaPrefix(std::string_view prefix) noexcept -> bool
{
  if (prefix.empty() || prefix.back() != '/')
  {
    return false;
  }

  prefix.remove_suffix(1);
  if (prefix.empty())
  {
    return false;
  }

  std::size_t segmentStart = 0;
  while (segmentStart < prefix.size())
  {
    const std::size_t nextDot = prefix.find('.', segmentStart);
    const std::size_t segmentEnd = nextDot == std::string_view::npos ? prefix.size() : nextDot;
    if (!isValidMetaLabel(prefix.substr(segmentStart, segmentEnd - segmentStart)))
    {
      return false;
    }

    if (nextDot == std::string_view::npos)
    {
      break;
    }

    segmentStart = nextDot + 1;
  }

  return true;
}

/**
 * @brief Validates a meta key name (the segment after the prefix).
 *
 * The name may be empty; otherwise it starts and ends with an alphanumeric
 * character and contains only alphanumerics, hyphens, underscores, and dots.
 */
inline auto isValidMetaName(std::string_view name) noexcept -> bool
{
  if (name.empty())
  {
    return true;
  }

  if (!detail::isMetaAlnum(name.front()) || !detail::isMetaAlnum(name.back()))
  {
    return false;
  }

  return std::all_of(
    name.begin(), name.end(), [](const char character) -> bool { return detail::isMetaAlnum(character) || character == '-' || character == '_' || character == '.'; });
}

/**
 * @brief Validates a `_meta` key against the specification's naming rules.
 *
 * A key is either a bare name or a prefixed key (`prefix/name`), both
 * validated per the rules above.
 */
inline auto isValidMetaKey(std::string_view key) noexcept -> bool
{
  if (key.empty())
  {
    return false;
  }

  const std::size_t slash = key.find('/');
  if (slash == std::string_view::npos)
  {
    return isValidMetaName(key);
  }

  return isValidMetaPrefix(key.substr(0, slash + 1)) && isValidMetaName(key.substr(slash + 1));
}

/**
 * @brief Validates an extension identifier for the `extensions` capability.
 *
 * Extension identifiers follow the `_meta` key naming rules with a mandatory
 * prefix.
 */
inline auto isValidExtensionIdentifier(std::string_view identifier) noexcept -> bool
{
  return identifier.find('/') != std::string_view::npos && isValidMetaKey(identifier);
}

/**
 * @brief Returns the string value at @p key in @p meta, or nullopt when
 * absent, not a string, or empty.
 */
inline auto getMetaString(const jsoncons::json &meta, std::string_view key) -> std::optional<std::string>
{
  if (!meta.is_object() || !meta.contains(key))
  {
    return std::nullopt;
  }

  const auto &value = meta[key];
  if (!value.is_string() || value.as_string_view().empty())
  {
    return std::nullopt;
  }

  return value.as<std::string>();
}

/**
 * @brief Returns the object value at @p key in @p meta, or nullopt when
 * absent or not an object.
 */
inline auto getMetaObject(const jsoncons::json &meta, std::string_view key) -> std::optional<jsoncons::json>
{
  if (!meta.is_object() || !meta.contains(key))
  {
    return std::nullopt;
  }

  const auto &value = meta[key];
  if (!value.is_object())
  {
    return std::nullopt;
  }

  return value;
}

/**
 * @brief Sets @p key in @p meta to @p value; a no-op when @p meta is not an
 * object.
 */
inline auto setMetaValue(jsoncons::json &meta, std::string_view key, jsoncons::json value) -> void
{
  if (!meta.is_object())
  {
    return;
  }

  meta[key] = std::move(value);
}

inline auto getMetaProtocolVersion(const jsoncons::json &meta) -> std::optional<std::string>
{
  return getMetaString(meta, kMetaProtocolVersionKey);
}

inline auto getMetaClientCapabilities(const jsoncons::json &meta) -> std::optional<jsoncons::json>
{
  return getMetaObject(meta, kMetaClientCapabilitiesKey);
}

inline auto getMetaClientInfo(const jsoncons::json &meta) -> std::optional<jsoncons::json>
{
  return getMetaObject(meta, kMetaClientInfoKey);
}

inline auto getMetaServerInfo(const jsoncons::json &meta) -> std::optional<jsoncons::json>
{
  return getMetaObject(meta, kMetaServerInfoKey);
}

inline auto getMetaLogLevel(const jsoncons::json &meta) -> std::optional<std::string>
{
  return getMetaString(meta, kMetaLogLevelKey);
}

inline auto getMetaSubscriptionId(const jsoncons::json &meta) -> std::optional<std::string>
{
  return getMetaString(meta, kMetaSubscriptionIdKey);
}

/**
 * @brief Whether @p meta carries the mandatory per-request protocol fields:
 * `io.modelcontextprotocol/protocolVersion` and
 * `io.modelcontextprotocol/clientCapabilities`, both present and well-typed.
 */
inline auto hasRequiredRequestMeta(const jsoncons::json &meta) -> bool
{
  return getMetaProtocolVersion(meta).has_value() && getMetaClientCapabilities(meta).has_value();
}

}  // namespace mcp::sdk

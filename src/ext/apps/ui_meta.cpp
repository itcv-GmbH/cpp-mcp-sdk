#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>

#include "mcp/ext/apps/constants.hpp"
#include "mcp/ext/apps/ui_resource_csp.hpp"
#include "mcp/ext/apps/ui_resource_meta.hpp"
#include "mcp/ext/apps/ui_resource_permissions.hpp"
#include "mcp/ext/apps/ui_tool_meta.hpp"

namespace mcp::ext::apps
{

static constexpr std::string_view kCspKey = "csp";
static constexpr std::string_view kPermissionsKey = "permissions";
static constexpr std::string_view kDomainKey = "domain";
static constexpr std::string_view kPrefersBorderKey = "prefersBorder";
static constexpr std::string_view kConnectDomainsKey = "connectDomains";
static constexpr std::string_view kResourceDomainsKey = "resourceDomains";
static constexpr std::string_view kFrameDomainsKey = "frameDomains";
static constexpr std::string_view kBaseUriDomainsKey = "baseUriDomains";
static constexpr std::string_view kCameraKey = "camera";
static constexpr std::string_view kMicrophoneKey = "microphone";
static constexpr std::string_view kGeolocationKey = "geolocation";
static constexpr std::string_view kClipboardWriteKey = "clipboardWrite";
static constexpr std::string_view kResourceUriKey = "resourceUri";
static constexpr std::string_view kVisibilityKey = "visibility";

static constexpr unsigned char kAsciiSpace = 0x20U;
static constexpr unsigned char kAsciiDel = 0x7FU;
static constexpr int kHexLetterOffset = 10;
static constexpr unsigned kHexShift = 4U;
static constexpr std::size_t kPercentEscapeTail = 2;

static auto hexDigitValue(char character) noexcept -> int
{
  if (character >= '0' && character <= '9')
  {
    return character - '0';
  }
  if (character >= 'a' && character <= 'f')
  {
    return kHexLetterOffset + (character - 'a');
  }
  if (character >= 'A' && character <= 'F')
  {
    return kHexLetterOffset + (character - 'A');
  }
  return -1;
}

static auto isRfc3986UriCharacter(unsigned char byte) noexcept -> bool
{
  if (byte <= kAsciiSpace || byte >= kAsciiDel)
  {
    return false;
  }
  switch (static_cast<char>(byte))
  {
    case '"':
    case '<':
    case '>':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '|':
    case '}':
      return false;
    default:
      return true;
  }
}

static auto decodeUriByte(std::string_view text, std::size_t &index) noexcept -> unsigned char
{
  if (text[index] == '%')
  {
    const int high = hexDigitValue(text[index + 1]);
    const int low = hexDigitValue(text[index + 2]);
    index += kPercentEscapeTail + 1;
    return static_cast<unsigned char>((static_cast<unsigned>(high) << kHexShift) | static_cast<unsigned>(low));
  }
  return static_cast<unsigned char>(text[index++]);
}

static auto hasValidUriCharacters(std::string_view rest) noexcept -> bool
{
  bool seenFragment = false;
  for (std::size_t index = 0; index < rest.size(); ++index)
  {
    const auto byte = static_cast<unsigned char>(rest[index]);
    if (!isRfc3986UriCharacter(byte))
    {
      return false;
    }
    if (rest[index] == '#')
    {
      if (seenFragment)
      {
        return false;
      }
      seenFragment = true;
    }
    else if (rest[index] == '%')
    {
      if (index + kPercentEscapeTail >= rest.size() || hexDigitValue(rest[index + 1]) < 0 || hexDigitValue(rest[index + 2]) < 0)
      {
        return false;
      }
      index += kPercentEscapeTail;
    }
  }
  return true;
}

static auto isSafeAuthority(std::string_view authority) noexcept -> bool
{
  if (authority.empty())
  {
    return false;
  }

  std::size_t decodedLength = 0;
  std::size_t dotCount = 0;
  for (std::size_t index = 0; index < authority.size();)
  {
    const unsigned char decoded = decodeUriByte(authority, index);
    if (decoded < kAsciiSpace || decoded == kAsciiDel || decoded == '/' || decoded == '\\')
    {
      return false;
    }
    ++decodedLength;
    if (decoded == '.')
    {
      ++dotCount;
    }
  }
  return decodedLength != dotCount || (decodedLength != 1 && decodedLength != 2);
}

static auto isSafePathSegment(std::string_view segment) noexcept -> bool
{
  std::size_t subLength = 0;
  std::size_t dotCount = 0;
  for (std::size_t index = 0; index < segment.size();)
  {
    const unsigned char decoded = decodeUriByte(segment, index);
    if (decoded < kAsciiSpace || decoded == kAsciiDel)
    {
      return false;
    }
    if (decoded == '/' || decoded == '\\')
    {
      if (subLength == 2 && dotCount == 2)
      {
        return false;
      }
      subLength = 0;
      dotCount = 0;
      continue;
    }
    ++subLength;
    if (decoded == '.')
    {
      ++dotCount;
    }
  }
  return subLength != 2 || dotCount != 2;
}

static auto hasSafePath(std::string_view path) noexcept -> bool
{
  std::size_t start = 1;
  while (start <= path.size())
  {
    const std::size_t slash = path.find('/', start);
    const std::string_view segment = slash == std::string_view::npos ? path.substr(start) : path.substr(start, slash - start);
    if (!isSafePathSegment(segment))
    {
      return false;
    }
    if (slash == std::string_view::npos)
    {
      break;
    }
    start = slash + 1;
  }
  return true;
}

auto isUiResourceUri(std::string_view uri) noexcept -> bool
{
  if (uri.size() <= kUriPrefix.size() || uri.compare(0, kUriPrefix.size(), kUriPrefix) != 0)
  {
    return false;
  }

  const std::string_view rest = uri.substr(kUriPrefix.size());
  if (!hasValidUriCharacters(rest))
  {
    return false;
  }

  const std::size_t authorityEnd = rest.find_first_of("/?#");
  const std::string_view authority = authorityEnd == std::string_view::npos ? rest : rest.substr(0, authorityEnd);
  if (!isSafeAuthority(authority))
  {
    return false;
  }

  if (authorityEnd != std::string_view::npos && rest[authorityEnd] == '/')
  {
    const std::size_t pathEnd = rest.find_first_of("?#", authorityEnd);
    const std::string_view path = pathEnd == std::string_view::npos ? rest.substr(authorityEnd) : rest.substr(authorityEnd, pathEnd - authorityEnd);
    if (!hasSafePath(path))
    {
      return false;
    }
  }

  return true;
}

auto isValidCspDomain(std::string_view value) noexcept -> bool
{
  if (value.empty())
  {
    return false;
  }
  return std::all_of(value.begin(),
                     value.end(),
                     [](char character) noexcept -> bool
                     {
                       const auto byte = static_cast<unsigned char>(character);
                       return byte > kAsciiSpace && byte < kAsciiDel && character != ';' && character != ',' && character != '\'' && character != '"';
                     });
}

static auto stringArray(const std::vector<std::string> &values) -> jsoncons::json
{
  jsoncons::json array = jsoncons::json::array();
  array.reserve(values.size());
  for (const std::string &value : values)
  {
    array.push_back(value);
  }
  return array;
}

static auto validatedCspDomainArray(std::string_view key, const std::vector<std::string> &values) -> jsoncons::json
{
  jsoncons::json array = jsoncons::json::array();
  array.reserve(values.size());
  for (const std::string &value : values)
  {
    if (!isValidCspDomain(value))
    {
      throw std::invalid_argument("UI resource CSP " + std::string(key) + " contains an invalid origin token: " + value);
    }
    array.push_back(value);
  }
  return array;
}

/// An array of valid CSP origin tokens, or std::nullopt for anything else.
/// One bad item discards the list: a partly malformed origin list is not
/// trusted, and an absent list means the host's restrictive default.
static auto parseCspDomainList(const jsoncons::json &object, std::string_view key) -> std::optional<std::vector<std::string>>
{
  if (!object.contains(key) || !object.at(key).is_array())
  {
    return std::nullopt;
  }

  std::vector<std::string> values;
  for (const jsoncons::json &item : object.at(key).array_range())
  {
    if (!item.is_string() || !isValidCspDomain(item.as_string_view()))
    {
      return std::nullopt;
    }
    values.push_back(item.as<std::string>());
  }
  return values;
}

static auto isRequested(const jsoncons::json &permissions, std::string_view key) -> bool
{
  return permissions.contains(key) && permissions.at(key).is_object();
}

static auto findUiObject(const std::optional<jsoncons::json> &meta) -> const jsoncons::json *
{
  if (!meta.has_value() || !meta->is_object() || !meta->contains(kMetaKey) || !meta->at(kMetaKey).is_object())
  {
    return nullptr;
  }
  return &meta->at(kMetaKey);
}

static auto allows(const std::optional<std::vector<std::string>> &visibility, std::string_view value) -> bool
{
  return !visibility.has_value() || std::find(visibility->begin(), visibility->end(), value) != visibility->end();
}

/// Known visibility values of @p visibility, once each, in order; nothing
/// for a non-array.
static auto parseVisibility(const jsoncons::json &visibility) -> std::vector<std::string>
{
  std::vector<std::string> values;
  if (!visibility.is_array())
  {
    return values;
  }

  for (const jsoncons::json &item : visibility.array_range())
  {
    if (!item.is_string() || !isToolVisibility(item.as_string_view()))
    {
      continue;
    }
    std::string value = item.as<std::string>();
    if (std::find(values.begin(), values.end(), value) == values.end())
    {
      values.push_back(std::move(value));
    }
  }
  return values;
}

auto UiResourceMeta::empty() const noexcept -> bool
{
  return !csp.has_value() && !permissions.has_value() && !domain.has_value() && !prefersBorder.has_value();
}

auto UiResourceMeta::toJson() const -> jsoncons::json
{
  jsoncons::json uiJson = jsoncons::json::object();
  if (csp.has_value())
  {
    jsoncons::json cspJson = jsoncons::json::object();
    const auto emitList = [&cspJson](std::string_view key, const std::optional<std::vector<std::string>> &values) -> void
    {
      if (values.has_value())
      {
        cspJson[key] = validatedCspDomainArray(key, *values);
      }
    };
    emitList(kConnectDomainsKey, csp->connectDomains);
    emitList(kResourceDomainsKey, csp->resourceDomains);
    emitList(kFrameDomainsKey, csp->frameDomains);
    emitList(kBaseUriDomainsKey, csp->baseUriDomains);
    uiJson[kCspKey] = std::move(cspJson);
  }

  if (permissions.has_value())
  {
    jsoncons::json permissionsJson = jsoncons::json::object();
    const auto emitPermission = [&permissionsJson](std::string_view key, bool wanted) -> void
    {
      if (wanted)
      {
        permissionsJson[key] = jsoncons::json::object();
      }
    };
    emitPermission(kCameraKey, permissions->camera);
    emitPermission(kMicrophoneKey, permissions->microphone);
    emitPermission(kGeolocationKey, permissions->geolocation);
    emitPermission(kClipboardWriteKey, permissions->clipboardWrite);
    uiJson[kPermissionsKey] = std::move(permissionsJson);
  }

  if (domain.has_value())
  {
    uiJson[kDomainKey] = *domain;
  }

  if (prefersBorder.has_value())
  {
    uiJson[kPrefersBorderKey] = *prefersBorder;
  }

  return uiJson;
}

auto UiResourceMeta::fromJson(const jsoncons::json &uiJson) -> UiResourceMeta
{
  UiResourceMeta parsed;
  if (!uiJson.is_object())
  {
    return parsed;
  }

  if (uiJson.contains(kCspKey) && uiJson.at(kCspKey).is_object())
  {
    const jsoncons::json &cspJson = uiJson.at(kCspKey);
    UiResourceCsp cspValue;
    cspValue.connectDomains = parseCspDomainList(cspJson, kConnectDomainsKey);
    cspValue.resourceDomains = parseCspDomainList(cspJson, kResourceDomainsKey);
    cspValue.frameDomains = parseCspDomainList(cspJson, kFrameDomainsKey);
    cspValue.baseUriDomains = parseCspDomainList(cspJson, kBaseUriDomainsKey);
    parsed.csp = std::move(cspValue);
  }

  if (uiJson.contains(kPermissionsKey) && uiJson.at(kPermissionsKey).is_object())
  {
    const jsoncons::json &permissionsJson = uiJson.at(kPermissionsKey);
    UiResourcePermissions permissionsValue;
    permissionsValue.camera = isRequested(permissionsJson, kCameraKey);
    permissionsValue.microphone = isRequested(permissionsJson, kMicrophoneKey);
    permissionsValue.geolocation = isRequested(permissionsJson, kGeolocationKey);
    permissionsValue.clipboardWrite = isRequested(permissionsJson, kClipboardWriteKey);
    parsed.permissions = permissionsValue;
  }

  if (uiJson.contains(kDomainKey) && uiJson.at(kDomainKey).is_string())
  {
    parsed.domain = uiJson.at(kDomainKey).as<std::string>();
  }

  if (uiJson.contains(kPrefersBorderKey) && uiJson.at(kPrefersBorderKey).is_bool())
  {
    parsed.prefersBorder = uiJson.at(kPrefersBorderKey).as<bool>();
  }

  return parsed;
}

auto UiResourceMeta::fromMeta(const std::optional<jsoncons::json> &meta) -> std::optional<UiResourceMeta>
{
  const jsoncons::json *uiJson = findUiObject(meta);
  if (uiJson == nullptr)
  {
    return std::nullopt;
  }
  return fromJson(*uiJson);
}

auto UiResourceMeta::select(const std::optional<jsoncons::json> &contentMeta, const std::optional<jsoncons::json> &listEntryMeta) -> std::optional<UiResourceMeta>
{
  std::optional<UiResourceMeta> fromContent = fromMeta(contentMeta);
  if (fromContent.has_value())
  {
    return fromContent;
  }
  return fromMeta(listEntryMeta);
}

auto UiToolMeta::visibleToModel() const -> bool
{
  return allows(visibility, kVisibilityModel);
}

auto UiToolMeta::callableByApp() const -> bool
{
  return allows(visibility, kVisibilityApp);
}

auto UiToolMeta::toJson() const -> jsoncons::json
{
  jsoncons::json uiJson = jsoncons::json::object();
  if (resourceUri.has_value())
  {
    uiJson[kResourceUriKey] = *resourceUri;
  }
  if (visibility.has_value())
  {
    uiJson[kVisibilityKey] = stringArray(*visibility);
  }
  return uiJson;
}

auto UiToolMeta::fromJson(const jsoncons::json &uiJson) -> UiToolMeta
{
  UiToolMeta parsed;
  if (!uiJson.is_object())
  {
    return parsed;
  }

  if (uiJson.contains(kResourceUriKey) && uiJson.at(kResourceUriKey).is_string())
  {
    parsed.resourceUri = uiJson.at(kResourceUriKey).as<std::string>();
  }

  if (uiJson.contains(kVisibilityKey))
  {
    // An unknown or malformed value never grants visibility.
    parsed.visibility = parseVisibility(uiJson.at(kVisibilityKey));
  }

  return parsed;
}

auto UiToolMeta::fromMeta(const std::optional<jsoncons::json> &meta) -> std::optional<UiToolMeta>
{
  const jsoncons::json *uiJson = findUiObject(meta);
  if (uiJson == nullptr)
  {
    return std::nullopt;
  }
  return fromJson(*uiJson);
}

}  // namespace mcp::ext::apps

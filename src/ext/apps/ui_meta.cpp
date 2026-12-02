#include <algorithm>
#include <optional>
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

/// An array of strings, or std::nullopt for anything else. One bad item
/// discards the list: a partly malformed origin list is not trusted, and an
/// absent list means the host's restrictive default.
static auto parseStringArray(const jsoncons::json &object, std::string_view key) -> std::optional<std::vector<std::string>>
{
  if (!object.contains(key) || !object.at(key).is_array())
  {
    return std::nullopt;
  }

  std::vector<std::string> values;
  for (const jsoncons::json &item : object.at(key).array_range())
  {
    if (!item.is_string())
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
        cspJson[key] = stringArray(*values);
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
    cspValue.connectDomains = parseStringArray(cspJson, kConnectDomainsKey);
    cspValue.resourceDomains = parseStringArray(cspJson, kResourceDomainsKey);
    cspValue.frameDomains = parseStringArray(cspJson, kFrameDomainsKey);
    cspValue.baseUriDomains = parseStringArray(cspJson, kBaseUriDomainsKey);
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

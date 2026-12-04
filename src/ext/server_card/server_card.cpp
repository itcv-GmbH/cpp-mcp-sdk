#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/server_card/server_card.hpp"

#include <jsoncons/json.hpp>
#include <jsoncons/json_error.hpp>
#include <jsoncons/json_options.hpp>

#include "mcp/detail/ascii.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/detail/parsed_absolute_url.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/ext/server_card/input.hpp"
#include "mcp/ext/server_card/key_value_input.hpp"
#include "mcp/ext/server_card/remote.hpp"
#include "mcp/ext/server_card/repository.hpp"
#include "mcp/ext/server_card/server_card_builder.hpp"
#include "mcp/ext/server_card/server_card_error.hpp"
#include "mcp/lifecycle/session/icon.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/transport/http/header_value_codec.hpp"

namespace mcp::ext::server_card
{

namespace
{

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

using Json = jsoncons::json;
using Problems = std::vector<std::string>;

// Lengths from the Server Card schema (schema.ts).
constexpr std::size_t kNameMinLength = 3;
constexpr std::size_t kNameMaxLength = 200;
constexpr std::size_t kVersionMaxLength = 255;
constexpr std::size_t kTextMaxLength = 100;
constexpr unsigned char kUtf8ContinuationMask = 0xC0U;
constexpr unsigned char kUtf8ContinuationBits = 0x80U;
constexpr unsigned char kAsciiDelete = 0x7FU;
constexpr unsigned char kAsciiSpace = 0x20U;

constexpr std::array<std::string_view, 4> kInputFormats = {"string", "number", "boolean", "filepath"};

/// Whether a member must be present.
enum class Presence : std::uint8_t
{
  kOptional,
  kRequired,
};

auto joinProblems(const Problems &problems) -> std::string
{
  std::string message = "Server Card error";
  for (std::size_t index = 0; index < problems.size(); ++index)
  {
    message += index == 0 ? ": " : "; ";
    message += problems[index];
  }
  return message;
}

/// JSON Schema lengths count code points, not bytes.
auto utf8Length(std::string_view text) -> std::size_t
{
  return static_cast<std::size_t>(
    std::count_if(text.begin(), text.end(), [](char character) -> bool { return (static_cast<unsigned char>(character) & kUtf8ContinuationMask) != kUtf8ContinuationBits; }));
}

auto isAsciiAlpha(char character) -> bool
{
  return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
}

auto isAsciiDigit(char character) -> bool
{
  return character >= '0' && character <= '9';
}

auto isAsciiAlnum(char character) -> bool
{
  return isAsciiAlpha(character) || isAsciiDigit(character);
}

/// ECMAScript `\s` restricted to ASCII plus control characters.
auto isSpaceOrControl(char character) -> bool
{
  const auto byte = static_cast<unsigned char>(character);
  return byte <= kAsciiSpace || byte == kAsciiDelete;
}

auto containsSpaceOrControl(std::string_view text) -> bool
{
  return std::any_of(text.begin(), text.end(), isSpaceOrControl);
}

/// `^[a-zA-Z0-9.-]+/[a-zA-Z0-9._-]+$`
auto matchesNamePattern(std::string_view name) -> bool
{
  const std::size_t slash = name.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 == name.size())
  {
    return false;
  }

  const std::string_view publisher = name.substr(0, slash);
  const std::string_view server = name.substr(slash + 1);
  const bool publisherValid =
    std::all_of(publisher.begin(), publisher.end(), [](char character) -> bool { return isAsciiAlnum(character) || character == '.' || character == '-'; });
  const bool serverValid =
    std::all_of(server.begin(), server.end(), [](char character) -> bool { return isAsciiAlnum(character) || character == '.' || character == '_' || character == '-'; });
  return publisherValid && serverValid;
}

/// schema.ts rejects version ranges ('^1.2.3', '~1.2.3', '>=1.2.3', '1.x', '1.*').
auto isVersionRange(std::string_view version) -> bool
{
  if (version.find_first_of("^~<>=*|") != std::string_view::npos || containsSpaceOrControl(version))
  {
    return true;
  }

  const std::string_view core = version.substr(0, version.find_first_of("-+"));
  std::size_t start = 0;
  while (start <= core.size())
  {
    const std::size_t end = (std::min)(core.find('.', start), core.size());
    const std::string_view component = core.substr(start, end - start);
    if (component == "x" || component == "X")
    {
      return true;
    }
    start = end + 1;
  }
  return false;
}

/// Allowed URI schemes for a Server Card URI field.
enum class AllowedUriSchemes : std::uint8_t
{
  /// `http` or `https` (websiteUrl, repository.url).
  kHttpOrHttps,
  /// `http`, `https` or base64-encoded `data:image/*` (icons[].src).
  kIcon,
};

auto isHttpOrHttpsUri(std::string_view value) -> bool
{
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(value);
  return parsed.has_value() && (parsed->scheme == "http" || parsed->scheme == "https");
}

auto isBase64Data(std::string_view payload) -> bool
{
  constexpr std::size_t kMaxBase64Padding = 2;
  if (payload.empty())
  {
    return false;
  }

  std::size_t padding = 0;
  for (const char character : payload)
  {
    if (character == '=')
    {
      ++padding;
      if (padding > kMaxBase64Padding)
      {
        return false;
      }
      continue;
    }
    if (padding > 0 || (!isAsciiAlnum(character) && character != '+' && character != '/'))
    {
      return false;
    }
  }
  return payload.size() > padding;
}

/// RFC 2397 `data:` URI carrying base64-encoded `image/*` data (schema.json `Icon.src`).
auto isBase64ImageDataUri(std::string_view value) -> bool
{
  constexpr std::string_view kDataScheme = "data:";
  constexpr std::string_view kImageTypePrefix = "image/";
  constexpr std::string_view kBase64Param = "base64";

  if (containsSpaceOrControl(value) || value.size() <= kDataScheme.size())
  {
    return false;
  }
  if (!mcp::detail::equalsIgnoreCaseAscii(value.substr(0, kDataScheme.size()), kDataScheme))
  {
    return false;
  }

  const std::size_t comma = value.find(',', kDataScheme.size());
  if (comma == std::string_view::npos)
  {
    return false;
  }

  const std::string_view metadata = value.substr(kDataScheme.size(), comma - kDataScheme.size());
  const std::string_view payload = value.substr(comma + 1);
  if (!isBase64Data(payload))
  {
    return false;
  }

  const std::size_t firstSemi = metadata.find(';');
  if (firstSemi == std::string_view::npos)
  {
    return false;
  }

  const std::string_view mediaType = metadata.substr(0, firstSemi);
  if (mediaType.size() <= kImageTypePrefix.size() || !mcp::detail::equalsIgnoreCaseAscii(mediaType.substr(0, kImageTypePrefix.size()), kImageTypePrefix))
  {
    return false;
  }

  const std::string_view subtype = mediaType.substr(kImageTypePrefix.size());
  if (!transport::http::isAsciiToken(subtype))
  {
    return false;
  }

  const std::size_t lastSemi = metadata.rfind(';');
  return mcp::detail::equalsIgnoreCaseAscii(metadata.substr(lastSemi + 1), kBase64Param);
}

auto isAllowedUri(std::string_view value, AllowedUriSchemes allowed) -> bool
{
  if (isHttpOrHttpsUri(value))
  {
    return true;
  }
  return allowed == AllowedUriSchemes::kIcon && isBase64ImageDataUri(value);
}

auto isTemplateIdentifier(std::string_view name) -> bool
{
  if (name.empty() || (!isAsciiAlpha(name.front()) && name.front() != '_'))
  {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char character) -> bool { return isAsciiAlnum(character) || character == '_'; });
}

/// `^(https?://[^\s]+|\{[a-zA-Z_][a-zA-Z0-9_]*\}[^\s]*)$`
auto matchesRemoteUrlPattern(std::string_view url) -> bool
{
  if (containsSpaceOrControl(url))
  {
    return false;
  }

  for (const std::string_view prefix : {std::string_view("http://"), std::string_view("https://")})
  {
    if (url.substr(0, prefix.size()) == prefix)
    {
      return url.size() > prefix.size();
    }
  }

  if (url.empty() || url.front() != '{')
  {
    return false;
  }

  const std::size_t close = url.find('}');
  return close != std::string_view::npos && isTemplateIdentifier(url.substr(1, close - 1));
}

/// "Must be a clean relative path": no leading slash, no empty, "." or ".."
/// segments, no backslashes.
auto isCleanRelativePath(std::string_view path) -> bool
{
  if (path.empty() || path.front() == '/' || path.find('\\') != std::string_view::npos || containsSpaceOrControl(path))
  {
    return false;
  }

  std::size_t start = 0;
  while (start <= path.size())
  {
    const std::size_t end = (std::min)(path.find('/', start), path.size());
    const std::string_view segment = path.substr(start, end - start);
    if (segment.empty() || segment == "." || segment == "..")
    {
      return false;
    }
    start = end + 1;
  }
  return true;
}

class Validator
{
public:
  auto problems() -> Problems & { return problems_; }

  auto add(const std::string &path, std::string_view problem) -> void { problems_.push_back(path + ": " + std::string(problem)); }

  /// Checks an optional or required string member; returns it when it is a string.
  auto stringMember(const Json &object, std::string_view key, const std::string &path, Presence presence) -> std::optional<std::string>
  {
    if (!object.contains(key))
    {
      if (presence == Presence::kRequired)
      {
        add(path + std::string(key), "is required");
      }
      return std::nullopt;
    }

    const Json &value = object.at(key);
    if (!value.is_string())
    {
      add(path + std::string(key), "must be a string");
      return std::nullopt;
    }
    return value.as<std::string>();
  }

  auto boolMember(const Json &object, std::string_view key, const std::string &path) -> void
  {
    if (object.contains(key) && !object.at(key).is_bool())
    {
      add(path + std::string(key), "must be a boolean");
    }
  }

  auto stringArrayMember(const Json &object, std::string_view key, const std::string &path) -> void
  {
    if (!object.contains(key))
    {
      return;
    }

    const Json &value = object.at(key);
    if (!value.is_array())
    {
      add(path + std::string(key), "must be an array of strings");
      return;
    }

    std::size_t index = 0;
    for (const Json &item : value.array_range())
    {
      if (!item.is_string())
      {
        add(path + std::string(key) + "[" + std::to_string(index) + "]", "must be a string");
      }
      ++index;
    }
  }

  auto lengthBetween(const std::optional<std::string> &value, const std::string &path, std::size_t minimum, std::size_t maximum) -> void
  {
    if (!value.has_value())
    {
      return;
    }

    const std::size_t length = utf8Length(*value);
    if (length < minimum || length > maximum)
    {
      add(path, "length must be between " + std::to_string(minimum) + " and " + std::to_string(maximum) + " characters");
    }
  }

  auto uriMember(const Json &object, std::string_view key, const std::string &path, Presence presence, AllowedUriSchemes allowed) -> void
  {
    const std::optional<std::string> value = stringMember(object, key, path, presence);
    if (value.has_value() && !isAllowedUri(*value, allowed))
    {
      const std::string_view detail =
        allowed == AllowedUriSchemes::kIcon ? "must be an absolute URI with an http, https or base64 image data: scheme" : "must be an absolute URI with an http or https scheme";
      add(path + std::string(key), detail);
    }
  }

  auto input(const Json &value, const std::string &path) -> void
  {
    if (!value.is_object())
    {
      add(path, "must be an object");
      return;
    }

    const std::string prefix = path + ".";
    stringMember(value, "description", prefix, Presence::kOptional);
    boolMember(value, "isRequired", prefix);
    boolMember(value, "isSecret", prefix);
    const std::optional<std::string> format = stringMember(value, "format", prefix, Presence::kOptional);
    if (format.has_value() && std::find(kInputFormats.begin(), kInputFormats.end(), *format) == kInputFormats.end())
    {
      add(prefix + "format", "must be one of string, number, boolean, filepath");
    }
    stringMember(value, "default", prefix, Presence::kOptional);
    stringMember(value, "placeholder", prefix, Presence::kOptional);
    stringMember(value, "value", prefix, Presence::kOptional);
    stringArrayMember(value, "choices", prefix);
  }

  auto inputMap(const Json &object, std::string_view key, const std::string &path) -> void
  {
    if (!object.contains(key))
    {
      return;
    }

    const Json &value = object.at(key);
    if (!value.is_object())
    {
      add(path + std::string(key), "must be an object");
      return;
    }

    for (const auto &member : value.object_range())
    {
      input(member.value(), path + std::string(key) + "[\"" + std::string(member.key()) + "\"]");
    }
  }

  auto keyValueInput(const Json &value, const std::string &path) -> void
  {
    input(value, path);
    if (!value.is_object())
    {
      return;
    }

    // RFC 9110 section 5.1: field-name = token. A name outside that grammar
    // (CR, LF, ':' or whitespace) could split or forge request headers.
    const std::optional<std::string> name = stringMember(value, "name", path + ".", Presence::kRequired);
    if (name.has_value() && !transport::http::isAsciiToken(*name))
    {
      add(path + ".name", "must be an HTTP field name (RFC 9110 token)");
    }
    inputMap(value, "variables", path + ".");
  }

  auto icon(const Json &value, const std::string &path) -> void
  {
    if (!value.is_object())
    {
      add(path, "must be an object");
      return;
    }

    const std::string prefix = path + ".";
    uriMember(value, "src", prefix, Presence::kRequired, AllowedUriSchemes::kIcon);
    stringMember(value, "mimeType", prefix, Presence::kOptional);
    stringArrayMember(value, "sizes", prefix);
    const std::optional<std::string> theme = stringMember(value, "theme", prefix, Presence::kOptional);
    if (theme.has_value() && *theme != "light" && *theme != "dark")
    {
      add(prefix + "theme", "must be light or dark");
    }
  }

  auto repository(const Json &value, const std::string &path) -> void
  {
    if (!value.is_object())
    {
      add(path, "must be an object");
      return;
    }

    const std::string prefix = path + ".";
    uriMember(value, "url", prefix, Presence::kRequired, AllowedUriSchemes::kHttpOrHttps);
    stringMember(value, "source", prefix, Presence::kRequired);
    const std::optional<std::string> subfolder = stringMember(value, "subfolder", prefix, Presence::kOptional);
    if (subfolder.has_value() && !isCleanRelativePath(*subfolder))
    {
      add(prefix + "subfolder", "must be a clean relative path");
    }
    stringMember(value, "id", prefix, Presence::kOptional);
  }

  auto remote(const Json &value, const std::string &path) -> void  // NOLINT(readability-function-cognitive-complexity)
  {
    if (!value.is_object())
    {
      add(path, "must be an object");
      return;
    }

    const std::string prefix = path + ".";
    const std::optional<std::string> type = stringMember(value, "type", prefix, Presence::kRequired);
    if (type.has_value() && *type != "streamable-http" && *type != "sse")
    {
      add(prefix + "type", "must be streamable-http or sse");
    }

    const std::optional<std::string> url = stringMember(value, "url", prefix, Presence::kRequired);
    if (url.has_value() && !matchesRemoteUrlPattern(*url))
    {
      add(prefix + "url", "must start with http://, https:// or a {variable} and contain no whitespace");
    }

    if (value.contains("headers"))
    {
      const Json &headers = value.at("headers");
      if (!headers.is_array())
      {
        add(prefix + "headers", "must be an array");
      }
      else
      {
        std::size_t index = 0;
        for (const Json &header : headers.array_range())
        {
          keyValueInput(header, prefix + "headers[" + std::to_string(index) + "]");
          ++index;
        }
      }
    }

    inputMap(value, "variables", prefix);
    stringArrayMember(value, "supportedProtocolVersions", prefix);

    if (value.contains("extensionsInfo"))
    {
      const Json &extensionsInfo = value.at("extensionsInfo");
      if (!extensionsInfo.is_object())
      {
        add(prefix + "extensionsInfo", "must be an object");
        return;
      }

      for (const auto &member : extensionsInfo.object_range())
      {
        const std::string memberPath = prefix + "extensionsInfo[\"" + std::string(member.key()) + "\"]";
        // Keys follow the `_meta` key rules with a mandatory prefix.
        if (!sdk::isValidExtensionIdentifier(member.key()))
        {
          add(memberPath, "key must be an extension identifier with a prefix");
        }
        if (!member.value().is_object())
        {
          add(memberPath, "must be an object");
        }
      }
    }
  }

  auto card(const Json &document) -> void  // NOLINT(readability-function-cognitive-complexity)
  {
    if (!document.is_object())
    {
      add("$", "a Server Card must be a JSON object");
      return;
    }

    const std::optional<std::string> schema = stringMember(document, "$schema", "", Presence::kRequired);
    if (schema.has_value() && *schema != kServerCardSchemaUrl)
    {
      add("$schema", "must be " + std::string(kServerCardSchemaUrl));
    }

    const std::optional<std::string> name = stringMember(document, "name", "", Presence::kRequired);
    if (name.has_value())
    {
      lengthBetween(name, "name", kNameMinLength, kNameMaxLength);
      if (!matchesNamePattern(*name))
      {
        add("name", "must match publisher/name ([a-zA-Z0-9.-]+/[a-zA-Z0-9._-]+)");
      }
    }

    const std::optional<std::string> version = stringMember(document, "version", "", Presence::kRequired);
    if (version.has_value())
    {
      lengthBetween(version, "version", 0, kVersionMaxLength);
      if (isVersionRange(*version))
      {
        add("version", "must be a single version, not a range");
      }
    }

    lengthBetween(stringMember(document, "description", "", Presence::kRequired), "description", 1, kTextMaxLength);
    lengthBetween(stringMember(document, "title", "", Presence::kOptional), "title", 1, kTextMaxLength);
    uriMember(document, "websiteUrl", "", Presence::kOptional, AllowedUriSchemes::kHttpOrHttps);

    if (document.contains("repository"))
    {
      repository(document.at("repository"), "repository");
    }

    for (const std::string_view key : {std::string_view("icons"), std::string_view("remotes")})
    {
      if (!document.contains(key))
      {
        continue;
      }

      const Json &items = document.at(key);
      if (!items.is_array())
      {
        add(std::string(key), "must be an array");
        continue;
      }

      std::size_t index = 0;
      for (const Json &item : items.array_range())
      {
        const std::string path = std::string(key) + "[" + std::to_string(index) + "]";
        if (key == "icons")
        {
          icon(item, path);
        }
        else
        {
          remote(item, path);
        }
        ++index;
      }
    }

    if (document.contains("_meta") && !document.at("_meta").is_object())
    {
      add("_meta", "must be an object");
    }
  }

private:
  Problems problems_;
};

auto optionalString(const Json &object, std::string_view key) -> std::optional<std::string>
{
  if (object.contains(key))
  {
    return object.at(key).as<std::string>();
  }
  return std::nullopt;
}

auto optionalStringArray(const Json &object, std::string_view key) -> std::optional<std::vector<std::string>>
{
  if (!object.contains(key))
  {
    return std::nullopt;
  }

  std::vector<std::string> values;
  for (const Json &item : object.at(key).array_range())
  {
    values.push_back(item.as<std::string>());
  }
  return values;
}

auto parseInputFields(const Json &value, Input &input) -> void
{
  input.description = optionalString(value, "description");
  if (value.contains("isRequired"))
  {
    input.isRequired = value.at("isRequired").as<bool>();
  }
  if (value.contains("isSecret"))
  {
    input.isSecret = value.at("isSecret").as<bool>();
  }
  input.format = optionalString(value, "format");
  input.defaultValue = optionalString(value, "default");
  input.placeholder = optionalString(value, "placeholder");
  input.value = optionalString(value, "value");
  input.choices = optionalStringArray(value, "choices");
}

auto parseInputMap(const Json &object, std::string_view key) -> std::optional<std::map<std::string, Input>>
{
  if (!object.contains(key))
  {
    return std::nullopt;
  }

  std::map<std::string, Input> inputs;
  for (const auto &member : object.at(key).object_range())
  {
    Input input;
    parseInputFields(member.value(), input);
    inputs.emplace(std::string(member.key()), std::move(input));
  }
  return inputs;
}

auto parseRemote(const Json &value) -> Remote
{
  Remote remote;
  remote.type = value.at("type").as<std::string>() == "sse" ? RemoteType::kSse : RemoteType::kStreamableHttp;
  remote.url = value.at("url").as<std::string>();

  if (value.contains("headers"))
  {
    std::vector<KeyValueInput> headers;
    for (const Json &headerJson : value.at("headers").array_range())
    {
      KeyValueInput header;
      parseInputFields(headerJson, header);
      header.name = headerJson.at("name").as<std::string>();
      header.variables = parseInputMap(headerJson, "variables");
      headers.push_back(std::move(header));
    }
    remote.headers = std::move(headers);
  }

  remote.variables = parseInputMap(value, "variables");
  remote.supportedProtocolVersions = optionalStringArray(value, "supportedProtocolVersions");

  if (value.contains("extensionsInfo"))
  {
    std::map<std::string, Json> extensionsInfo;
    for (const auto &member : value.at("extensionsInfo").object_range())
    {
      extensionsInfo.emplace(std::string(member.key()), member.value());
    }
    remote.extensionsInfo = std::move(extensionsInfo);
  }

  return remote;
}

auto parseIcon(const Json &value) -> lifecycle::session::Icon
{
  return lifecycle::session::Icon(value.at("src").as<std::string>(), optionalString(value, "mimeType"), optionalStringArray(value, "sizes"), optionalString(value, "theme"));
}

auto inputToJson(const Input &input) -> Json
{
  Json json = Json::object();
  if (input.description.has_value())
  {
    json["description"] = *input.description;
  }
  if (input.isRequired.has_value())
  {
    json["isRequired"] = *input.isRequired;
  }
  if (input.isSecret.has_value())
  {
    json["isSecret"] = *input.isSecret;
  }
  if (input.format.has_value())
  {
    json["format"] = *input.format;
  }
  if (input.defaultValue.has_value())
  {
    json["default"] = *input.defaultValue;
  }
  if (input.placeholder.has_value())
  {
    json["placeholder"] = *input.placeholder;
  }
  if (input.value.has_value())
  {
    json["value"] = *input.value;
  }
  if (input.choices.has_value())
  {
    json["choices"] = Json::array(input.choices->begin(), input.choices->end());
  }
  return json;
}

auto inputMapToJson(const std::map<std::string, Input> &inputs) -> Json
{
  Json json = Json::object();
  for (const auto &[name, input] : inputs)
  {
    json[name] = inputToJson(input);
  }
  return json;
}

auto remoteToJson(const Remote &remote) -> Json
{
  Json json = Json::object();
  json["type"] = remote.type == RemoteType::kSse ? "sse" : "streamable-http";
  json["url"] = remote.url;

  if (remote.headers.has_value())
  {
    Json headers = Json::array();
    for (const KeyValueInput &header : *remote.headers)
    {
      Json headerJson = inputToJson(header);
      headerJson["name"] = header.name;
      if (header.variables.has_value())
      {
        headerJson["variables"] = inputMapToJson(*header.variables);
      }
      headers.push_back(std::move(headerJson));
    }
    json["headers"] = std::move(headers);
  }

  if (remote.variables.has_value())
  {
    json["variables"] = inputMapToJson(*remote.variables);
  }

  if (remote.supportedProtocolVersions.has_value())
  {
    json["supportedProtocolVersions"] = Json::array(remote.supportedProtocolVersions->begin(), remote.supportedProtocolVersions->end());
  }

  if (remote.extensionsInfo.has_value())
  {
    Json extensionsInfo = Json::object();
    for (const auto &[identifier, information] : *remote.extensionsInfo)
    {
      extensionsInfo[identifier] = information;
    }
    json["extensionsInfo"] = std::move(extensionsInfo);
  }

  return json;
}

auto repositoryToJson(const Repository &repository) -> Json
{
  Json json = Json::object();
  json["url"] = repository.url;
  json["source"] = repository.source;
  if (repository.subfolder.has_value())
  {
    json["subfolder"] = *repository.subfolder;
  }
  if (repository.id.has_value())
  {
    json["id"] = *repository.id;
  }
  return json;
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)

}  // namespace

// ---------------------------------------------------------------------------
// ServerCardError
// ---------------------------------------------------------------------------

ServerCardError::ServerCardError(ServerCardErrorCode code, std::vector<std::string> problems)
  : std::runtime_error(joinProblems(problems))
  , code_(code)
  , problems_(std::move(problems))
{
}

auto ServerCardError::code() const noexcept -> ServerCardErrorCode
{
  return code_;
}

auto ServerCardError::problems() const noexcept -> const std::vector<std::string> &
{
  return problems_;
}

// ---------------------------------------------------------------------------
// ServerCard
// ---------------------------------------------------------------------------

auto ServerCard::validate(const jsoncons::json &document) -> std::vector<std::string>
{
  Validator validator;
  validator.card(document);
  return std::move(validator.problems());
}

auto ServerCard::fromJson(const jsoncons::json &document) -> ServerCard
{
  Problems problems = validate(document);
  if (!problems.empty())
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidDocument, std::move(problems));
  }

  ServerCard card;
  card.document_ = document;
  card.name_ = document.at("name").as<std::string>();
  card.version_ = document.at("version").as<std::string>();
  card.description_ = document.at("description").as<std::string>();
  card.title_ = optionalString(document, "title");
  card.websiteUrl_ = optionalString(document, "websiteUrl");

  if (document.contains("repository"))
  {
    const Json &repository = document.at("repository");
    card.repository_ =
      Repository {repository.at("url").as<std::string>(), repository.at("source").as<std::string>(), optionalString(repository, "subfolder"), optionalString(repository, "id")};
  }

  if (document.contains("icons"))
  {
    for (const Json &icon : document.at("icons").array_range())
    {
      card.icons_.push_back(parseIcon(icon));
    }
  }

  if (document.contains("remotes"))
  {
    for (const Json &remote : document.at("remotes").array_range())
    {
      card.remotes_.push_back(parseRemote(remote));
    }
  }

  if (document.contains("_meta"))
  {
    card.meta_ = document.at("_meta");
  }

  return card;
}

auto ServerCard::parse(std::string_view text) -> ServerCard
{
  if (text.size() > kMaxServerCardDocumentBytes)
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidDocument, {"$: the document exceeds " + std::to_string(kMaxServerCardDocumentBytes) + " bytes"});
  }

  Json document;
  try
  {
    jsoncons::json_options parseOptions;
    parseOptions.max_nesting_depth(kMaxServerCardJsonNestingDepth);
    document = Json::parse(text, parseOptions);
  }
  catch (const jsoncons::ser_error &error)
  {
    if (error.code() == jsoncons::json_errc::max_nesting_depth_exceeded)
    {
      throw ServerCardError(ServerCardErrorCode::kInvalidDocument, {"$: JSON nesting depth exceeds " + std::to_string(kMaxServerCardJsonNestingDepth)});
    }
    throw ServerCardError(ServerCardErrorCode::kInvalidDocument, {"$: the document is not valid JSON"});
  }
  catch (const std::exception &)
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidDocument, {"$: the document is not valid JSON"});
  }
  return fromJson(document);
}

auto ServerCard::name() const noexcept -> const std::string &
{
  return name_;
}

auto ServerCard::version() const noexcept -> const std::string &
{
  return version_;
}

auto ServerCard::description() const noexcept -> const std::string &
{
  return description_;
}

auto ServerCard::title() const noexcept -> const std::optional<std::string> &
{
  return title_;
}

auto ServerCard::websiteUrl() const noexcept -> const std::optional<std::string> &
{
  return websiteUrl_;
}

auto ServerCard::repository() const noexcept -> const std::optional<Repository> &
{
  return repository_;
}

auto ServerCard::icons() const noexcept -> const std::vector<lifecycle::session::Icon> &
{
  return icons_;
}

auto ServerCard::remotes() const noexcept -> const std::vector<Remote> &
{
  return remotes_;
}

auto ServerCard::meta() const noexcept -> const std::optional<jsoncons::json> &
{
  return meta_;
}

auto ServerCard::toJson() const noexcept -> const jsoncons::json &
{
  return document_;
}

auto ServerCard::serialize() const -> std::string
{
  std::string text;
  document_.dump(text);
  return text;
}

auto ServerCard::contradictions(const lifecycle::session::Implementation &serverInfo, const std::vector<std::string> &supportedVersions) const -> std::vector<std::string>
{
  Problems found;

  // Only a reverse-DNS serverInfo.name can contradict the card's name.
  if (matchesNamePattern(serverInfo.name()) && serverInfo.name() != name_)
  {
    found.push_back("name: the card says \"" + name_ + "\", serverInfo.name is \"" + serverInfo.name() + "\"");
  }

  if (serverInfo.version() != version_)
  {
    found.push_back("version: the card says \"" + version_ + "\", serverInfo.version is \"" + serverInfo.version() + "\"");
  }

  if (title_.has_value() && serverInfo.title().has_value() && *title_ != *serverInfo.title())
  {
    found.push_back("title: the card says \"" + *title_ + "\", serverInfo.title is \"" + *serverInfo.title() + "\"");
  }

  if (serverInfo.description().has_value() && *serverInfo.description() != description_)
  {
    found.emplace_back("description: the card's description differs from serverInfo.description");
  }

  for (std::size_t index = 0; index < remotes_.size(); ++index)
  {
    const std::optional<std::vector<std::string>> &listed = remotes_[index].supportedProtocolVersions;
    if (!listed.has_value())
    {
      continue;
    }

    for (const std::string &version : *listed)
    {
      if (std::find(supportedVersions.begin(), supportedVersions.end(), version) == supportedVersions.end())
      {
        std::string problem = "remotes[" + std::to_string(index) + "].supportedProtocolVersions: lists ";
        problem += version;
        problem += ", which server/discover does not report";
        found.push_back(std::move(problem));
      }
    }
  }

  return found;
}

// ---------------------------------------------------------------------------
// ServerCardBuilder
// ---------------------------------------------------------------------------

ServerCardBuilder::ServerCardBuilder(const lifecycle::session::Implementation &serverInfo)
  : name_(serverInfo.name())
  , version_(serverInfo.version())
  , description_(serverInfo.description())
  , title_(serverInfo.title())
  , websiteUrl_(serverInfo.websiteUrl())
  , icons_(serverInfo.icons().value_or(std::vector<lifecycle::session::Icon> {}))
{
}

ServerCardBuilder::ServerCardBuilder(std::string name, std::string version, std::string description)
  : name_(std::move(name))
  , version_(std::move(version))
  , description_(std::move(description))
{
}

auto ServerCardBuilder::name(std::string value) -> ServerCardBuilder &
{
  name_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::version(std::string value) -> ServerCardBuilder &
{
  version_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::description(std::string value) -> ServerCardBuilder &
{
  description_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::title(std::string value) -> ServerCardBuilder &
{
  title_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::websiteUrl(std::string value) -> ServerCardBuilder &
{
  websiteUrl_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::repository(Repository value) -> ServerCardBuilder &
{
  repository_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::icon(lifecycle::session::Icon value) -> ServerCardBuilder &
{
  icons_.push_back(std::move(value));
  return *this;
}

auto ServerCardBuilder::remote(Remote value) -> ServerCardBuilder &
{
  remotes_.push_back(std::move(value));
  return *this;
}

auto ServerCardBuilder::meta(jsoncons::json value) -> ServerCardBuilder &
{
  meta_ = std::move(value);
  return *this;
}

auto ServerCardBuilder::toJson() const -> jsoncons::json
{
  Json document = Json::object();
  document["$schema"] = std::string(kServerCardSchemaUrl);
  document["name"] = name_;
  document["version"] = version_;
  if (description_.has_value())
  {
    document["description"] = *description_;
  }
  if (title_.has_value())
  {
    document["title"] = *title_;
  }
  if (websiteUrl_.has_value())
  {
    document["websiteUrl"] = *websiteUrl_;
  }
  if (repository_.has_value())
  {
    document["repository"] = repositoryToJson(*repository_);
  }
  if (!icons_.empty())
  {
    Json icons = Json::array();
    for (const lifecycle::session::Icon &icon : icons_)
    {
      icons.emplace_back(mcp::detail::iconToJson(icon));
    }
    document["icons"] = std::move(icons);
  }
  if (!remotes_.empty())
  {
    Json remotes = Json::array();
    for (const Remote &remote : remotes_)
    {
      remotes.push_back(remoteToJson(remote));
    }
    document["remotes"] = std::move(remotes);
  }
  if (meta_.has_value())
  {
    document["_meta"] = *meta_;
  }
  return document;
}

auto ServerCardBuilder::build() const -> ServerCard
{
  return ServerCard::fromJson(toJson());
}

}  // namespace mcp::ext::server_card

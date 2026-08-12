#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/jsonrpc/meta.hpp"

namespace mcp::jsonrpc::meta
{

// W3C Trace Context / W3C Baggage ABNF limits used by the syntax validators.
constexpr std::size_t kTraceParentVersionLength = 2;  // version = 2HEXDIGLC
constexpr std::size_t kTraceParentTraceIdLength = 32;  // trace-id = 32HEXDIGLC
constexpr std::size_t kTraceParentParentIdLength = 16;  // parent-id = 16HEXDIGLC
constexpr std::size_t kTraceParentFlagsLength = 2;  // trace-flags = 2HEXDIGLC
constexpr std::size_t kTraceParentLength = kTraceParentVersionLength + kTraceParentTraceIdLength + kTraceParentParentIdLength + kTraceParentFlagsLength + 3;
constexpr std::size_t kTraceParentTraceIdStart = kTraceParentVersionLength + 1;
constexpr std::size_t kTraceParentParentIdStart = kTraceParentTraceIdStart + kTraceParentTraceIdLength + 1;
constexpr std::size_t kTraceParentFlagsStart = kTraceParentParentIdStart + kTraceParentParentIdLength + 1;

constexpr std::size_t kMaxTraceStateMembers = 32;  // list = list-member 0*31( OWS "," OWS list-member )
constexpr std::size_t kMaxTraceStateKeyLength = 256;  // simple-key = lcalpha 0*255( ... )
constexpr std::size_t kMaxTraceStateValueLength = 256;  // value = 0*256( chr )
constexpr std::size_t kMaxTenantIdLength = 241;  // tenant-id = ( lcalpha / DIGIT ) 0*240( ... )
constexpr std::size_t kMaxSystemIdLength = 14;  // system-id = lcalpha 0*13( ... )

constexpr std::size_t kMaxBaggageMembers = 180;  // baggage-string = list-member 0*179( ... )

// Merge depth guard. mergeMeta recurses once per nesting level of the `_meta`
// object; realistic metadata is shallow, so this only bounds hostile or
// degenerate input.
constexpr std::size_t kMaxMetaMergeDepth = 64;

namespace detail
{

constexpr std::string_view kWhitespace = " \t";

auto isAsciiWhitespace(char value) noexcept -> bool
{
  return value == ' ' || value == '\t';
}

auto isLowerHexDigit(char value) noexcept -> bool
{
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

auto isAsciiLetter(char value) noexcept -> bool
{
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

auto isAsciiLowerLetter(char value) noexcept -> bool
{
  return value >= 'a' && value <= 'z';
}

auto isAsciiDigit(char value) noexcept -> bool
{
  return value >= '0' && value <= '9';
}

auto skipAsciiWhitespace(std::string_view value, std::size_t position) -> std::size_t
{
  while (position < value.size() && isAsciiWhitespace(value[position]))
  {
    ++position;
  }

  return position;
}

auto isIdentifierChar(char value) noexcept -> bool
{
  // lcalpha / DIGIT / "_" / "-" / "*" / "/"
  return (value >= 'a' && value <= 'z') || isAsciiDigit(value) || value == '_' || value == '-' || value == '*' || value == '/';
}

auto isAllZero(std::string_view hexDigits) noexcept -> bool
{
  return std::all_of(hexDigits.begin(), hexDigits.end(), [](char value) -> bool { return value == '0'; });
}

auto isValidLabel(std::string_view label) noexcept -> bool
{
  if (label.empty() || !isAsciiLetter(label.front()))
  {
    return false;
  }

  const bool allInteriorValid = std::all_of(label.begin(), label.end(), [](char value) -> bool { return isAsciiLetter(value) || isAsciiDigit(value) || value == '-'; });
  return allInteriorValid && (isAsciiLetter(label.back()) || isAsciiDigit(label.back()));
}

auto isValidMetaName(std::string_view name) noexcept -> bool
{
  if (name.empty())
  {
    return true;
  }

  if (!isAsciiLetter(name.front()) && !isAsciiDigit(name.front()))
  {
    return false;
  }

  const bool allInteriorValid =
    std::all_of(name.begin(), name.end(), [](char value) -> bool { return isAsciiLetter(value) || isAsciiDigit(value) || value == '-' || value == '_' || value == '.'; });
  return allInteriorValid && (isAsciiLetter(name.back()) || isAsciiDigit(name.back()));
}

auto ensureMetaObject(const JsonValue &meta, const char *context) -> void
{
  if (!meta.is_object())
  {
    throw std::invalid_argument(std::string(context) + " must be a JSON object");
  }
}

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
// Byte-range literals are the exact ABNF productions of the W3C
// specifications (trace-context REC: value = %x20 / %x21-2B / %x2D-3C /
// %x3E-7E; baggage CR: baggage-octet = %x21 / %x23-2B / %x2D-3A / %x3C-5B /
// %x5D-7E), mirroring include/mcp/detail/ascii.hpp's scoped exception for
// explicit ASCII range checks.
auto isTraceStateValueCharacter(char value) noexcept -> bool
{
  const auto octet = static_cast<unsigned char>(value);
  return octet == 0x20 || (octet >= 0x21 && octet <= 0x2B) || (octet >= 0x2D && octet <= 0x3C) || (octet >= 0x3E && octet <= 0x7E);
}

auto isBaggageOctet(char value) noexcept -> bool
{
  const auto octet = static_cast<unsigned char>(value);
  return octet == 0x21 || (octet >= 0x23 && octet <= 0x2B) || (octet >= 0x2D && octet <= 0x3A) || (octet >= 0x3C && octet <= 0x5B) || (octet >= 0x5D && octet <= 0x7E);
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

auto allIdentifierCharacters(std::string_view identifier) noexcept -> bool
{
  return std::all_of(identifier.begin(), identifier.end(), isIdentifierChar);
}

auto isTokenCharacter(char value) noexcept -> bool
{
  if (isAsciiLetter(value) || isAsciiDigit(value))
  {
    return true;
  }

  switch (value)
  {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
      return true;
    default:
      return false;
  }
}

auto parseBaggageKey(std::string_view value, std::size_t position) -> std::optional<std::size_t>
{
  const std::size_t keyStart = position;
  while (position < value.size() && isTokenCharacter(value[position]))
  {
    ++position;
  }

  if (position == keyStart)
  {
    return std::nullopt;
  }

  return position;
}

auto parseBaggageValue(std::string_view value, std::size_t position) -> std::size_t
{
  while (position < value.size() && isBaggageOctet(value[position]))
  {
    ++position;
  }

  return position;
}

// REC ABNF: key = simple-key / multi-tenant-key;
// simple-key = lcalpha 0*255( lcalpha / DIGIT / "_" / "-" / "*" / "/" );
// multi-tenant-key = tenant-id "@" system-id;
// tenant-id = ( lcalpha / DIGIT ) 0*240( ... ); system-id = lcalpha 0*13( ... )
auto isValidTraceStateKey(std::string_view key) -> bool
{
  if (key.empty() || key.size() > kMaxTraceStateKeyLength)
  {
    return false;
  }

  const std::size_t tenantSeparator = key.find('@');
  if (tenantSeparator == std::string_view::npos)
  {
    return isAsciiLowerLetter(key.front()) && allIdentifierCharacters(key);
  }

  if (key.find('@', tenantSeparator + 1) != std::string_view::npos)
  {
    return false;
  }

  const std::string_view tenantId = key.substr(0, tenantSeparator);
  const std::string_view systemId = key.substr(tenantSeparator + 1);
  if (tenantId.empty() || tenantId.size() > kMaxTenantIdLength || systemId.empty() || systemId.size() > kMaxSystemIdLength)
  {
    return false;
  }

  if (!isAsciiLowerLetter(tenantId.front()) && !isAsciiDigit(tenantId.front()))
  {
    return false;
  }

  if (!isAsciiLowerLetter(systemId.front()))
  {
    return false;
  }

  return allIdentifierCharacters(tenantId) && allIdentifierCharacters(systemId);
}

// REC ABNF: list-member = key "=" value; value = 0*256( chr ).
auto isValidTraceStateMember(std::string_view member) -> bool
{
  const std::size_t equalsPosition = member.find('=');
  if (equalsPosition == std::string_view::npos)
  {
    return false;
  }

  const std::string_view key = member.substr(0, equalsPosition);
  const std::string_view itemValue = member.substr(equalsPosition + 1);
  if (itemValue.size() > kMaxTraceStateValueLength)
  {
    return false;
  }

  return isValidTraceStateKey(key) && std::all_of(itemValue.begin(), itemValue.end(), isTraceStateValueCharacter);
}

// CR ABNF: property = key OWS "=" OWS value / key OWS. Parses
// `*( OWS ";" OWS property )`; returns the position at the terminating `,`
// or the end of the string, or nullopt when malformed.
auto parseBaggageProperties(std::string_view value, std::size_t position) -> std::optional<std::size_t>
{
  while (true)
  {
    position = skipAsciiWhitespace(value, position);
    if (position >= value.size() || value[position] == ',')
    {
      return position;
    }

    if (value[position] != ';')
    {
      return std::nullopt;
    }

    position = skipAsciiWhitespace(value, position + 1);
    const std::optional<std::size_t> propertyKeyEnd = parseBaggageKey(value, position);
    if (!propertyKeyEnd.has_value())
    {
      return std::nullopt;
    }

    position = skipAsciiWhitespace(value, *propertyKeyEnd);
    if (position < value.size() && value[position] == '=')
    {
      position = skipAsciiWhitespace(value, position + 1);
      position = parseBaggageValue(value, position);
    }
    // Bare-key property: property = key OWS — no value part.
  }
}

// Recursion is deliberate and safe here: jsoncons object storage is a
// vector-backed sorted map, so holding pointers to sibling members across an
// insertion would dangle; recursion processes each nested object
// synchronously before its parent mutates further. Depth is bounded by
// kMaxMetaMergeDepth, so hostile or degenerate metadata cannot drive
// unbounded recursion.
// NOLINTNEXTLINE(misc-no-recursion)
auto mergeMetaImpl(JsonValue &target, const JsonValue &additions, std::size_t depth) -> void
{
  ensureMetaObject(target, "target");
  ensureMetaObject(additions, "additions");

  if (depth == 0)
  {
    return;
  }

  for (const auto &member : additions.object_range())
  {
    if (!target.contains(member.key()))
    {
      target[member.key()] = member.value();
      continue;
    }

    if (target.at(member.key()).is_object() && member.value().is_object())
    {
      mergeMetaImpl(target.at(member.key()), member.value(), depth - 1);
    }
    // Conflicting non-object values: keep the existing target value.
  }
}

auto metaOfParams(const JsonValue *params) -> const JsonValue *
{
  if (params == nullptr || !params->is_object() || !params->contains("_meta"))
  {
    return nullptr;
  }

  const JsonValue &metaValue = params->at("_meta");
  if (!metaValue.is_object())
  {
    return nullptr;
  }

  return &metaValue;
}

auto metaOfParams(JsonValue *params) -> JsonValue *
{
  if (params == nullptr || !params->is_object() || !params->contains("_meta"))
  {
    return nullptr;
  }

  JsonValue &metaValue = params->at("_meta");
  if (!metaValue.is_object())
  {
    return nullptr;
  }

  return &metaValue;
}

auto metaOfResult(const JsonValue *result) -> const JsonValue *
{
  if (result == nullptr || !result->is_object() || !result->contains("_meta"))
  {
    return nullptr;
  }

  const JsonValue &metaValue = result->at("_meta");
  if (!metaValue.is_object())
  {
    return nullptr;
  }

  return &metaValue;
}

auto metaOfResult(JsonValue *result) -> JsonValue *
{
  if (result == nullptr || !result->is_object() || !result->contains("_meta"))
  {
    return nullptr;
  }

  JsonValue &metaValue = result->at("_meta");
  if (!metaValue.is_object())
  {
    return nullptr;
  }

  return &metaValue;
}

}  // namespace detail

auto isValidMetaKey(std::string_view key) noexcept -> bool
{
  if (key.empty())
  {
    return false;
  }

  const std::size_t slashPosition = key.rfind('/');
  if (slashPosition == std::string_view::npos)
  {
    return detail::isValidMetaName(key);
  }

  const std::string_view prefix = key.substr(0, slashPosition);
  if (prefix.empty())
  {
    return false;
  }

  std::size_t labelStart = 0;
  while (labelStart < prefix.size())
  {
    const std::size_t dotPosition = prefix.find('.', labelStart);
    const std::size_t labelEnd = (dotPosition == std::string_view::npos) ? prefix.size() : dotPosition;
    if (!detail::isValidLabel(prefix.substr(labelStart, labelEnd - labelStart)))
    {
      return false;
    }

    if (dotPosition == std::string_view::npos)
    {
      break;
    }

    labelStart = dotPosition + 1;
  }

  return detail::isValidMetaName(key.substr(slashPosition + 1));
}

auto mergeMeta(JsonValue &target, const JsonValue &additions) -> void
{
  detail::mergeMetaImpl(target, additions, kMaxMetaMergeDepth);
}

auto mergeMeta(JsonValue &target, JsonValue &&additions) -> void
{
  // Move the parameter into a named value; jsoncons values are refcounted,
  // so delegating through it costs no deep copy.
  const JsonValue additionsLocal = std::move(additions);
  detail::mergeMetaImpl(target, additionsLocal, kMaxMetaMergeDepth);
}

auto setMetaKey(JsonValue &meta, std::string_view key, JsonValue value) -> void
{
  detail::ensureMetaObject(meta, "meta");

  if (!meta.contains(key))
  {
    meta[key] = std::move(value);
    return;
  }

  if (meta.at(key).is_object() && value.is_object())
  {
    detail::mergeMetaImpl(meta.at(key), value, kMaxMetaMergeDepth);
  }
  // Conflicting non-object values: keep the existing meta value.
}

auto metaOf(const Request &request) -> const JsonValue *
{
  return detail::metaOfParams(request.params.has_value() ? &(*request.params) : nullptr);
}

auto metaOf(Request &request) -> JsonValue *
{
  return detail::metaOfParams(request.params.has_value() ? &(*request.params) : nullptr);
}

auto metaOf(const Notification &notification) -> const JsonValue *
{
  return detail::metaOfParams(notification.params.has_value() ? &(*notification.params) : nullptr);
}

auto metaOf(Notification &notification) -> JsonValue *
{
  return detail::metaOfParams(notification.params.has_value() ? &(*notification.params) : nullptr);
}

auto metaOf(const SuccessResponse &response) -> const JsonValue *
{
  return detail::metaOfResult(&response.result);
}

auto metaOf(SuccessResponse &response) -> JsonValue *
{
  return detail::metaOfResult(&response.result);
}

auto obtainMeta(Request &request) -> JsonValue &
{
  if (!request.params.has_value())
  {
    request.params = JsonValue::object();
  }

  if (!request.params->is_object())
  {
    throw std::invalid_argument("request params must be an object to attach _meta");
  }

  JsonValue &metaValue = (*request.params)["_meta"];
  if (!metaValue.is_object())
  {
    if (!metaValue.is_null())
    {
      throw std::invalid_argument("request _meta must be an object");
    }

    metaValue = JsonValue::object();
  }

  return metaValue;
}

auto obtainMeta(Notification &notification) -> JsonValue &
{
  if (!notification.params.has_value())
  {
    notification.params = JsonValue::object();
  }

  if (!notification.params->is_object())
  {
    throw std::invalid_argument("notification params must be an object to attach _meta");
  }

  JsonValue &metaValue = (*notification.params)["_meta"];
  if (!metaValue.is_object())
  {
    if (!metaValue.is_null())
    {
      throw std::invalid_argument("notification _meta must be an object");
    }

    metaValue = JsonValue::object();
  }

  return metaValue;
}

auto obtainMeta(SuccessResponse &response) -> JsonValue &
{
  if (!response.result.is_object())
  {
    throw std::invalid_argument("success result must be an object to attach _meta");
  }

  JsonValue &metaValue = response.result["_meta"];
  if (!metaValue.is_object())
  {
    if (!metaValue.is_null())
    {
      throw std::invalid_argument("success result _meta must be an object");
    }

    metaValue = JsonValue::object();
  }

  return metaValue;
}

auto isValidTraceParent(std::string_view value) noexcept -> bool
{
  if (value.size() != kTraceParentLength)
  {
    return false;
  }

  const std::string_view version = value.substr(0, kTraceParentVersionLength);
  const std::string_view traceId = value.substr(kTraceParentTraceIdStart, kTraceParentTraceIdLength);
  const std::string_view parentId = value.substr(kTraceParentParentIdStart, kTraceParentParentIdLength);
  const std::string_view flags = value.substr(kTraceParentFlagsStart, kTraceParentFlagsLength);

  if (value[kTraceParentVersionLength] != '-' || value[kTraceParentParentIdStart - 1] != '-' || value[kTraceParentFlagsStart - 1] != '-')
  {
    return false;
  }

  if (version == "ff")
  {
    return false;
  }

  const bool isLowerHexRun = std::all_of(version.begin(), version.end(), detail::isLowerHexDigit) && std::all_of(traceId.begin(), traceId.end(), detail::isLowerHexDigit)
    && std::all_of(parentId.begin(), parentId.end(), detail::isLowerHexDigit) && std::all_of(flags.begin(), flags.end(), detail::isLowerHexDigit);
  return isLowerHexRun && !detail::isAllZero(traceId) && !detail::isAllZero(parentId);
}

auto isValidTraceState(std::string_view value) noexcept -> bool
{
  if (value.empty())
  {
    return false;
  }

  std::size_t position = 0;
  std::size_t memberCount = 0;
  bool sawNonEmptyMember = false;
  while (position < value.size())
  {
    // REC ABNF: list = list-member 0*31( OWS "," OWS list-member );
    // list-member = (key "=" value) / OWS — wholly-whitespace members are tolerated.
    const std::size_t memberEnd = value.find(',', position);
    const std::string_view rawMember = (memberEnd == std::string_view::npos) ? value.substr(position) : value.substr(position, memberEnd - position);
    position = (memberEnd == std::string_view::npos) ? value.size() : memberEnd + 1;

    const std::size_t memberStart = rawMember.find_first_not_of(detail::kWhitespace);
    if (memberStart == std::string_view::npos)
    {
      continue;
    }

    ++memberCount;
    if (memberCount > kMaxTraceStateMembers)
    {
      return false;
    }

    sawNonEmptyMember = true;
    const std::size_t contentEnd = rawMember.find_last_not_of(detail::kWhitespace);
    if (!detail::isValidTraceStateMember(rawMember.substr(memberStart, contentEnd - memberStart + 1)))
    {
      return false;
    }
  }

  return sawNonEmptyMember;
}

auto isValidBaggage(std::string_view value) noexcept -> bool
{
  // CR ABNF: baggage-string = list-member 0*179( OWS "," OWS list-member ).
  // Unlike tracestate, baggage has no OWS-only member alternative: the
  // initial list-member is REQUIRED and every ',' must be followed by
  // another list-member, so empty or whitespace-only input and trailing
  // separators are invalid.
  std::size_t position = 0;
  std::size_t memberCount = 0;
  bool needMember = true;  // true at the start and after every ','.
  while (true)
  {
    position = detail::skipAsciiWhitespace(value, position);
    if (position >= value.size())
    {
      // End of input is only valid immediately after a completed member.
      return !needMember;
    }

    if (!needMember)
    {
      // Between members only a ',' may appear (after optional whitespace).
      if (value[position] != ',')
      {
        return false;
      }

      ++position;
      needMember = true;
      continue;
    }

    if (memberCount >= kMaxBaggageMembers)
    {
      return false;
    }

    ++memberCount;

    const std::optional<std::size_t> keyEnd = detail::parseBaggageKey(value, position);
    if (!keyEnd.has_value())
    {
      return false;
    }

    position = detail::skipAsciiWhitespace(value, *keyEnd);
    if (position >= value.size() || value[position] != '=')
    {
      return false;
    }

    position = detail::skipAsciiWhitespace(value, position + 1);
    position = detail::parseBaggageValue(value, position);

    const std::optional<std::size_t> afterProperties = detail::parseBaggageProperties(value, position);
    if (!afterProperties.has_value())
    {
      return false;
    }

    position = *afterProperties;
    needMember = false;
  }
}

auto extractTraceContext(const JsonValue &meta) -> TraceContext
{
  TraceContext context;
  if (!meta.is_object())
  {
    return context;
  }

  if (meta.contains(kTraceParentKey) && meta.at(kTraceParentKey).is_string())
  {
    context.traceparent = std::string(meta.at(kTraceParentKey).as_string_view());
  }

  if (meta.contains(kTraceStateKey) && meta.at(kTraceStateKey).is_string())
  {
    context.tracestate = std::string(meta.at(kTraceStateKey).as_string_view());
  }

  if (meta.contains(kBaggageKey) && meta.at(kBaggageKey).is_string())
  {
    context.baggage = std::string(meta.at(kBaggageKey).as_string_view());
  }

  return context;
}

auto setTraceParent(JsonValue &meta, std::string_view value) -> void
{
  detail::ensureMetaObject(meta, "meta");
  if (!isValidTraceParent(value))
  {
    throw std::invalid_argument("invalid traceparent: must match the W3C Trace Context format");
  }

  meta[std::string(kTraceParentKey)] = std::string(value);
}

auto setTraceState(JsonValue &meta, std::string_view value) -> void
{
  detail::ensureMetaObject(meta, "meta");
  if (!isValidTraceState(value))
  {
    throw std::invalid_argument("invalid tracestate: must match the W3C Trace Context format");
  }

  meta[std::string(kTraceStateKey)] = std::string(value);
}

auto setBaggage(JsonValue &meta, std::string_view value) -> void
{
  detail::ensureMetaObject(meta, "meta");
  if (!isValidBaggage(value))
  {
    throw std::invalid_argument("invalid baggage: must match the W3C Baggage format");
  }

  meta[std::string(kBaggageKey)] = std::string(value);
}

auto setTraceContext(JsonValue &meta, const TraceContext &context) -> void
{
  detail::ensureMetaObject(meta, "meta");
  if (context.traceparent.has_value())
  {
    setTraceParent(meta, *context.traceparent);
  }

  if (context.tracestate.has_value())
  {
    setTraceState(meta, *context.tracestate);
  }

  if (context.baggage.has_value())
  {
    setBaggage(meta, *context.baggage);
  }
}

auto clearTraceContext(JsonValue &meta) -> void
{
  detail::ensureMetaObject(meta, "meta");
  meta.erase(std::string(kTraceParentKey));
  meta.erase(std::string(kTraceStateKey));
  meta.erase(std::string(kBaggageKey));
}

}  // namespace mcp::jsonrpc::meta

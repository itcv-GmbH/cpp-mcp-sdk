#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/server_card/server_card_client.hpp"

#include <boost/asio/ip/address.hpp>
#include <jsoncons/json.hpp>
#include <jsoncons/json_error.hpp>
#include <jsoncons/json_options.hpp>

#include "auth/bounded_exchange.hpp"
#include "mcp/auth/discovery_header.hpp"
#include "mcp/auth/discovery_http_request.hpp"
#include "mcp/auth/discovery_http_response.hpp"
#include "mcp/auth/discovery_http_types.hpp"
#include "mcp/client/discover_result.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/parsed_absolute_url.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/ext/server_card/catalog_discovery_result.hpp"
#include "mcp/ext/server_card/input.hpp"
#include "mcp/ext/server_card/key_value_input.hpp"
#include "mcp/ext/server_card/reconciled_server_info.hpp"
#include "mcp/ext/server_card/remote.hpp"
#include "mcp/ext/server_card/remote_input_values.hpp"
#include "mcp/ext/server_card/resolved_remote.hpp"
#include "mcp/ext/server_card/retrieved_server_card.hpp"
#include "mcp/ext/server_card/server_card.hpp"
#include "mcp/ext/server_card/server_card_client_options.hpp"
#include "mcp/ext/server_card/server_card_error.hpp"
#include "mcp/ext/server_card/unresolved_catalog_entry.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_value_codec.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"

namespace mcp::ext::server_card
{

namespace
{

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

using Json = jsoncons::json;
using Clock = std::chrono::steady_clock;
using mcp::detail::ParsedAbsoluteUrl;

constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusNotModified = 304;
constexpr std::uint16_t kStatusMovedPermanently = 301;
constexpr std::uint16_t kStatusFound = 302;
constexpr std::uint16_t kStatusSeeOther = 303;
constexpr std::uint16_t kStatusTemporaryRedirect = 307;
constexpr std::uint16_t kStatusPermanentRedirect = 308;
constexpr std::int64_t kMaxAgeCapSeconds = 365LL * 24 * 60 * 60;
constexpr std::int64_t kDecimalBase = 10;
constexpr unsigned char kAsciiDelete = 0x7FU;
constexpr unsigned char kAsciiSpace = 0x20U;
constexpr std::size_t kMaxHostLabelLength = 63;
constexpr std::size_t kMaxHostNameLength = 253;
constexpr std::uint32_t kMaxPortNumber = 65535U;
constexpr unsigned int kHexNibbleShift = 4U;
constexpr unsigned int kHexNibbleMask = 0x0FU;
constexpr unsigned int kHexAlphaOffset = 10U;
constexpr std::size_t kIpv4OctetCount = 4;
constexpr std::size_t kIpv4MaxOctetDigits = 3;
constexpr std::uint32_t kIpv4MaxOctet = 255U;
constexpr std::size_t kPercentSequenceLength = 3;
constexpr std::size_t kPercentHexDigits = 2;
constexpr std::size_t kPlaceholderBracesLength = 2;
constexpr std::size_t kMinWholePlaceholderLength = 3;
constexpr std::string_view kSchemeSeparator = "://";

/// Hop-by-hop fields (RFC 9110 section 7.6.1: Connection and the fields it
/// names as requiring removal) and fields that frame or route the message
/// (Content-Length, Transfer-Encoding, Trailer, Host).
constexpr std::array<std::string_view, 9> kForbiddenHeaderNames = {
  "connection",
  "content-length",
  "host",
  "keep-alive",
  "proxy-connection",
  "te",
  "trailer",
  "transfer-encoding",
  "upgrade",
};

[[noreturn]] auto fail(ServerCardErrorCode code, std::string problem) -> void
{
  throw ServerCardError(code, {std::move(problem)});
}

auto isRedirect(std::uint16_t status) -> bool
{
  return status == kStatusMovedPermanently || status == kStatusFound || status == kStatusSeeOther || status == kStatusTemporaryRedirect || status == kStatusPermanentRedirect;
}

auto parseHttpUrl(std::string_view url) -> std::optional<ParsedAbsoluteUrl>
{
  std::optional<ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(url);
  if (!parsed.has_value() || (parsed->scheme != "http" && parsed->scheme != "https"))
  {
    return std::nullopt;
  }
  return parsed;
}

auto hostForUrl(const ParsedAbsoluteUrl &url) -> std::string
{
  return url.ipv6Literal ? "[" + url.host + "]" : url.host;
}

/// RFC 6454 origin: scheme, host and port (default port made explicit).
auto originOf(const ParsedAbsoluteUrl &url) -> std::string
{
  return url.scheme + "://" + hostForUrl(url) + ":" + std::to_string(url.port);
}

auto authorityOf(const ParsedAbsoluteUrl &url) -> std::string
{
  return url.scheme + "://" + hostForUrl(url) + (url.hasExplicitPort ? ":" + std::to_string(url.port) : std::string {});
}

auto resolveLocation(const ParsedAbsoluteUrl &current, std::string_view location) -> std::string
{
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(location);
  if (trimmed.find("://") != std::string_view::npos)
  {
    return std::string(trimmed);
  }
  if (trimmed.substr(0, 2) == "//")
  {
    return current.scheme + ":" + std::string(trimmed);
  }
  if (!trimmed.empty() && trimmed.front() == '/')
  {
    return authorityOf(current) + std::string(trimmed);
  }

  const std::size_t slash = current.path.rfind('/');
  const std::string directory = slash == std::string::npos ? "/" : current.path.substr(0, slash + 1);
  return authorityOf(current) + directory + std::string(trimmed);
}

auto headerValue(const std::vector<auth::DiscoveryHeader> &headers, std::string_view name) -> std::optional<std::string>
{
  for (const auth::DiscoveryHeader &header : headers)
  {
    if (mcp::detail::equalsIgnoreCaseAscii(header.name, name))
    {
      return header.value;
    }
  }
  return std::nullopt;
}

/// Combines every occurrence of a list-valued HTTP header (RFC 9110 section 5.3).
auto combinedHeaderValue(const std::vector<auth::DiscoveryHeader> &headers, std::string_view name) -> std::optional<std::string>
{
  std::optional<std::string> combined;
  for (const auth::DiscoveryHeader &header : headers)
  {
    if (!mcp::detail::equalsIgnoreCaseAscii(header.name, name))
    {
      continue;
    }
    if (!combined.has_value())
    {
      combined = header.value;
    }
    else
    {
      combined->push_back(',');
      combined->append(header.value);
    }
  }
  return combined;
}

auto containsControl(std::string_view text) -> bool
{
  return std::any_of(
    text.begin(), text.end(), [](char character) -> bool { return static_cast<unsigned char>(character) < kAsciiSpace || static_cast<unsigned char>(character) == kAsciiDelete; });
}

/// Freshness and storage rules from a Cache-Control header (RFC 9111).
struct CachePolicy
{
  bool store = true;
  bool alwaysRevalidate = false;
  std::optional<std::chrono::seconds> maxAge;
};

auto nextCacheDirective(std::string_view &remaining) -> std::string_view
{
  bool inQuotes = false;
  bool escaped = false;
  for (std::size_t index = 0; index < remaining.size(); ++index)
  {
    const char character = remaining[index];
    if (escaped)
    {
      escaped = false;
      continue;
    }
    if (inQuotes && character == '\\')
    {
      escaped = true;
      continue;
    }
    if (character == '"')
    {
      inQuotes = !inQuotes;
      continue;
    }
    if (!inQuotes && character == ',')
    {
      const std::string_view part = remaining.substr(0, index);
      remaining.remove_prefix(index + 1);
      return part;
    }
  }
  const std::string_view part = remaining;
  remaining = std::string_view {};
  return part;
}

auto parseCacheControl(const std::optional<std::string> &header) -> CachePolicy
{
  CachePolicy policy;
  if (!header.has_value())
  {
    return policy;
  }

  std::string_view remaining = *header;
  while (!remaining.empty())
  {
    const std::string directive = mcp::detail::toLowerAscii(mcp::detail::trimAsciiWhitespace(nextCacheDirective(remaining)));

    if (directive == "no-store")
    {
      policy.store = false;
    }
    else if (directive == "no-cache" || directive.rfind("no-cache=", 0) == 0)
    {
      policy.alwaysRevalidate = true;
    }
    else if (directive.rfind("max-age=", 0) == 0)
    {
      std::string_view digits = std::string_view(directive).substr(std::string_view("max-age=").size());
      if (digits.size() >= 2 && digits.front() == '"' && digits.back() == '"')
      {
        digits = digits.substr(1, digits.size() - 2);
      }
      if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char character) -> bool { return character >= '0' && character <= '9'; }))
      {
        continue;
      }

      std::int64_t seconds = 0;
      for (const char digit : digits)
      {
        seconds = (std::min)((seconds * kDecimalBase) + (digit - '0'), kMaxAgeCapSeconds);
      }
      policy.maxAge = std::chrono::seconds(seconds);
    }
  }
  return policy;
}

auto parseAgeSeconds(const std::optional<std::string> &header) -> std::chrono::seconds
{
  if (!header.has_value())
  {
    return std::chrono::seconds {0};
  }
  const std::string_view digits = mcp::detail::trimAsciiWhitespace(*header);
  if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char character) -> bool { return character >= '0' && character <= '9'; }))
  {
    return std::chrono::seconds {0};
  }

  std::int64_t seconds = 0;
  for (const char digit : digits)
  {
    seconds = (std::min)((seconds * kDecimalBase) + (digit - '0'), kMaxAgeCapSeconds);
  }
  return std::chrono::seconds {seconds};
}

/// RFC 9111 section 4.2.3: corrected_age_value = age_value + response_delay,
/// so freshness expires at requestTime + (maxAge - age_value).
auto freshUntil(const CachePolicy &policy, Clock::time_point requestTime, std::chrono::seconds age) -> Clock::time_point
{
  if (policy.alwaysRevalidate || !policy.maxAge.has_value() || *policy.maxAge <= age)
  {
    return requestTime;
  }
  return requestTime + (*policy.maxAge - age);
}

/// The system resolver's addresses of @p host, looked up for at most @p timeout (not positive:
/// no bound).
auto resolveHostWithSystemDns(std::string_view host, std::chrono::milliseconds timeout) -> std::vector<std::string>
{
  auth::detail::HostResolution resolution;
  resolution.timeout = timeout;
  try
  {
    return auth::detail::resolveHost(host, resolution);
  }
  catch (const std::exception &)
  {
    fail(ServerCardErrorCode::kHttpFailure, "could not resolve host " + std::string(host));
  }
}

/// Deadline of one retrieval (DiscoverySecurityPolicy::requestTimeout),
/// redirects included; std::nullopt for none: a zero timeout, or one too
/// large for the clock.
auto retrievalDeadline(std::chrono::milliseconds timeout) -> std::optional<Clock::time_point>
{
  const Clock::time_point start = Clock::now();
  if (timeout.count() <= 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - start))
  {
    return std::nullopt;
  }
  return start + timeout;
}

/// The deadline of the next request: the time left until @p deadline, or
/// @p configured when there is none. No request is sent once it has passed.
auto timeLeft(const std::optional<Clock::time_point> &deadline, std::chrono::milliseconds configured) -> std::chrono::milliseconds
{
  if (!deadline.has_value())
  {
    return configured;
  }
  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Clock::now());
  if (left.count() <= 0)
  {
    fail(ServerCardErrorCode::kHttpFailure, "request deadline exceeded");
  }
  return left;
}

auto defaultHttpFetcher(const auth::DiscoveryHttpRequest &request,
                        std::string_view host,
                        const auth::DiscoveryDnsResolver &dnsResolver,
                        const auth::DiscoverySecurityPolicy &policy) -> auth::DiscoveryHttpResponse
{
  transport::http::HttpClientOptions options;
  options.endpointUrl = request.url;
  options.tls.verifyPeer = true;
  options.requestTimeout = request.timeout;
  options.maxResponseBodyBytes = request.maxResponseBytes;
  options.dnsResolver = dnsResolver;
  const std::string requestHost(host);
  options.addressFilter = [requestHost, allowPrivate = policy.allowPrivateAndLocalAddresses, allowLoopback = policy.allowLoopbackHttp](std::string_view address) -> bool
  { return mcp::detail::isAllowedOutboundAddressText(address, requestHost, allowPrivate, allowLoopback); };

  transport::http::ServerRequest runtimeRequest;
  runtimeRequest.method = transport::http::ServerRequestMethod::kGet;
  runtimeRequest.path.clear();
  for (const auth::DiscoveryHeader &header : request.headers)
  {
    runtimeRequest.headers.push_back(transport::http::Header {header.name, header.value});
  }

  const transport::http::ServerResponse runtimeResponse = auth::detail::exchangeHttp(std::move(options), std::move(runtimeRequest));
  auth::DiscoveryHttpResponse response;
  response.statusCode = runtimeResponse.statusCode;
  response.body = runtimeResponse.body;
  for (const transport::http::Header &header : runtimeResponse.headers)
  {
    response.headers.push_back(auth::DiscoveryHeader {header.name, header.value});
  }
  return response;
}

auto isTemplateIdentifier(std::string_view name) -> bool
{
  if (name.empty())
  {
    return false;
  }
  const auto isLetter = [](char character) -> bool { return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_'; };
  return isLetter(name.front())
    && std::all_of(name.begin(), name.end(), [&isLetter](char character) -> bool { return isLetter(character) || (character >= '0' && character <= '9'); });
}

/// Replaces every `{identifier}` in @p text; other braces stay literal.
auto substitute(std::string_view text, const std::function<std::string(const std::string &)> &lookup) -> std::string
{
  std::string result;
  std::size_t position = 0;
  while (position < text.size())
  {
    const std::size_t open = text.find('{', position);
    const std::size_t close = open == std::string_view::npos ? std::string_view::npos : text.find('}', open);
    if (close == std::string_view::npos)
    {
      result.append(text.substr(position));
      break;
    }

    const std::string name(text.substr(open + 1, close - open - 1));
    result.append(text.substr(position, open - position));
    if (isTemplateIdentifier(name))
    {
      result.append(lookup(name));
    }
    else
    {
      result.append(text.substr(open, close - open + 1));
    }
    position = close + 1;
  }
  return result;
}

auto matchesFormat(std::string_view format, std::string_view value) -> bool
{
  if (format == "boolean")
  {
    return value == "true" || value == "false";
  }
  if (format == "number")
  {
    std::string_view rest = value;
    if (!rest.empty() && rest.front() == '-')
    {
      rest.remove_prefix(1);
    }
    const std::size_t dot = rest.find('.');
    const std::string_view integral = rest.substr(0, dot);
    const std::string_view fraction = dot == std::string_view::npos ? std::string_view {} : rest.substr(dot + 1);
    const auto allDigits = [](std::string_view part) -> bool
    { return std::all_of(part.begin(), part.end(), [](char character) -> bool { return character >= '0' && character <= '9'; }); };
    return !integral.empty() && allDigits(integral) && allDigits(fraction) && (dot == std::string_view::npos || !fraction.empty());
  }
  return true;
}

/// Checks a resolved input value; @p label names the input, never the value.
auto checkValue(const Input &input, const std::string &value, const std::string &label) -> void
{
  if (containsControl(value))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, label + ": value contains control characters");
  }
  if (input.choices.has_value() && std::find(input.choices->begin(), input.choices->end(), value) == input.choices->end())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, label + ": value is not one of the allowed choices");
  }
  if (input.format.has_value() && !matchesFormat(*input.format, value))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, label + ": value does not match format " + *input.format);
  }
}

/// A variable: pre-set `value` (not user-configurable), else the supplied
/// value, else `default`.
auto variableValue(const std::string &name,
                   const std::optional<std::map<std::string, Input>> &primary,
                   const std::optional<std::map<std::string, Input>> &fallback,
                   const std::map<std::string, std::string> &supplied) -> std::string
{
  const Input *definition = nullptr;
  for (const std::optional<std::map<std::string, Input>> *inputs : {&primary, &fallback})
  {
    if (definition == nullptr && inputs->has_value())
    {
      const auto found = (*inputs)->find(name);
      definition = found == (*inputs)->end() ? nullptr : &found->second;
    }
  }

  std::optional<std::string> value;
  if (definition != nullptr && definition->value.has_value())
  {
    value = definition->value;
  }
  else if (const auto found = supplied.find(name); found != supplied.end())
  {
    value = found->second;
  }
  else if (definition != nullptr && definition->defaultValue.has_value())
  {
    value = definition->defaultValue;
  }

  if (!value.has_value())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + name + ": no value supplied and no default");
  }

  checkValue(definition != nullptr ? *definition : Input {}, *value, "variable " + name);
  return *value;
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

auto isHostLabelChar(char character) -> bool
{
  return isAsciiAlnum(character) || character == '-';
}

/// RFC 1035 / RFC 1123 ASCII DNS host label (accepts punycode A-labels such as `xn--...`).
auto isValidHostLabel(std::string_view label) -> bool
{
  if (label.empty() || label.size() > kMaxHostLabelLength)
  {
    return false;
  }
  if (!isAsciiAlnum(label.front()) || !isAsciiAlnum(label.back()))
  {
    return false;
  }
  return std::all_of(label.begin(), label.end(), isHostLabelChar);
}

auto isAsciiHexDigit(char character) -> bool
{
  return isAsciiDigit(character) || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
}

auto hexDigitValue(char character) -> unsigned int
{
  if (character >= '0' && character <= '9')
  {
    return static_cast<unsigned int>(character - '0');
  }
  if (character >= 'a' && character <= 'f')
  {
    return kHexAlphaOffset + static_cast<unsigned int>(character - 'a');
  }
  return kHexAlphaOffset + static_cast<unsigned int>(character - 'A');
}

/// Strict canonical RFC 3986 IPv4 literal: four decimal octets 0..255 without
/// leading zeros (refuses inet_aton forms such as `127.1`, `0177.0.0.1`,
/// `2130706433` or `0x7f000001`).
auto isStrictDottedQuadIpv4(std::string_view host) -> bool
{
  std::size_t octetCount = 0;
  std::size_t start = 0;
  while (start <= host.size())
  {
    const std::size_t dot = host.find('.', start);
    const std::size_t end = dot == std::string_view::npos ? host.size() : dot;
    const std::string_view octet = host.substr(start, end - start);
    if (octet.empty() || octet.size() > kIpv4MaxOctetDigits || (octet.size() > 1 && octet.front() == '0') || octetCount == kIpv4OctetCount)
    {
      return false;
    }

    std::uint32_t value = 0;
    for (const char digit : octet)
    {
      if (!isAsciiDigit(digit))
      {
        return false;
      }
      value = (value * static_cast<std::uint32_t>(kDecimalBase)) + static_cast<std::uint32_t>(digit - '0');
    }
    if (value > kIpv4MaxOctet)
    {
      return false;
    }

    ++octetCount;
    if (dot == std::string_view::npos)
    {
      break;
    }
    start = dot + 1;
  }

  if (octetCount != kIpv4OctetCount)
  {
    return false;
  }
  boost::system::error_code parseError;
  (void)boost::asio::ip::make_address_v4(host, parseError);
  return !parseError;
}

/// Strictly a DNS host name: non-empty ASCII labels separated by dots (no scheme,
/// userinfo, port, path, query, fragment, brackets, escapes or trailing dot),
/// whose rightmost label starts with an ASCII letter so numeric/inet_aton IPv4
/// literals (decimal, octal, hex, short dotted forms) are refused.
auto isValidDomainName(std::string_view domain) -> bool
{
  if (domain.empty() || domain.size() > kMaxHostNameLength)
  {
    return false;
  }

  std::string_view lastLabel;
  std::size_t start = 0;
  while (start <= domain.size())
  {
    const std::size_t dot = domain.find('.', start);
    const std::size_t end = dot == std::string_view::npos ? domain.size() : dot;
    const std::string_view label = domain.substr(start, end - start);
    if (!isValidHostLabel(label))
    {
      return false;
    }
    lastLabel = label;
    if (dot == std::string_view::npos)
    {
      break;
    }
    start = dot + 1;
  }
  return !lastLabel.empty() && isAsciiAlpha(lastLabel.front());
}

/// RFC 3986 section 2.3 unreserved characters; every other byte is percent-encoded
/// when expanding path and query template variables so reserved delimiters
/// (`/`, `?`, `#`, `&`, `=`, `%`, spaces, braces, backslashes) cannot inject structure.
auto percentEncodeRfc3986(std::string_view value) -> std::string
{
  static constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(value.size());
  for (const char character : value)
  {
    if (isAsciiAlnum(character) || character == '-' || character == '.' || character == '_' || character == '~')
    {
      encoded.push_back(character);
    }
    else
    {
      const unsigned int byte = static_cast<unsigned char>(character);
      encoded.push_back('%');
      encoded.push_back(kHex[(byte >> kHexNibbleShift) & kHexNibbleMask]);
      encoded.push_back(kHex[byte & kHexNibbleMask]);
    }
  }
  return encoded;
}

/// Validates that a URL template contains no whitespace, control characters,
/// fragments, backslashes or malformed `{...}` placeholders.
auto validateUrlTemplateSyntax(std::string_view tmpl) -> void
{
  if (tmpl.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: template is empty");
  }

  for (const char character : tmpl)
  {
    const auto byte = static_cast<unsigned char>(character);
    if (byte <= kAsciiSpace || byte == kAsciiDelete)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: template contains whitespace or control characters");
    }
    if (character == '#')
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: fragments are not allowed");
    }
    if (character == '\\')
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: backslashes are not allowed");
    }
  }

  std::size_t position = 0;
  while (position < tmpl.size())
  {
    const std::size_t brace = tmpl.find_first_of("{}", position);
    if (brace == std::string_view::npos)
    {
      break;
    }
    if (tmpl[brace] == '}')
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: malformed template placeholder");
    }
    const std::size_t close = tmpl.find('}', brace + 1);
    const std::size_t nested = tmpl.find('{', brace + 1);
    if (close == std::string_view::npos || (nested != std::string_view::npos && nested < close))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: malformed template placeholder");
    }
    const std::string_view name = tmpl.substr(brace + 1, close - brace - 1);
    if (!isTemplateIdentifier(name))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: malformed template placeholder");
    }
    position = close + 1;
  }
}

using VariableLookup = std::function<std::string(const std::string &)>;

/// Expands validated `{identifier}` placeholders in @p component, transforming
/// each literal span with @p onLiteral and each variable with @p onVariable.
auto expandComponent(std::string_view component, const std::function<void(std::string_view)> &onLiteral, const std::function<void(const std::string &)> &onVariable) -> void
{
  std::size_t position = 0;
  while (position < component.size())
  {
    const std::size_t open = component.find('{', position);
    if (open == std::string_view::npos)
    {
      onLiteral(component.substr(position));
      break;
    }
    if (open > position)
    {
      onLiteral(component.substr(position, open - position));
    }
    const std::size_t close = component.find('}', open + 1);
    onVariable(std::string(component.substr(open + 1, close - open - 1)));
    position = close + 1;
  }
}

enum class PercentEncodingPolicy : std::uint8_t
{
  kQuery,
  kPath,
};

enum class LoopbackHttpPolicy : std::uint8_t
{
  kForbid,
  kAllow,
};

/// Validates that every `%` in a literal URI span is followed by two ASCII hex
/// digits within the same span (so variables cannot splice into `%XX`), and for
/// paths forbids encoded `/` (`%2f`) and `\` (`%5c`).
auto validateLiteralPercentEncoding(std::string_view literal, PercentEncodingPolicy policy) -> void
{
  for (std::size_t index = 0; index < literal.size(); ++index)
  {
    if (literal[index] != '%')
    {
      continue;
    }
    if (index + kPercentSequenceLength > literal.size() || !isAsciiHexDigit(literal[index + 1]) || !isAsciiHexDigit(literal[index + kPercentHexDigits]))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: invalid percent-encoding in template");
    }
    if (policy == PercentEncodingPolicy::kPath)
    {
      const unsigned int decoded = (hexDigitValue(literal[index + 1]) << kHexNibbleShift) | hexDigitValue(literal[index + kPercentHexDigits]);
      if (decoded == static_cast<unsigned int>('/') || decoded == static_cast<unsigned int>('\\'))
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "url: encoded path separator is not allowed");
      }
    }
    index += kPercentHexDigits;
  }
}

/// True when @p segment is `.` or `..` after decoding RFC 3986 `%2e`/`%2E`
/// (unreserved characters equivalent to `.` under RFC 3986 section 6.2.2.2).
auto isDotPathSegment(std::string_view segment) -> bool
{
  std::string normalized;
  normalized.reserve(segment.size());
  for (std::size_t index = 0; index < segment.size(); ++index)
  {
    if (segment[index] == '%' && index + kPercentSequenceLength <= segment.size() && segment[index + 1] == '2'
        && (segment[index + kPercentHexDigits] == 'e' || segment[index + kPercentHexDigits] == 'E'))
    {
      normalized.push_back('.');
      index += kPercentHexDigits;
    }
    else
    {
      normalized.push_back(segment[index]);
    }
  }
  return normalized == "." || normalized == "..";
}

auto expandSingleHostLabel(std::string_view labelTemplate, const VariableLookup &lookup) -> std::string
{
  if (labelTemplate.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: host contains an empty label");
  }

  std::string expandedLabel;
  expandComponent(
    labelTemplate,
    [&expandedLabel](std::string_view literal) -> void
    {
      if (!std::all_of(literal.begin(), literal.end(), isHostLabelChar))
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "url: host template contains invalid characters");
      }
      expandedLabel.append(literal);
    },
    [&expandedLabel, &lookup](const std::string &name) -> void
    {
      const std::string value = lookup(name);
      if (value.empty() || !std::all_of(value.begin(), value.end(), isHostLabelChar))
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "variable " + name + ": value is not a valid host label");
      }
      expandedLabel.append(value);
    });

  if (!isValidHostLabel(expandedLabel))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded host label is invalid");
  }
  return expandedLabel;
}

/// Expands a host template. A variable-free literal accepts a DNS host name or
/// a canonical dotted-quad IPv4 literal. A whole-host placeholder (`{host}`)
/// accepts a multi-label DNS name; any variable inside or adjacent to literal
/// labels stays a single DNS label. Trailing dots and numeric/inet_aton hosts
/// are refused.
auto expandHostTemplate(std::string_view hostTemplate, const VariableLookup &lookup) -> std::string
{
  if (hostTemplate.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: host is empty");
  }

  if (hostTemplate.find_first_of("{}") == std::string_view::npos)
  {
    if (isStrictDottedQuadIpv4(hostTemplate) || isValidDomainName(hostTemplate))
    {
      return std::string(hostTemplate);
    }
    fail(ServerCardErrorCode::kUnresolvedInput, "url: host is not a valid domain name or IPv4 literal");
  }

  // Whole-host placeholder (`{host}`): may supply a multi-label DNS name.
  if (hostTemplate.size() >= kMinWholePlaceholderLength && hostTemplate.front() == '{' && hostTemplate.find('}') == hostTemplate.size() - 1)
  {
    const std::string name(hostTemplate.substr(1, hostTemplate.size() - kPlaceholderBracesLength));
    const std::string value = lookup(name);
    if (!isValidDomainName(value))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "variable " + name + ": value is not a valid domain name");
    }
    return value;
  }

  std::string expandedHost;
  std::size_t start = 0;
  while (start <= hostTemplate.size())
  {
    const std::size_t dot = hostTemplate.find('.', start);
    const std::size_t end = dot == std::string_view::npos ? hostTemplate.size() : dot;
    const std::string expandedLabel = expandSingleHostLabel(hostTemplate.substr(start, end - start), lookup);
    if (!expandedHost.empty())
    {
      expandedHost.push_back('.');
    }
    expandedHost.append(expandedLabel);

    if (dot == std::string_view::npos)
    {
      break;
    }
    start = dot + 1;
  }

  if (!isValidDomainName(expandedHost))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded host is not a valid domain name");
  }
  return expandedHost;
}

auto expandPortTemplate(std::string_view portTemplate, const VariableLookup &lookup) -> std::pair<std::string, std::uint16_t>
{
  if (portTemplate.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: port is empty");
  }

  std::string portText;
  expandComponent(
    portTemplate,
    [&portText](std::string_view literal) -> void
    {
      if (!std::all_of(literal.begin(), literal.end(), isAsciiDigit))
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "url: port template is not numeric");
      }
      portText.append(literal);
    },
    [&portText, &lookup](const std::string &name) -> void
    {
      const std::string value = lookup(name);
      if (value.empty() || !std::all_of(value.begin(), value.end(), isAsciiDigit))
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "variable " + name + ": value is not a valid port");
      }
      portText.append(value);
    });

  if (portText.empty() || portText.front() == '0')
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded port is invalid");
  }

  std::uint32_t portNumber = 0;
  for (const char digit : portText)
  {
    portNumber = (portNumber * static_cast<std::uint32_t>(kDecimalBase)) + static_cast<std::uint32_t>(digit - '0');
    if (portNumber > kMaxPortNumber)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded port is out of range");
    }
  }
  return {std::move(portText), static_cast<std::uint16_t>(portNumber)};
}

auto expandPathTemplate(std::string_view pathTemplate, const VariableLookup &lookup) -> std::string
{
  if (pathTemplate.empty())
  {
    return {};
  }

  std::string expandedPath;
  std::size_t start = 0;
  while (start <= pathTemplate.size())
  {
    const std::size_t slash = pathTemplate.find('/', start);
    const std::size_t end = slash == std::string_view::npos ? pathTemplate.size() : slash;
    const std::string_view segment = pathTemplate.substr(start, end - start);

    std::string expandedSegment;
    expandComponent(
      segment,
      [&expandedSegment](std::string_view literal) -> void
      {
        validateLiteralPercentEncoding(literal, PercentEncodingPolicy::kPath);
        expandedSegment.append(literal);
      },
      [&expandedSegment, &lookup](const std::string &name) -> void { expandedSegment.append(percentEncodeRfc3986(lookup(name))); });

    if (!segment.empty() && expandedSegment.empty())
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: path segment cannot expand to empty");
    }
    if (isDotPathSegment(expandedSegment))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: path segment cannot be a dot segment");
    }
    expandedPath.append(expandedSegment);

    if (slash == std::string_view::npos)
    {
      break;
    }
    expandedPath.push_back('/');
    start = slash + 1;
  }
  return expandedPath;
}

auto expandQueryTemplate(std::string_view queryTemplate, const VariableLookup &lookup) -> std::string
{
  std::string expandedQuery;
  expandComponent(
    queryTemplate,
    [&expandedQuery](std::string_view literal) -> void
    {
      validateLiteralPercentEncoding(literal, PercentEncodingPolicy::kQuery);
      expandedQuery.append(literal);
    },
    [&expandedQuery, &lookup](const std::string &name) -> void { expandedQuery.append(percentEncodeRfc3986(lookup(name))); });
  return expandedQuery;
}

struct ResolvedUrl
{
  std::string url;
  ParsedAbsoluteUrl parsed;
};

auto validateBasePath(std::string_view basePath, const std::string &varName) -> void
{
  if (basePath.empty())
  {
    return;
  }

  std::size_t start = 0;
  while (start <= basePath.size())
  {
    const std::size_t slash = basePath.find('/', start);
    const std::size_t end = slash == std::string_view::npos ? basePath.size() : slash;
    const std::string_view segment = basePath.substr(start, end - start);
    if (start > 0 && slash != std::string_view::npos && segment.empty())
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL path contains an empty segment");
    }
    validateLiteralPercentEncoding(segment, PercentEncodingPolicy::kPath);
    if (isDotPathSegment(segment))
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL path cannot contain dot segments");
    }
    if (slash == std::string_view::npos)
    {
      break;
    }
    start = slash + 1;
  }
}

/// Expands a template starting with `{baseUrl}` (followed only by EOF, `/` or `?`).
/// The base value must parse as an https origin (or loopback http when opted in)
/// with an optional clean path prefix, no userinfo, fragment, backslash or dot segments.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto resolveLeadingVariableUrl(std::string_view tmpl, const VariableLookup &lookup, LoopbackHttpPolicy loopbackPolicy) -> ResolvedUrl
{
  const std::size_t close = tmpl.find('}');
  const std::string varName(tmpl.substr(1, close - 1));
  const std::string_view suffix = tmpl.substr(close + 1);
  if (!suffix.empty() && suffix.front() != '/' && suffix.front() != '?')
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: leading template variable must be followed by /, ? or end of URL");
  }

  const std::string baseValue = lookup(varName);
  if (baseValue.empty() || baseValue.find_first_of("#{}\\") != std::string::npos)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": value is not a valid base URL");
  }

  const std::optional<ParsedAbsoluteUrl> baseParsed = parseHttpUrl(baseValue);
  if (!baseParsed.has_value())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": value is not a valid http(s) URL");
  }

  const bool schemeAllowed =
    baseParsed->scheme == "https" || (loopbackPolicy == LoopbackHttpPolicy::kAllow && baseParsed->scheme == "http" && mcp::detail::isLoopbackHost(baseParsed->host));
  if (!schemeAllowed)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL must use https");
  }

  if (baseParsed->ipv6Literal)
  {
    boost::system::error_code ipv6Error;
    (void)boost::asio::ip::make_address_v6(baseParsed->host, ipv6Error);
    if (ipv6Error)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL has an invalid IPv6 host");
    }
  }
  else if (!isStrictDottedQuadIpv4(baseParsed->host) && !isValidDomainName(baseParsed->host))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL host is not a valid domain name or IPv4 literal");
  }

  const std::size_t schemeSep = baseValue.find(kSchemeSeparator);
  const std::string_view afterScheme = std::string_view(baseValue).substr(schemeSep + kSchemeSeparator.size());
  const std::size_t baseSuffixStart = afterScheme.find_first_of("/?");
  std::string_view rawBasePath;
  std::string_view rawBaseQuery;
  bool baseHasQuery = false;
  if (baseSuffixStart != std::string_view::npos)
  {
    if (afterScheme[baseSuffixStart] == '/')
    {
      const std::size_t queryPos = afterScheme.find('?', baseSuffixStart);
      rawBasePath = queryPos == std::string_view::npos ? afterScheme.substr(baseSuffixStart) : afterScheme.substr(baseSuffixStart, queryPos - baseSuffixStart);
      if (queryPos != std::string_view::npos)
      {
        baseHasQuery = true;
        rawBaseQuery = afterScheme.substr(queryPos + 1);
      }
    }
    else
    {
      baseHasQuery = true;
      rawBaseQuery = afterScheme.substr(baseSuffixStart + 1);
    }
  }

  if (baseHasQuery && !suffix.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "variable " + varName + ": base URL cannot contain a query when a suffix follows");
  }
  validateBasePath(rawBasePath, varName);
  if (baseHasQuery)
  {
    validateLiteralPercentEncoding(rawBaseQuery, PercentEncodingPolicy::kQuery);
  }

  std::string_view pathTemplate;
  bool suffixHasQuery = false;
  std::string_view queryTemplate;
  if (!suffix.empty())
  {
    if (suffix.front() == '/')
    {
      const std::size_t queryPos = suffix.find('?');
      pathTemplate = queryPos == std::string_view::npos ? suffix : suffix.substr(0, queryPos);
      if (queryPos != std::string_view::npos)
      {
        suffixHasQuery = true;
        queryTemplate = suffix.substr(queryPos + 1);
      }
    }
    else
    {
      suffixHasQuery = true;
      queryTemplate = suffix.substr(1);
    }
  }

  const std::string expandedPath = expandPathTemplate(pathTemplate, lookup);
  const std::string expandedQuery = suffixHasQuery ? expandQueryTemplate(queryTemplate, lookup) : std::string {};

  std::string combinedPath(rawBasePath);
  if (!expandedPath.empty())
  {
    if (!combinedPath.empty() && combinedPath.back() == '/')
    {
      combinedPath.pop_back();
    }
    combinedPath.append(expandedPath);
  }

  std::string url = authorityOf(*baseParsed) + combinedPath;
  if (suffixHasQuery)
  {
    url.push_back('?');
    url.append(expandedQuery);
  }
  else if (baseHasQuery)
  {
    url.push_back('?');
    url.append(rawBaseQuery);
  }

  if (url.find_first_of("#{}\\") != std::string::npos)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded URL contains disallowed characters");
  }

  std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(url);
  if (!parsed.has_value() || parsed->scheme != baseParsed->scheme || parsed->ipv6Literal != baseParsed->ipv6Literal || parsed->host != baseParsed->host
      || parsed->hasExplicitPort != baseParsed->hasExplicitPort || parsed->port != baseParsed->port)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded URL does not match base URL origin");
  }

  return ResolvedUrl {std::move(url), std::move(*parsed)};
}

/// Parses the URL template into URI components first, expands each variable
/// according to its component rules, and verifies the parsed result matches
/// the template's scheme and authority shape.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto resolveRemoteUrlParsed(const Remote &remote, const std::map<std::string, std::string> &variables, LoopbackHttpPolicy loopbackPolicy) -> ResolvedUrl
{
  const std::string_view tmpl = remote.url;
  validateUrlTemplateSyntax(tmpl);

  const VariableLookup lookup = [&](const std::string &name) -> std::string { return variableValue(name, remote.variables, std::nullopt, variables); };
  if (tmpl.front() == '{')
  {
    return resolveLeadingVariableUrl(tmpl, lookup, loopbackPolicy);
  }

  const std::size_t schemeEnd = tmpl.find(kSchemeSeparator);
  if (schemeEnd == std::string_view::npos || schemeEnd == 0)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: template must have an explicit http:// or https:// scheme");
  }

  const std::string expectedScheme = mcp::detail::toLowerAscii(tmpl.substr(0, schemeEnd));
  if (expectedScheme != "http" && expectedScheme != "https")
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: template scheme must be literal http or https");
  }
  const std::string_view remainder = tmpl.substr(schemeEnd + kSchemeSeparator.size());
  const std::size_t authorityEnd = remainder.find_first_of("/?");
  const std::string_view authorityTemplate = authorityEnd == std::string_view::npos ? remainder : remainder.substr(0, authorityEnd);
  if (authorityTemplate.empty())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: authority is empty");
  }
  if (authorityTemplate.find('@') != std::string_view::npos)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: user information is not allowed");
  }

  std::string_view pathTemplate;
  bool hasQuery = false;
  std::string_view queryTemplate;
  if (authorityEnd != std::string_view::npos)
  {
    if (remainder[authorityEnd] == '/')
    {
      const std::size_t queryPos = remainder.find('?', authorityEnd);
      pathTemplate = queryPos == std::string_view::npos ? remainder.substr(authorityEnd) : remainder.substr(authorityEnd, queryPos - authorityEnd);
      if (queryPos != std::string_view::npos)
      {
        hasQuery = true;
        queryTemplate = remainder.substr(queryPos + 1);
      }
    }
    else
    {
      hasQuery = true;
      queryTemplate = remainder.substr(authorityEnd + 1);
    }
  }
  bool isIpv6 = false;
  std::string expandedHostForUrl;
  std::string expectedLowerHost;
  std::optional<std::string_view> portTemplate;

  if (authorityTemplate.front() == '[')
  {
    const std::size_t closeBracket = authorityTemplate.find(']');
    if (closeBracket == std::string_view::npos || closeBracket <= 1)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: invalid IPv6 host literal");
    }
    const std::string_view ipv6Literal = authorityTemplate.substr(1, closeBracket - 1);
    if (ipv6Literal.find_first_of("{}") != std::string_view::npos)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: template variables are not allowed inside an IPv6 literal");
    }
    boost::system::error_code ipv6Error;
    (void)boost::asio::ip::make_address_v6(ipv6Literal, ipv6Error);
    if (ipv6Error)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: invalid IPv6 host literal");
    }
    if (closeBracket + 1 < authorityTemplate.size())
    {
      if (authorityTemplate[closeBracket + 1] != ':')
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "url: invalid authority after IPv6 literal");
      }
      portTemplate = authorityTemplate.substr(closeBracket + 2);
    }
    isIpv6 = true;
    expandedHostForUrl = "[" + std::string(ipv6Literal) + "]";
    expectedLowerHost = mcp::detail::toLowerAscii(ipv6Literal);
  }
  else
  {
    if (authorityTemplate.find_first_of("[]") != std::string_view::npos)
    {
      fail(ServerCardErrorCode::kUnresolvedInput, "url: unexpected brackets in host");
    }
    const std::size_t colonPos = authorityTemplate.find(':');
    std::string_view hostTemplate = authorityTemplate;
    if (colonPos != std::string_view::npos)
    {
      if (authorityTemplate.find(':', colonPos + 1) != std::string_view::npos)
      {
        fail(ServerCardErrorCode::kUnresolvedInput, "url: multiple colons in authority");
      }
      hostTemplate = authorityTemplate.substr(0, colonPos);
      portTemplate = authorityTemplate.substr(colonPos + 1);
    }
    expandedHostForUrl = expandHostTemplate(hostTemplate, lookup);
    expectedLowerHost = mcp::detail::toLowerAscii(expandedHostForUrl);
  }

  std::optional<std::pair<std::string, std::uint16_t>> expandedPort;
  if (portTemplate.has_value())
  {
    expandedPort = expandPortTemplate(*portTemplate, lookup);
  }

  const std::string expandedPath = expandPathTemplate(pathTemplate, lookup);
  const std::string expandedQuery = hasQuery ? expandQueryTemplate(queryTemplate, lookup) : std::string {};

  std::string url = expectedScheme + std::string(kSchemeSeparator) + expandedHostForUrl;
  if (expandedPort.has_value())
  {
    url.push_back(':');
    url.append(expandedPort->first);
  }
  url.append(expandedPath);
  if (hasQuery)
  {
    url.push_back('?');
    url.append(expandedQuery);
  }

  if (url.find_first_of("#{}\\") != std::string::npos)
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded URL contains disallowed characters");
  }

  std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(url);
  if (!parsed.has_value() || parsed->scheme != expectedScheme || parsed->ipv6Literal != isIpv6 || parsed->host != expectedLowerHost
      || parsed->hasExplicitPort != expandedPort.has_value() || (expandedPort.has_value() && parsed->port != expandedPort->second))
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: expanded URL does not match template structure");
  }

  return ResolvedUrl {std::move(url), std::move(*parsed)};
}

auto suppliedHeader(const std::map<std::string, std::string> &headers, std::string_view name) -> std::optional<std::string>
{
  for (const auto &[headerName, value] : headers)
  {
    if (mcp::detail::equalsIgnoreCaseAscii(headerName, name))
    {
      return value;
    }
  }
  return std::nullopt;
}

auto parseMajorVersion(std::string_view specVersion) -> std::optional<std::string_view>
{
  const std::size_t dot = specVersion.find('.');
  if (dot == std::string_view::npos || dot == 0 || dot + 1 == specVersion.size())
  {
    return std::nullopt;
  }
  const auto digits = [](std::string_view part) -> bool
  { return std::all_of(part.begin(), part.end(), [](char character) -> bool { return character >= '0' && character <= '9'; }); };
  if (!digits(specVersion.substr(0, dot)) || !digits(specVersion.substr(dot + 1)))
  {
    return std::nullopt;
  }
  return specVersion.substr(0, dot);
}

/// A card names the headers a client sends. Refuses names outside the RFC
/// 9110 field-name grammar (never echoed: they may hold CR or LF), hop-by-hop
/// fields and fields that frame or route the message; the client's HTTP
/// stack owns those.
auto checkHeaderName(const std::string &name, std::size_t index) -> void
{
  if (!transport::http::isAsciiToken(name))
  {
    fail(ServerCardErrorCode::kInvalidDocument, "headers[" + std::to_string(index) + "]: name is not an HTTP field name (RFC 9110 token)");
  }

  const std::string lowered = mcp::detail::toLowerAscii(name);
  if (std::find(kForbiddenHeaderNames.begin(), kForbiddenHeaderNames.end(), lowered) != kForbiddenHeaderNames.end())
  {
    fail(ServerCardErrorCode::kInvalidDocument, "header " + name + ": a hop-by-hop or message-framing field cannot be set by a card");
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)

}  // namespace

// ---------------------------------------------------------------------------
// resolveRemote / reconcileWithDiscover
// ---------------------------------------------------------------------------

auto resolveRemote(const Remote &remote, const RemoteInputValues &values) -> ResolvedRemote
{
  ResolvedRemote resolved;
  resolved.type = remote.type;
  const LoopbackHttpPolicy loopbackPolicy = values.allowLoopbackHttp ? LoopbackHttpPolicy::kAllow : LoopbackHttpPolicy::kForbid;
  resolved.url = resolveRemoteUrlParsed(remote, values.variables, loopbackPolicy).url;
  resolved.supportedProtocolVersions = remote.supportedProtocolVersions;

  if (!remote.headers.has_value())
  {
    return resolved;
  }

  for (std::size_t index = 0; index < remote.headers->size(); ++index)
  {
    const KeyValueInput &header = (*remote.headers)[index];
    checkHeaderName(header.name, index);
    const std::string label = "header " + header.name;
    std::optional<std::string> value;
    if (header.value.has_value())
    {
      value = substitute(*header.value, [&](const std::string &name) -> std::string { return variableValue(name, header.variables, remote.variables, values.variables); });
    }
    else if (std::optional<std::string> supplied = suppliedHeader(values.headers, header.name); supplied.has_value())
    {
      value = std::move(supplied);
    }
    else if (header.defaultValue.has_value())
    {
      value = header.defaultValue;
    }

    if (!value.has_value())
    {
      if (header.isRequired == true)
      {
        fail(ServerCardErrorCode::kUnresolvedInput, label + ": required but no value supplied");
      }
      continue;
    }

    checkValue(header, *value, label);
    resolved.headers.push_back(transport::http::Header {header.name, std::move(*value)});
  }

  return resolved;
}

auto reconcileWithDiscover(const ServerCard &card, const client::DiscoverResult &discover) -> ReconciledServerInfo
{
  ReconciledServerInfo info;
  const lifecycle::session::Implementation identity = discover.serverInfo.value_or(lifecycle::session::Implementation(card.name(), card.version()));
  info.name = identity.name();
  info.version = identity.version();
  info.title = identity.title().has_value() ? identity.title() : card.title();
  info.description = identity.description().has_value() ? identity.description() : std::optional<std::string>(card.description());
  info.supportedProtocolVersions = discover.supportedVersions;
  info.discrepancies = card.contradictions(identity, discover.supportedVersions);
  return info;
}

// ---------------------------------------------------------------------------
// RetrievedServerCard
// ---------------------------------------------------------------------------

RetrievedServerCard::RetrievedServerCard(ServerCard card)
  : card_(std::move(card))
{
}

auto RetrievedServerCard::card() const noexcept -> const ServerCard &
{
  return card_;
}

auto RetrievedServerCard::urlChain() const noexcept -> const std::vector<std::string> &
{
  return urlChain_;
}

auto RetrievedServerCard::retrievedFrom() const -> std::optional<std::string>
{
  if (urlChain_.empty())
  {
    return std::nullopt;
  }
  return urlChain_.back();
}

auto RetrievedServerCard::fromInlineCatalogEntry() const noexcept -> bool
{
  return inlineCatalogEntry_;
}

auto RetrievedServerCard::catalogUrl() const noexcept -> const std::optional<std::string> &
{
  return catalogUrl_;
}

auto RetrievedServerCard::catalogEntryIdentifier() const noexcept -> const std::optional<std::string> &
{
  return catalogEntryIdentifier_;
}

auto RetrievedServerCard::etag() const noexcept -> const std::optional<std::string> &
{
  return etag_;
}

auto RetrievedServerCard::extensionsInfoTrust(std::size_t remoteIndex, const RemoteInputValues &values) const -> ExtensionsInfoTrust
{
  const Remote &remote = card_.remotes().at(remoteIndex);

  // docs/discovery.md: trusted only when "retrieved over HTTPS from the same
  // origin as that remote's url (after variable substitution), without
  // following a redirect to another origin", and never from an inline entry.
  if (inlineCatalogEntry_ || urlChain_.empty())
  {
    return ExtensionsInfoTrust::kInlineCatalogEntry;
  }

  std::vector<std::string> origins;
  for (const std::string &url : urlChain_)
  {
    const std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(url);
    if (!parsed.has_value() || parsed->scheme != "https")
    {
      return ExtensionsInfoTrust::kNotHttps;
    }
    origins.push_back(originOf(*parsed));
  }

  if (std::adjacent_find(origins.begin(), origins.end(), std::not_equal_to<>()) != origins.end())
  {
    return ExtensionsInfoTrust::kCrossOriginRedirect;
  }

  const LoopbackHttpPolicy loopbackPolicy = values.allowLoopbackHttp ? LoopbackHttpPolicy::kAllow : LoopbackHttpPolicy::kForbid;
  const ResolvedUrl resolved = resolveRemoteUrlParsed(remote, values.variables, loopbackPolicy);
  if (originOf(resolved.parsed) != origins.back())
  {
    return ExtensionsInfoTrust::kDifferentOrigin;
  }

  return ExtensionsInfoTrust::kTrusted;
}

auto RetrievedServerCard::trustedExtensionsInfo(std::size_t remoteIndex, const RemoteInputValues &values) const -> std::optional<std::map<std::string, jsoncons::json>>
{
  if (extensionsInfoTrust(remoteIndex, values) != ExtensionsInfoTrust::kTrusted)
  {
    return std::nullopt;
  }
  return card_.remotes()[remoteIndex].extensionsInfo.value_or(std::map<std::string, jsoncons::json> {});
}

// ---------------------------------------------------------------------------
// ServerCardClient
// ---------------------------------------------------------------------------

struct ServerCardClient::Impl
{
  struct CacheEntry
  {
    RetrievedServerCard card;
    CachePolicy policy;
    Clock::time_point freshUntil;
    /// Value of `useCounter` when the card was last stored or returned.
    std::uint64_t lastUse = 0;
    /// Monotonic id updated on every store or 304 freshening so an unlocked
    /// revalidation can verify the cache still holds the entry it revalidated.
    std::uint64_t generation = 0;
  };

  struct Exchange
  {
    auth::DiscoveryHttpResponse response;
    std::vector<std::string> urlChain;
  };

  explicit Impl(ServerCardClientOptions optionsIn)
    : options(std::move(optionsIn))
  {
  }

  ServerCardClientOptions options;
  std::mutex mutex;
  std::map<std::string, CacheEntry> cache;
  std::uint64_t useCounter = 0;
  std::uint64_t nextGeneration = 0;

  [[nodiscard]] auto now() const -> Clock::time_point { return options.clock ? options.clock() : Clock::now(); }

  /// Stores @p entry for @p url (the caller holds `mutex`), evicting the
  /// least recently used cards so that at most `maxCachedCards` remain.
  auto storeLocked(const std::string &url, CacheEntry entry) -> void
  {
    if (options.maxCachedCards == 0)
    {
      cache.erase(url);
      return;
    }

    if (cache.find(url) == cache.end())
    {
      while (cache.size() >= options.maxCachedCards)
      {
        cache.erase(std::min_element(cache.begin(),
                                     cache.end(),
                                     [](const std::pair<const std::string, CacheEntry> &left, const std::pair<const std::string, CacheEntry> &right) -> bool
                                     { return left.second.lastUse < right.second.lastUse; }));
      }
    }
    entry.lastUse = ++useCounter;
    entry.generation = ++nextGeneration;
    cache.insert_or_assign(url, std::move(entry));
  }

  /// The policy of a retrieval the caller started at @p topLevelUrl (the card
  /// or AI Catalog URL), starting from @p base: the loopback opt-in holds only
  /// when that URL is itself loopback, so a remote catalog cannot send
  /// requests to local ports (as authorization discovery narrows it to a
  /// loopback MCP endpoint).
  [[nodiscard]] static auto policyFor(const auth::DiscoverySecurityPolicy &base, std::string_view topLevelUrl) -> auth::DiscoverySecurityPolicy
  {
    auth::DiscoverySecurityPolicy policy = base;
    const std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(topLevelUrl);
    policy.allowLoopbackHttp = policy.allowLoopbackHttp && parsed.has_value() && mcp::detail::isLoopbackHost(parsed->host);
    return policy;
  }

  /// `requireHttps` admits plain `http` only to a loopback host, and only
  /// when `allowLoopbackHttp` opts in.
  [[nodiscard]] static auto schemeAllowed(const ParsedAbsoluteUrl &url, const auth::DiscoverySecurityPolicy &policy) -> bool
  {
    return !policy.requireHttps || url.scheme == "https" || (policy.allowLoopbackHttp && url.scheme == "http" && mcp::detail::isLoopbackHost(url.host));
  }

  /// The host checks that need no DNS: localhost names and address literals.
  /// True when @p url names a host that still has to be resolved.
  [[nodiscard]] static auto checkHostWithoutDns(const ParsedAbsoluteUrl &url, const auth::DiscoverySecurityPolicy &policy) -> bool
  {
    // `allowLoopbackHttp` exempts exactly the loopback hosts from the
    // private-address block (auth::DiscoverySecurityPolicy).
    if (policy.allowPrivateAndLocalAddresses || (policy.allowLoopbackHttp && mcp::detail::isLoopbackHost(url.host)))
    {
      return false;
    }

    if (mcp::detail::isLocalhostHostName(url.host))
    {
      fail(ServerCardErrorCode::kSecurityPolicy, "host resolves to localhost");
    }

    boost::system::error_code literalError;
    const boost::asio::ip::address literal = boost::asio::ip::make_address(url.host, literalError);
    if (literalError)
    {
      return true;
    }
    if (mcp::detail::isBlockedAddress(literal))
    {
      fail(ServerCardErrorCode::kSecurityPolicy, "URL points at a private or local address");
    }
    return false;
  }

  /// The DNS check of @p url's host; the system lookup ends after @p timeout (not positive: none).
  auto checkHost(const ParsedAbsoluteUrl &url, const auth::DiscoverySecurityPolicy &policy, std::chrono::milliseconds timeout) const -> void
  {
    if (!checkHostWithoutDns(url, policy))
    {
      return;
    }

    const std::vector<std::string> addresses = options.dnsResolver ? options.dnsResolver(url.host) : resolveHostWithSystemDns(url.host, timeout);
    if (addresses.empty())
    {
      fail(ServerCardErrorCode::kHttpFailure, "host " + url.host + " resolved to no address");
    }

    for (const std::string &text : addresses)
    {
      boost::system::error_code addressError;
      const boost::asio::ip::address address = boost::asio::ip::make_address(text, addressError);
      if (addressError)
      {
        fail(ServerCardErrorCode::kHttpFailure, "DNS resolution returned an invalid address");
      }
      if (mcp::detail::isBlockedAddress(address))
      {
        fail(ServerCardErrorCode::kSecurityPolicy, "host " + url.host + " resolves to a private or local address");
      }
    }
  }

  auto send(const auth::DiscoveryHttpRequest &request, std::string_view host, const auth::DiscoverySecurityPolicy &policy) const -> auth::DiscoveryHttpResponse
  {
    try
    {
      return options.httpFetcher ? options.httpFetcher(request) : defaultHttpFetcher(request, host, options.dnsResolver, policy);
    }
    catch (const ServerCardError &)
    {
      throw;
    }
    catch (const transport::http::HttpClientAddressBlockedError &error)
    {
      fail(ServerCardErrorCode::kSecurityPolicy, error.what());
    }
    catch (const std::exception &)
    {
      fail(ServerCardErrorCode::kHttpFailure, "GET " + request.url + " failed");
    }
  }

  /// One GET, following redirects under @p policy. `requestTimeout` bounds
  /// the whole of it: each hop is sent with the time left.
  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto get(const std::string &url, const std::vector<auth::DiscoveryHeader> &headers, const auth::DiscoverySecurityPolicy &policy) const -> Exchange
  {
    const std::optional<Clock::time_point> deadline = retrievalDeadline(policy.requestTimeout);
    std::optional<ParsedAbsoluteUrl> current = parseHttpUrl(url);
    if (!current.has_value())
    {
      fail(ServerCardErrorCode::kInvalidArgument, "not an absolute http(s) URL: " + url);
    }

    Exchange exchange;
    exchange.urlChain.push_back(url);
    std::size_t redirects = 0;
    while (true)
    {
      if (!schemeAllowed(*current, policy))
      {
        fail(ServerCardErrorCode::kSecurityPolicy, "HTTPS is required: " + exchange.urlChain.back());
      }
      if (options.httpFetcher)
      {
        // The DNS check counts against the retrieval's deadline.
        checkHost(*current, policy, timeLeft(deadline, policy.requestTimeout));
      }
      else
      {
        // Built-in fetcher resolves DNS once at connect time in HttpClientRuntime and applies
        // isAllowedOutboundAddressText; skip pre-flight DNS so dual-homed hosts work and each
        // hop resolves only once.
        static_cast<void>(checkHostWithoutDns(*current, policy));
      }
      auth::DiscoveryHttpRequest request;
      request.method = "GET";
      request.url = exchange.urlChain.back();
      request.headers = headers;
      request.timeout = timeLeft(deadline, policy.requestTimeout);
      // A zero limit accepts no body. The fetcher takes zero for "its own
      // default", so it is asked to stop after the first byte instead.
      request.maxResponseBytes = std::max<std::size_t>(options.maxDocumentBytes, 1U);
      exchange.response = send(request, current->host, policy);

      if (exchange.response.body.size() > options.maxDocumentBytes)
      {
        fail(ServerCardErrorCode::kHttpFailure, "response exceeds " + std::to_string(options.maxDocumentBytes) + " bytes");
      }

      if (!isRedirect(exchange.response.statusCode))
      {
        return exchange;
      }

      if (redirects >= policy.maxRedirects)
      {
        fail(ServerCardErrorCode::kSecurityPolicy, "redirect limit exceeded");
      }

      const std::optional<std::string> location = headerValue(exchange.response.headers, "Location");
      if (!location.has_value())
      {
        fail(ServerCardErrorCode::kHttpFailure, "redirect without a Location header");
      }

      const std::string target = resolveLocation(*current, *location);
      std::optional<ParsedAbsoluteUrl> next = parseHttpUrl(target);
      if (!next.has_value())
      {
        fail(ServerCardErrorCode::kHttpFailure, "redirect to an invalid URL");
      }
      if (!schemeAllowed(*next, policy))
      {
        fail(ServerCardErrorCode::kSecurityPolicy, "redirect downgraded away from HTTPS");
      }
      if (policy.requireSameOriginRedirects && originOf(*next) != originOf(*current))
      {
        fail(ServerCardErrorCode::kSecurityPolicy, "redirect changed origin");
      }

      exchange.urlChain.push_back(target);
      current = std::move(next);
      ++redirects;
    }
  }

  /// fetch() of @p cardUrl under @p policy (see policyFor()).
  auto fetch(const std::string &cardUrl, const auth::DiscoverySecurityPolicy &policy) -> RetrievedServerCard  // NOLINT(readability-function-cognitive-complexity)
  {
    // The policy decides before the cache does, so a card cached under the
    // loopback opt-in is never handed to a retrieval without it.
    const std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(cardUrl);
    if (!parsed.has_value())
    {
      fail(ServerCardErrorCode::kInvalidArgument, "not an absolute http(s) URL: " + cardUrl);
    }
    if (!schemeAllowed(*parsed, policy))
    {
      fail(ServerCardErrorCode::kSecurityPolicy, "HTTPS is required: " + cardUrl);
    }
    (void)checkHostWithoutDns(*parsed, policy);

    bool allowConditional = true;
    while (true)
    {
      const Clock::time_point requestTime = now();
      std::optional<CacheEntry> cached;
      std::optional<std::string> validator;
      {
        const std::scoped_lock lock(mutex);
        if (const auto found = cache.find(cardUrl); found != cache.end())
        {
          if (requestTime < found->second.freshUntil)
          {
            found->second.lastUse = ++useCounter;
            return found->second.card;
          }
          if (allowConditional && found->second.card.etag().has_value())
          {
            validator = found->second.card.etag();
            cached = found->second;
          }
        }
      }

      std::vector<auth::DiscoveryHeader> headers {{"Accept", std::string(kServerCardMediaType)}};
      if (validator.has_value())
      {
        headers.push_back({"If-None-Match", *validator});
      }

      Exchange exchange = get(cardUrl, headers, policy);
      const std::optional<std::string> cacheControl = combinedHeaderValue(exchange.response.headers, "Cache-Control");
      const std::chrono::seconds age = parseAgeSeconds(headerValue(exchange.response.headers, "Age"));

      if (exchange.response.statusCode == kStatusNotModified && cached.has_value() && validator.has_value())
      {
        const auto matchesRevalidated = [&](const std::map<std::string, CacheEntry>::iterator &entry) -> bool
        { return entry != cache.end() && entry->second.generation == cached->generation && entry->second.card.etag() == validator; };

        if (exchange.urlChain != cached->card.urlChain())
        {
          // The validator was answered along another path than the one the
          // cached bytes came from: refetch so the provenance is the actual one.
          const std::scoped_lock lock(mutex);
          if (const auto current = cache.find(cardUrl); matchesRevalidated(current))
          {
            cache.erase(current);
          }
          allowConditional = false;
          continue;
        }

        // RFC 9111 section 4.3.4: a 304 carrying an ETag that does not match
        // the revalidated entry's validator must not update the stored entry.
        const std::string_view expectedValidator = mcp::detail::trimAsciiWhitespace(*validator);
        const bool validatorMismatch =
          std::any_of(exchange.response.headers.begin(),
                      exchange.response.headers.end(),
                      [expectedValidator](const auth::DiscoveryHeader &header) -> bool
                      { return mcp::detail::equalsIgnoreCaseAscii(header.name, "ETag") && mcp::detail::trimAsciiWhitespace(header.value) != expectedValidator; });
        if (validatorMismatch)
        {
          allowConditional = false;
          continue;
        }

        const bool storedAllowsStore = cached->policy.store;
        if (cacheControl.has_value())
        {
          // RFC 9111 sections 3.2 & 4.3.4: headers on a 304 replace the stored ones.
          cached->policy = parseCacheControl(cacheControl);
        }
        if (!storedAllowsStore || !cached->policy.store)
        {
          const std::scoped_lock lock(mutex);
          if (const auto current = cache.find(cardUrl); matchesRevalidated(current))
          {
            cache.erase(current);
          }
          return cached->card;
        }

        const Clock::time_point responseTime = now();
        cached->freshUntil = freshUntil(cached->policy, requestTime, age);
        {
          const std::scoped_lock lock(mutex);
          if (const auto current = cache.find(cardUrl); matchesRevalidated(current))
          {
            if (cached->card.etag().has_value() || cached->freshUntil > responseTime)
            {
              current->second.policy = cached->policy;
              current->second.freshUntil = cached->freshUntil;
              current->second.lastUse = ++useCounter;
              current->second.generation = ++nextGeneration;
            }
            else
            {
              cache.erase(current);
            }
          }
        }
        return cached->card;
      }

      if (exchange.response.statusCode != kStatusOk)
      {
        fail(ServerCardErrorCode::kHttpFailure, "GET " + cardUrl + " answered HTTP " + std::to_string(exchange.response.statusCode));
      }

      RetrievedServerCard retrieved = ServerCardClient::withProvenance(
        ServerCard::parse(exchange.response.body), std::move(exchange.urlChain), /*inlineCatalogEntry=*/false, headerValue(exchange.response.headers, "ETag"));

      const CachePolicy responsePolicy = parseCacheControl(cacheControl);
      const Clock::time_point responseTime = now();
      const Clock::time_point fresh = freshUntil(responsePolicy, requestTime, age);
      {
        const std::scoped_lock lock(mutex);
        if (responsePolicy.store && (retrieved.etag().has_value() || fresh > responseTime))
        {
          storeLocked(cardUrl, CacheEntry {retrieved, responsePolicy, fresh, 0, 0});
        }
        else
        {
          cache.erase(cardUrl);
        }
      }
      return retrieved;
    }
  }

  /// discoverCatalog() of @p catalogUrl under @p policy (see policyFor()).
  auto discoverCatalog(const std::string &catalogUrl, const auth::DiscoverySecurityPolicy &policy) -> CatalogDiscoveryResult  // NOLINT(readability-function-cognitive-complexity)
  {
    const Exchange exchange = get(catalogUrl, {{"Accept", std::string(kAiCatalogMediaType)}}, policy);
    if (exchange.response.statusCode != kStatusOk)
    {
      fail(ServerCardErrorCode::kHttpFailure, "GET " + catalogUrl + " answered HTTP " + std::to_string(exchange.response.statusCode));
    }

    if (exchange.response.body.size() > options.maxDocumentBytes)
    {
      fail(ServerCardErrorCode::kHttpFailure, "response exceeds " + std::to_string(options.maxDocumentBytes) + " bytes");
    }

    Json catalog;
    try
    {
      jsoncons::json_options parseOptions;
      parseOptions.max_nesting_depth(kMaxServerCardJsonNestingDepth);
      catalog = Json::parse(exchange.response.body, parseOptions);
    }
    catch (const jsoncons::ser_error &error)
    {
      if (error.code() == jsoncons::json_errc::max_nesting_depth_exceeded)
      {
        fail(ServerCardErrorCode::kInvalidDocument, "the AI Catalog exceeds the maximum JSON nesting depth");
      }
      fail(ServerCardErrorCode::kInvalidDocument, "the AI Catalog is not valid JSON");
    }
    catch (const std::exception &)
    {
      fail(ServerCardErrorCode::kInvalidDocument, "the AI Catalog is not valid JSON");
    }

    if (!catalog.is_object() || !catalog.contains("specVersion") || !catalog.at("specVersion").is_string() || !catalog.contains("entries") || !catalog.at("entries").is_array())
    {
      fail(ServerCardErrorCode::kInvalidDocument, "an AI Catalog needs a string specVersion and an entries array");
    }

    // Agent-Card/ai-catalog v0.9 "Version Handling": accept the same major
    // version; "1.0" is what producers wrote before the 0.9 release.
    const std::string specVersion = catalog.at("specVersion").as<std::string>();
    const std::optional<std::string_view> major = parseMajorVersion(specVersion);
    if (!major.has_value() || (*major != "0" && specVersion != "1.0"))
    {
      fail(ServerCardErrorCode::kInvalidDocument, "unsupported AI Catalog specVersion " + specVersion);
    }

    // Entries keep the loopback opt-in only while the catalog was served
    // from a loopback host too (what fetchCatalogEntry() can check later).
    const auth::DiscoverySecurityPolicy entryPolicy = policyFor(policy, exchange.urlChain.back());
    CatalogDiscoveryResult result;
    std::size_t index = 0;
    std::size_t fetches = 0;
    for (const Json &entry : catalog.at("entries").array_range())
    {
      const std::string label = "entries[" + std::to_string(index++) + "]";
      if (!entry.is_object() || !entry.contains("type") || !entry.at("type").is_string() || entry.at("type").as<std::string>() != kServerCardMediaType)
      {
        continue;
      }

      if (!entry.contains("identifier") || !entry.at("identifier").is_string())
      {
        result.problems.push_back(label + ": identifier is required");
        continue;
      }
      const std::string identifier = entry.at("identifier").as<std::string>();
      if (entry.contains("url") == entry.contains("data"))
      {
        result.problems.push_back(label + ": exactly one of url or data is required");
        continue;
      }

      try
      {
        std::optional<RetrievedServerCard> card;
        if (entry.contains("url"))
        {
          if (!entry.at("url").is_string())
          {
            result.problems.push_back(label + ": url must be a string");
            continue;
          }
          std::string url = entry.at("url").as<std::string>();
          if (fetches >= options.maxCatalogEntryFetches)
          {
            result.unresolved.push_back(UnresolvedCatalogEntry {exchange.urlChain.back(), identifier, std::move(url)});
            continue;
          }
          ++fetches;
          card = fetch(url, entryPolicy);
        }
        else
        {
          card = ServerCardClient::withProvenance(ServerCard::fromJson(entry.at("data")), {}, /*inlineCatalogEntry=*/true, std::nullopt);
        }
        result.cards.push_back(ServerCardClient::withCatalog(std::move(*card), exchange.urlChain.back(), identifier));
      }
      catch (const ServerCardError &error)
      {
        std::string problem = label;
        problem += " (";
        problem += identifier;
        problem += "): ";
        problem += error.what();
        result.problems.push_back(std::move(problem));
      }
    }
    return result;
  }
};

ServerCardClient::ServerCardClient(ServerCardClientOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

ServerCardClient::~ServerCardClient() = default;

ServerCardClient::ServerCardClient(ServerCardClient &&other) noexcept = default;

auto ServerCardClient::operator=(ServerCardClient &&other) noexcept -> ServerCardClient & = default;

auto ServerCardClient::withProvenance(ServerCard card, std::vector<std::string> urlChain, bool inlineCatalogEntry, std::optional<std::string> etag) -> RetrievedServerCard
{
  RetrievedServerCard retrieved(std::move(card));
  retrieved.urlChain_ = std::move(urlChain);
  retrieved.inlineCatalogEntry_ = inlineCatalogEntry;
  retrieved.etag_ = std::move(etag);
  return retrieved;
}

auto ServerCardClient::withCatalog(RetrievedServerCard card, std::string catalogUrl, std::string identifier) -> RetrievedServerCard
{
  card.catalogUrl_ = std::move(catalogUrl);
  card.catalogEntryIdentifier_ = std::move(identifier);
  return card;
}

auto ServerCardClient::fetch(const std::string &cardUrl) -> RetrievedServerCard
{
  return impl_->fetch(cardUrl, Impl::policyFor(impl_->options.securityPolicy, cardUrl));
}

auto ServerCardClient::discoverCatalog(const std::string &catalogUrl) -> CatalogDiscoveryResult
{
  return impl_->discoverCatalog(catalogUrl, Impl::policyFor(impl_->options.securityPolicy, catalogUrl));
}

auto ServerCardClient::fetchCatalogEntry(const UnresolvedCatalogEntry &entry) -> RetrievedServerCard
{
  // The catalog URL decides the loopback opt-in, as during discovery.
  return withCatalog(impl_->fetch(entry.url, Impl::policyFor(impl_->options.securityPolicy, entry.catalogUrl)), entry.catalogUrl, entry.identifier);
}

auto ServerCardClient::discoverDomain(std::string_view domain) -> CatalogDiscoveryResult
{
  if (!isValidDomainName(domain))
  {
    fail(ServerCardErrorCode::kInvalidArgument, "not a valid domain name");
  }
  return discoverCatalog("https://" + std::string(domain) + std::string(kAiCatalogPath));
}

auto ServerCardClient::serverCardUrl(std::string_view endpointUrl) -> std::string
{
  const std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(endpointUrl);
  if (!parsed.has_value())
  {
    fail(ServerCardErrorCode::kInvalidArgument, "not an absolute http(s) URL: " + std::string(endpointUrl));
  }

  std::string path = parsed->path;
  while (!path.empty() && path.back() == '/')
  {
    path.pop_back();
  }
  return authorityOf(*parsed) + path + std::string(kServerCardPathSuffix);
}

}  // namespace mcp::ext::server_card

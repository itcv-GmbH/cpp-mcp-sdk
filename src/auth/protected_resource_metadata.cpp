#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/ip/address.hpp>

#include "auth/bounded_exchange.hpp"
#include "mcp/auth/authorization_discovery_error.hpp"
#include "mcp/auth/authorization_discovery_request.hpp"
#include "mcp/auth/authorization_discovery_result.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/bearer_www_authenticate_challenge.hpp"
#include "mcp/auth/bearer_www_authenticate_parameter.hpp"
#include "mcp/auth/discovery_header.hpp"
#include "mcp/auth/discovery_http_request.hpp"
#include "mcp/auth/discovery_http_response.hpp"
#include "mcp/auth/discovery_http_types.hpp"
#include "mcp/auth/discovery_security_policy.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/protected_resource_metadata_data.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/server_request.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, bugprone-argument-comment, misc-const-correctness, performance-unnecessary-value-param, performance-no-automatic-move,
// hicpp-move-const-arg, performance-move-const-arg, misc-include-cleaner, bugprone-unchecked-optional-access)

namespace mcp::auth
{
namespace
{

using transport::http::ServerRequestMethod;

constexpr std::uint16_t kHttpStatusOk = 200;
constexpr std::uint16_t kHttpStatusMovedPermanently = 301;
constexpr std::uint16_t kHttpStatusFound = 302;
constexpr std::uint16_t kHttpStatusSeeOther = 303;
constexpr std::uint16_t kHttpStatusTemporaryRedirect = 307;
constexpr std::uint16_t kHttpStatusPermanentRedirect = 308;
constexpr std::uint16_t kHttpStatusNotFound = 404;

struct ParsedUrl
{
  std::string scheme;
  std::string host;
  std::string port;
  std::string path;
  std::optional<std::string> query;
  bool hasExplicitPort = false;
  bool ipv6Literal = false;
};

auto startsWithIgnoreCase(std::string_view value, std::string_view prefix) -> bool
{
  return value.size() >= prefix.size() && mcp::detail::equalsIgnoreCaseAscii(value.substr(0, prefix.size()), prefix);
}

auto isTokenCharacter(char character) -> bool
{
  const auto byte = static_cast<unsigned char>(character);
  return std::isalnum(byte) != 0 || character == '!' || character == '#' || character == '$' || character == '%' || character == '&' || character == '\'' || character == '*'
    || character == '+' || character == '-' || character == '.' || character == '^' || character == '_' || character == '`' || character == '|' || character == '~';
}

auto extractExplicitPortText(std::string_view rawUrl, bool ipv6Literal) -> std::string
{
  const std::size_t schemeSeparator = rawUrl.find("://");
  if (schemeSeparator == std::string_view::npos)
  {
    return {};
  }

  const std::size_t authorityBegin = schemeSeparator + 3;
  std::size_t authorityEnd = rawUrl.find_first_of("/?#", authorityBegin);
  if (authorityEnd == std::string_view::npos)
  {
    authorityEnd = rawUrl.size();
  }

  const std::string_view authority = rawUrl.substr(authorityBegin, authorityEnd - authorityBegin);
  if (authority.empty())
  {
    return {};
  }

  if (ipv6Literal)
  {
    const std::size_t closingBracket = authority.find(']');
    if (closingBracket == std::string_view::npos || closingBracket + 1 >= authority.size() || authority[closingBracket + 1] != ':')
    {
      return {};
    }

    return std::string(authority.substr(closingBracket + 2));
  }

  const std::size_t separator = authority.rfind(':');
  if (separator == std::string_view::npos)
  {
    return {};
  }

  return std::string(authority.substr(separator + 1));
}

auto defaultPortForScheme(std::string_view scheme) -> std::string
{
  if (scheme == "https")
  {
    return "443";
  }

  if (scheme == "http")
  {
    return "80";
  }

  return {};
}

auto parseAbsoluteUrl(std::string_view rawUrl, bool allowQuery) -> ParsedUrl
{
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(rawUrl);
  if (trimmed.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL must not be empty");
  }

  if (mcp::detail::containsAsciiWhitespaceOrControl(trimmed))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL must not include whitespace or control characters");
  }

  if (trimmed.find('#') != std::string_view::npos)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL fragments are not allowed");
  }

  const auto parsedAbsolute = mcp::detail::parseAbsoluteUrl(trimmed);
  if (!parsedAbsolute.has_value())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL must be absolute and include a scheme");
  }

  ParsedUrl parsed;
  parsed.scheme = parsedAbsolute->scheme;
  parsed.host = parsedAbsolute->host;
  parsed.ipv6Literal = parsedAbsolute->ipv6Literal;
  parsed.hasExplicitPort = parsedAbsolute->hasExplicitPort;
  parsed.path = parsedAbsolute->path.empty() ? "/" : parsedAbsolute->path;
  parsed.query = parsedAbsolute->query;

  if (parsed.hasExplicitPort)
  {
    parsed.port = std::to_string(parsedAbsolute->port);
    const std::string explicitPort = extractExplicitPortText(trimmed, parsed.ipv6Literal);
    if (!explicitPort.empty())
    {
      parsed.port = explicitPort;
    }
  }
  else
  {
    parsed.port = defaultPortForScheme(parsed.scheme);
  }

  if (parsed.port.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL port is not valid for this scheme");
  }

  if (!allowQuery && parsedAbsolute->hasQuery)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "URL query components are not allowed");
  }

  return parsed;
}

auto originForUrl(const ParsedUrl &url) -> std::string
{
  std::string origin = url.scheme;
  origin += "://";
  if (url.ipv6Literal)
  {
    origin += "[";
    origin += url.host;
    origin += "]";
  }
  else
  {
    origin += url.host;
  }

  const std::string defaultPort = defaultPortForScheme(url.scheme);
  if (url.hasExplicitPort || url.port != defaultPort)
  {
    origin.push_back(':');
    origin += url.port;
  }

  return origin;
}

/// Plain http to a loopback host, accepted only when the policy opts in.
auto isOptedInLoopbackHttp(const ParsedUrl &url, bool allowLoopbackHttp) -> bool
{
  return allowLoopbackHttp && url.scheme == "http" && mcp::detail::isLoopbackHost(url.host);
}

auto normalizeEndpointPath(std::string path) -> std::string
{
  if (path.empty())
  {
    path = "/";
  }

  if (path.front() != '/')
  {
    path.insert(path.begin(), '/');
  }

  if (path.size() > 1 && path.back() == '/')
  {
    path.pop_back();
  }

  return path;
}

auto canonicalResourceIdentifier(const ParsedUrl &url) -> std::string
{
  std::string canonical = originForUrl(url);
  const std::string normalizedPath = normalizeEndpointPath(url.path);
  if (normalizedPath != "/")
  {
    canonical += normalizedPath;
  }

  if (url.query.has_value())
  {
    canonical.push_back('?');
    canonical += *url.query;
  }

  return canonical;
}

auto serializeUrl(const ParsedUrl &url) -> std::string
{
  std::string serialized = originForUrl(url);
  serialized += url.path.empty() ? "/" : url.path;
  if (url.query.has_value())
  {
    serialized.push_back('?');
    serialized += *url.query;
  }

  return serialized;
}

auto isRedirectStatusCode(std::uint16_t statusCode) -> bool
{
  return statusCode == kHttpStatusMovedPermanently || statusCode == kHttpStatusFound || statusCode == kHttpStatusSeeOther || statusCode == kHttpStatusTemporaryRedirect
    || statusCode == kHttpStatusPermanentRedirect;
}

auto splitOnCommasOutsideQuotes(std::string_view value) -> std::vector<std::string>
{
  std::vector<std::string> parts;
  bool inQuotes = false;
  bool escaped = false;
  std::size_t partBegin = 0;

  for (std::size_t index = 0; index < value.size(); ++index)
  {
    const char character = value[index];
    if (character == '"' && !escaped)
    {
      inQuotes = !inQuotes;
    }

    if (character == ',' && !inQuotes)
    {
      parts.emplace_back(value.substr(partBegin, index - partBegin));
      partBegin = index + 1;
      escaped = false;
      continue;
    }

    escaped = inQuotes && character == '\\' && !escaped;
    if (character != '\\')
    {
      escaped = false;
    }
  }

  parts.emplace_back(value.substr(partBegin));
  return parts;
}

auto parseTokenPrefix(std::string_view value) -> std::pair<std::string_view, std::string_view>
{
  std::size_t tokenEnd = 0;
  while (tokenEnd < value.size() && isTokenCharacter(value[tokenEnd]))
  {
    ++tokenEnd;
  }

  if (tokenEnd == 0)
  {
    return {std::string_view {}, value};
  }

  return {value.substr(0, tokenEnd), value.substr(tokenEnd)};
}

auto parseQuotedValue(std::string_view value) -> std::optional<std::string>
{
  if (value.empty() || value.front() != '"')
  {
    return std::nullopt;
  }

  std::string decoded;
  decoded.reserve(value.size());
  bool escaped = false;

  for (std::size_t index = 1; index < value.size(); ++index)
  {
    const char character = value[index];
    if (escaped)
    {
      decoded.push_back(character);
      escaped = false;
      continue;
    }

    if (character == '\\')
    {
      escaped = true;
      continue;
    }

    if (character == '"')
    {
      const std::string_view remainder = mcp::detail::trimAsciiWhitespace(value.substr(index + 1));
      if (!remainder.empty())
      {
        return std::nullopt;
      }

      return decoded;
    }

    decoded.push_back(character);
  }

  return std::nullopt;
}

auto parseBearerParameter(std::string_view parameterValue, BearerWwwAuthenticateChallenge &challenge) -> void
{
  const std::string_view trimmedParameter = mcp::detail::trimAsciiWhitespace(parameterValue);
  if (trimmedParameter.empty())
  {
    return;
  }

  const std::size_t separator = trimmedParameter.find('=');
  if (separator == std::string_view::npos)
  {
    return;
  }

  const std::string_view nameView = mcp::detail::trimAsciiWhitespace(trimmedParameter.substr(0, separator));
  const std::string_view encodedValue = mcp::detail::trimAsciiWhitespace(trimmedParameter.substr(separator + 1));
  if (nameView.empty() || encodedValue.empty())
  {
    return;
  }

  const std::string normalizedName = mcp::detail::toLowerAscii(nameView);
  std::string value;
  if (encodedValue.front() == '"')
  {
    const auto decoded = parseQuotedValue(encodedValue);
    if (!decoded.has_value())
    {
      return;
    }

    value = *decoded;
  }
  else
  {
    value = std::string(encodedValue);
  }

  challenge.parameters.push_back(BearerWwwAuthenticateParameter {normalizedName, value});
  if (normalizedName == "resource_metadata")
  {
    challenge.resourceMetadata = value;
  }
  else if (normalizedName == "scope")
  {
    challenge.scope = value;
  }
  else if (normalizedName == "error")
  {
    challenge.error = value;
  }
}

auto parseScopeString(std::string_view scopeText) -> OAuthScopeSet
{
  OAuthScopeSet scopeSet;
  std::size_t begin = 0;

  while (begin < scopeText.size())
  {
    while (begin < scopeText.size() && std::isspace(static_cast<unsigned char>(scopeText[begin])) != 0)
    {
      ++begin;
    }

    if (begin >= scopeText.size())
    {
      break;
    }

    std::size_t end = begin;
    while (end < scopeText.size() && std::isspace(static_cast<unsigned char>(scopeText[end])) == 0)
    {
      ++end;
    }

    const std::string scope = std::string(scopeText.substr(begin, end - begin));
    if (!scope.empty() && std::find(scopeSet.values.begin(), scopeSet.values.end(), scope) == scopeSet.values.end())
    {
      scopeSet.values.push_back(scope);
    }

    begin = end;
  }

  return scopeSet;
}

auto sanitizeScopeSet(const OAuthScopeSet &scopes) -> OAuthScopeSet
{
  OAuthScopeSet sanitized;
  for (const std::string &scope : scopes.values)
  {
    const std::string_view trimmedScope = mcp::detail::trimAsciiWhitespace(scope);
    if (trimmedScope.empty())
    {
      continue;
    }

    if (std::find(sanitized.values.begin(), sanitized.values.end(), trimmedScope) != sanitized.values.end())
    {
      continue;
    }

    sanitized.values.emplace_back(trimmedScope);
  }

  return sanitized;
}

auto parseJsonObject(std::string_view document, std::string_view context) -> jsonrpc::JsonValue
{
  try
  {
    jsonrpc::JsonValue parsed = jsonrpc::JsonValue::parse(std::string(document));
    if (!parsed.is_object())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, std::string(context) + " must be a JSON object");
    }

    return parsed;
  }
  catch (const AuthorizationDiscoveryError &)
  {
    throw;
  }
  catch (const std::exception &error)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, std::string("Failed to parse ") + std::string(context) + ": " + error.what());
  }
}

auto headerValue(const std::vector<DiscoveryHeader> &headers, std::string_view name) -> std::optional<std::string>
{
  for (const DiscoveryHeader &header : headers)
  {
    if (mcp::detail::equalsIgnoreCaseAscii(mcp::detail::trimAsciiWhitespace(header.name), name))
    {
      return header.value;
    }
  }

  return std::nullopt;
}

auto resolveRedirectUrl(const ParsedUrl &currentUrl, std::string_view locationHeader) -> std::string
{
  const std::string_view trimmedLocation = mcp::detail::trimAsciiWhitespace(locationHeader);
  if (trimmedLocation.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Redirect response is missing a non-empty Location header");
  }

  if (trimmedLocation.find("://") != std::string_view::npos)
  {
    return std::string(trimmedLocation);
  }

  const std::string origin = originForUrl(currentUrl);
  if (startsWithIgnoreCase(trimmedLocation, "//"))
  {
    return currentUrl.scheme + ":" + std::string(trimmedLocation);
  }

  if (trimmedLocation.front() == '/')
  {
    return origin + std::string(trimmedLocation);
  }

  std::string basePath = currentUrl.path.empty() ? "/" : currentUrl.path;
  const std::size_t separator = basePath.rfind('/');
  if (separator == std::string::npos)
  {
    basePath = "/";
  }
  else
  {
    basePath = basePath.substr(0, separator + 1);
  }

  return origin + basePath + std::string(trimmedLocation);
}

using mcp::detail::isBlockedAddress;

/// The addresses of @p host: the application's resolver when it has one, else the system
/// resolver, which @p timeout (not positive: none) and @p stop bound.
auto resolveDiscoveryHost(std::string_view host, const DiscoveryDnsResolver &resolver, std::chrono::milliseconds timeout, const mcp::detail::CancelToken &stop)
  -> std::vector<std::string>
{
  if (resolver)
  {
    return resolver(host);
  }

  detail::HostResolution resolution;
  resolution.timeout = timeout;
  resolution.stop = stop;
  try
  {
    return detail::resolveHost(host, resolution);
  }
  catch (const std::exception &error)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Failed to resolve discovery host '" + std::string(host) + "': " + error.what());
  }
}

auto validateHostAddressabilityWithoutDns(const ParsedUrl &url, const DiscoverySecurityPolicy &policy) -> bool
{
  if (policy.allowPrivateAndLocalAddresses || (policy.allowLoopbackHttp && mcp::detail::isLoopbackHost(url.host)))
  {
    return false;
  }

  if (mcp::detail::isLocalhostHostName(url.host))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery host resolves to localhost");
  }

  boost::system::error_code addressError;
  const auto parsedAddress = boost::asio::ip::make_address(url.host, addressError);
  if (!addressError)
  {
    if (isBlockedAddress(parsedAddress))
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery URL resolves to a blocked private or local address");
    }

    return false;
  }

  return true;
}

auto validateHostAddressability(const ParsedUrl &url,
                                const DiscoveryDnsResolver &resolver,
                                const DiscoverySecurityPolicy &policy,
                                std::chrono::milliseconds timeout,
                                const mcp::detail::CancelToken &stop) -> void
{
  if (!validateHostAddressabilityWithoutDns(url, policy))
  {
    return;
  }

  const auto resolvedAddresses = resolveDiscoveryHost(url.host, resolver, timeout, stop);
  if (resolvedAddresses.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Discovery DNS resolution produced no addresses");
  }

  for (const std::string &resolvedAddressText : resolvedAddresses)
  {
    boost::system::error_code resolvedAddressError;
    const auto resolvedAddress = boost::asio::ip::make_address(resolvedAddressText, resolvedAddressError);
    if (resolvedAddressError)
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Discovery DNS resolver returned an invalid address value");
    }

    if (isBlockedAddress(resolvedAddress))
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery DNS resolver returned a blocked private or local address");
    }
  }
}
auto defaultHttpFetcher(const DiscoveryHttpRequest &request,
                        std::string_view host,
                        const DiscoveryDnsResolver &dnsResolver,
                        const DiscoverySecurityPolicy &policy,
                        const mcp::detail::CancelToken &stop) -> DiscoveryHttpResponse
{
  if (!mcp::detail::equalsIgnoreCaseAscii(mcp::detail::trimAsciiWhitespace(request.method), "GET"))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "Discovery HTTP fetcher only supports GET requests");
  }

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
  runtimeRequest.method = ServerRequestMethod::kGet;
  runtimeRequest.path.clear();
  for (const DiscoveryHeader &header : request.headers)
  {
    runtimeRequest.headers.push_back(transport::http::Header {header.name, header.value});
  }

  transport::http::ServerResponse runtimeResponse;
  try
  {
    runtimeResponse = detail::exchangeHttp(std::move(options), std::move(runtimeRequest), stop);
  }
  catch (const transport::http::HttpClientAddressBlockedError &error)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, std::string("Discovery request blocked: ") + error.what());
  }
  catch (const std::exception &error)
  {
    // Connection, TLS, deadline and size-limit failures alike.
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, std::string("Discovery request failed: ") + error.what());
  }

  DiscoveryHttpResponse response;
  response.statusCode = runtimeResponse.statusCode;
  response.body = std::move(runtimeResponse.body);
  response.headers.reserve(runtimeResponse.headers.size());
  for (const transport::http::Header &header : runtimeResponse.headers)
  {
    response.headers.push_back(DiscoveryHeader {header.name, header.value});
  }

  return response;
}

/// Deadline of one retrieval (DiscoverySecurityPolicy::requestTimeout), redirects included;
/// std::nullopt for none: a zero timeout, or one too large for the clock.
auto retrievalDeadline(std::chrono::milliseconds timeout) -> std::optional<std::chrono::steady_clock::time_point>
{
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  if (timeout.count() <= 0 || timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - start))
  {
    return std::nullopt;
  }

  return start + timeout;
}

/// The time left of a retrieval until @p deadline, or @p configured when it has none. Nothing is
/// sent once the deadline has passed.
auto timeLeft(const std::optional<std::chrono::steady_clock::time_point> &deadline, std::chrono::milliseconds configured) -> std::chrono::milliseconds
{
  if (!deadline.has_value())
  {
    return configured;
  }

  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
  if (left.count() <= 0)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Discovery request deadline exceeded");
  }
  return left;
}

auto executeDiscoveryGet(std::string initialUrl,
                         const DiscoveryHttpFetcher &fetcher,
                         const DiscoveryDnsResolver &resolver,
                         const DiscoverySecurityPolicy &policy,
                         std::size_t maxResponseBytes,
                         const mcp::detail::CancelToken &stop) -> DiscoveryHttpResponse
{
  const std::optional<std::chrono::steady_clock::time_point> deadline = retrievalDeadline(policy.requestTimeout);
  std::size_t redirects = 0;
  ParsedUrl currentUrl = parseAbsoluteUrl(initialUrl, true);

  while (true)
  {
    if (stop.isCancelled())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Discovery request was stopped");
    }

    if (policy.requireHttps && currentUrl.scheme != "https" && !isOptedInLoopbackHttp(currentUrl, policy.allowLoopbackHttp))
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery URLs must use HTTPS");
    }

    if (fetcher)
    {
      // The DNS check counts against the retrieval's deadline.
      validateHostAddressability(currentUrl, resolver, policy, timeLeft(deadline, policy.requestTimeout), stop);
    }
    else
    {
      // Built-in fetcher resolves DNS once at connect time in HttpClientRuntime and applies
      // isAllowedOutboundAddressText; skip pre-flight DNS so dual-homed hosts work and each
      // hop resolves only once.
      static_cast<void>(validateHostAddressabilityWithoutDns(currentUrl, policy));
    }
    DiscoveryHttpRequest request;
    request.method = "GET";
    request.url = serializeUrl(currentUrl);
    // Each hop gets the time left of the retrieval, and none is sent once it has passed.
    request.timeout = timeLeft(deadline, policy.requestTimeout);
    request.maxResponseBytes = maxResponseBytes;
    const DiscoveryHttpResponse response = fetcher ? fetcher(request) : defaultHttpFetcher(request, currentUrl.host, resolver, policy, stop);

    if (!isRedirectStatusCode(response.statusCode))
    {
      return response;
    }

    if (redirects >= policy.maxRedirects)
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery redirect limit exceeded");
    }

    const auto redirectLocation = headerValue(response.headers, "Location");
    if (!redirectLocation.has_value())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Discovery redirect response did not include a Location header");
    }

    ParsedUrl redirectedUrl = parseAbsoluteUrl(resolveRedirectUrl(currentUrl, *redirectLocation), true);
    if (policy.requireHttps && redirectedUrl.scheme != "https" && !isOptedInLoopbackHttp(redirectedUrl, policy.allowLoopbackHttp))
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery redirect downgraded away from HTTPS");
    }

    if (policy.requireSameOriginRedirects && originForUrl(redirectedUrl) != originForUrl(currentUrl))
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Discovery redirect changed origin");
    }

    currentUrl = std::move(redirectedUrl);
    ++redirects;
  }
}

auto buildPathBasedProtectedResourceMetadataUrl(const ParsedUrl &endpointUrl) -> std::string
{
  const std::string origin = originForUrl(endpointUrl);
  const std::string endpointPath = normalizeEndpointPath(endpointUrl.path);
  if (endpointPath == "/")
  {
    return origin + "/.well-known/oauth-protected-resource";
  }

  return origin + "/.well-known/oauth-protected-resource" + endpointPath;
}

auto buildRootProtectedResourceMetadataUrl(const ParsedUrl &endpointUrl) -> std::string
{
  return originForUrl(endpointUrl) + "/.well-known/oauth-protected-resource";
}

auto firstResourceMetadataChallenge(const std::vector<BearerWwwAuthenticateChallenge> &bearerChallenges) -> std::optional<BearerWwwAuthenticateChallenge>
{
  for (const auto &challenge : bearerChallenges)
  {
    if (challenge.resourceMetadata.has_value() && !mcp::detail::trimAsciiWhitespace(*challenge.resourceMetadata).empty())
    {
      return challenge;
    }
  }

  return std::nullopt;
}

auto selectAuthorizationServerCandidates(const ProtectedResourceMetadata &metadata, std::string_view requiredIssuer, bool allowLoopbackHttp, bool allowFallback)
  -> std::vector<std::string>
{
  if (!requiredIssuer.empty())
  {
    // Pre-registered credentials belong to one issuer: only that server may be used, and the
    // comparison is exact (RFC 8414 section 3.3 identity).
    if (std::find(metadata.authorizationServers.begin(), metadata.authorizationServers.end(), requiredIssuer) == metadata.authorizationServers.end())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation,
                                        "Protected resource metadata does not list the authorization server the client is registered with");
    }
  }

  std::vector<std::string> candidates;
  for (const std::string &candidate : metadata.authorizationServers)
  {
    if (!requiredIssuer.empty() && candidate != requiredIssuer)
    {
      continue;
    }

    try
    {
      const ParsedUrl issuer = parseAbsoluteUrl(candidate, false);
      if (issuer.scheme != "https" && !isOptedInLoopbackHttp(issuer, allowLoopbackHttp))
      {
        continue;
      }

      // The issuer identifier is kept verbatim: RFC 8414 section 3.3 compares the
      // document's issuer with it for identity, without normalization.
      candidates.emplace_back(mcp::detail::trimAsciiWhitespace(candidate));
      if (!allowFallback)
      {
        break;
      }
    }
    catch (const AuthorizationDiscoveryError &)
    {
      continue;
    }
  }

  if (candidates.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation,
                                      "Protected resource metadata did not contain a usable HTTPS authorization server issuer");
  }

  return candidates;
}

auto buildAuthorizationServerMetadataCandidateUrls(std::string_view issuer) -> std::vector<std::string>
{
  ParsedUrl issuerUrl = parseAbsoluteUrl(issuer, false);
  const std::string origin = originForUrl(issuerUrl);
  const std::string normalizedPath = normalizeEndpointPath(issuerUrl.path);

  std::vector<std::string> candidates;
  if (normalizedPath == "/")
  {
    candidates.push_back(origin + "/.well-known/oauth-authorization-server");
    candidates.push_back(origin + "/.well-known/openid-configuration");
    return candidates;
  }

  candidates.push_back(origin + "/.well-known/oauth-authorization-server" + normalizedPath);
  candidates.push_back(origin + "/.well-known/openid-configuration" + normalizedPath);
  candidates.push_back(origin + normalizedPath + "/.well-known/openid-configuration");
  return candidates;
}

auto parseStringArray(const jsonrpc::JsonValue &value, std::string_view fieldName) -> std::vector<std::string>
{
  if (!value.is_array())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, std::string(fieldName) + " must be an array");
  }

  std::vector<std::string> parsedValues;
  for (const auto &item : value.array_range())
  {
    if (!item.is_string())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, std::string(fieldName) + " entries must be strings");
    }

    const std::string itemValue = item.as<std::string>();
    const std::string_view trimmedItem = mcp::detail::trimAsciiWhitespace(itemValue);
    if (trimmedItem.empty())
    {
      continue;
    }

    if (std::find(parsedValues.begin(), parsedValues.end(), trimmedItem) == parsedValues.end())
    {
      parsedValues.emplace_back(trimmedItem);
    }
  }

  return parsedValues;
}

auto parseOptionalString(const jsonrpc::JsonValue &value, std::string_view fieldName) -> std::optional<std::string>
{
  if (!value.is_object() || !value.contains(std::string(fieldName)))
  {
    return std::nullopt;
  }

  const jsonrpc::JsonValue &fieldValue = value[std::string(fieldName)];
  if (!fieldValue.is_string())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, std::string(fieldName) + " must be a string when present");
  }

  const std::string fieldText = fieldValue.as<std::string>();
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(fieldText);
  if (trimmed.empty())
  {
    return std::nullopt;
  }

  return std::string(trimmed);
}

auto parseOptionalStringArray(const jsonrpc::JsonValue &value, std::string_view fieldName) -> std::optional<std::vector<std::string>>
{
  if (!value.contains(std::string(fieldName)))
  {
    return std::nullopt;
  }

  return parseStringArray(value[std::string(fieldName)], fieldName);
}

auto parseProtectedResourceMetadataDocument(std::string_view jsonDocument, bool allowLoopbackHttp) -> ProtectedResourceMetadata
{
  const jsonrpc::JsonValue parsedMetadata = parseJsonObject(jsonDocument, "Protected resource metadata");

  if (!parsedMetadata.contains("resource") || !parsedMetadata["resource"].is_string())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Protected resource metadata.resource must be a string");
  }

  const std::string resource = std::string(mcp::detail::trimAsciiWhitespace(parsedMetadata["resource"].as<std::string>()));
  if (resource.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Protected resource metadata.resource must not be empty");
  }

  const ParsedUrl resourceUrl = parseAbsoluteUrl(resource, true);
  if (resourceUrl.scheme != "https" && !isOptedInLoopbackHttp(resourceUrl, allowLoopbackHttp))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Protected resource metadata.resource must use HTTPS");
  }

  if (!parsedMetadata.contains("authorization_servers"))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation,
                                      "Protected resource metadata.authorization_servers must be present for MCP authorization");
  }

  ProtectedResourceMetadata metadata;
  metadata.resource = canonicalResourceIdentifier(resourceUrl);
  metadata.authorizationServers = parseStringArray(parsedMetadata["authorization_servers"], "authorization_servers");
  if (metadata.authorizationServers.empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Protected resource metadata.authorization_servers must contain at least one issuer");
  }

  if (parsedMetadata.contains("scopes_supported"))
  {
    OAuthScopeSet scopes;
    scopes.values = parseStringArray(parsedMetadata["scopes_supported"], "scopes_supported");
    scopes = sanitizeScopeSet(scopes);
    if (!scopes.values.empty())
    {
      metadata.scopesSupported = scopes;
    }
  }

  return metadata;
}

auto parseAuthorizationServerMetadataDocument(std::string_view jsonDocument, bool allowLoopbackHttp) -> AuthorizationServerMetadata
{
  const jsonrpc::JsonValue parsedMetadata = parseJsonObject(jsonDocument, "Authorization server metadata");

  if (!parsedMetadata.contains("issuer") || !parsedMetadata["issuer"].is_string())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Authorization server metadata.issuer must be a string");
  }

  // RFC 8414 section 3.3: the issuer is compared for identity with the issuer the
  // well-known URL was built from, so it is kept exactly as published.
  const std::string issuerValue = parsedMetadata["issuer"].as<std::string>();
  if (mcp::detail::trimAsciiWhitespace(issuerValue).empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Authorization server metadata.issuer must not be empty");
  }

  if (mcp::detail::trimAsciiWhitespace(issuerValue).size() != issuerValue.size())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Authorization server metadata.issuer must not contain surrounding whitespace");
  }

  ParsedUrl issuerUrl = parseAbsoluteUrl(issuerValue, false);
  if (issuerUrl.scheme != "https" && !isOptedInLoopbackHttp(issuerUrl, allowLoopbackHttp))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Authorization server metadata.issuer must use HTTPS");
  }

  AuthorizationServerMetadata metadata;
  metadata.issuer = issuerValue;
  metadata.authorizationEndpoint = parseOptionalString(parsedMetadata, "authorization_endpoint");
  metadata.tokenEndpoint = parseOptionalString(parsedMetadata, "token_endpoint");
  metadata.registrationEndpoint = parseOptionalString(parsedMetadata, "registration_endpoint");
  metadata.jwksUri = parseOptionalString(parsedMetadata, "jwks_uri");
  metadata.tokenEndpointAuthMethodsSupported = parseOptionalStringArray(parsedMetadata, "token_endpoint_auth_methods_supported");
  metadata.tokenEndpointAuthSigningAlgValuesSupported = parseOptionalStringArray(parsedMetadata, "token_endpoint_auth_signing_alg_values_supported");
  metadata.grantTypesSupported = parseOptionalStringArray(parsedMetadata, "grant_types_supported");
  metadata.authorizationGrantProfilesSupported = parseOptionalStringArray(parsedMetadata, "authorization_grant_profiles_supported");

  if (parsedMetadata.contains("code_challenge_methods_supported"))
  {
    metadata.codeChallengeMethodsSupported = parseStringArray(parsedMetadata["code_challenge_methods_supported"], "code_challenge_methods_supported");
  }

  if (parsedMetadata.contains("client_id_metadata_document_supported"))
  {
    if (!parsedMetadata["client_id_metadata_document_supported"].is_bool())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation,
                                        "Authorization server metadata.client_id_metadata_document_supported must be a boolean when present");
    }

    metadata.clientIdMetadataDocumentSupported = parsedMetadata["client_id_metadata_document_supported"].as<bool>();
  }

  if (parsedMetadata.contains("authorization_response_iss_parameter_supported"))
  {
    if (!parsedMetadata["authorization_response_iss_parameter_supported"].is_bool())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation,
                                        "Authorization server metadata.authorization_response_iss_parameter_supported must be a boolean when present");
    }

    metadata.authorizationResponseIssParameterSupported = parsedMetadata["authorization_response_iss_parameter_supported"].as<bool>();
  }

  return metadata;
}

}  // namespace

AuthorizationDiscoveryError::AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode code, std::string message)
  : std::runtime_error(std::move(message))
  , code_(code)
{
}

auto AuthorizationDiscoveryError::code() const noexcept -> AuthorizationDiscoveryErrorCode
{
  return code_;
}

auto parseBearerWwwAuthenticateChallenges(const std::vector<std::string> &headerValues) -> std::vector<BearerWwwAuthenticateChallenge>
{
  std::vector<BearerWwwAuthenticateChallenge> bearerChallenges;

  for (const std::string &headerValue : headerValues)
  {
    const auto parts = splitOnCommasOutsideQuotes(headerValue);
    std::optional<std::size_t> activeBearerChallengeIndex;

    for (const std::string &part : parts)
    {
      const std::string_view trimmedPart = mcp::detail::trimAsciiWhitespace(part);
      if (trimmedPart.empty())
      {
        continue;
      }

      const auto [token, tokenRemainder] = parseTokenPrefix(trimmedPart);
      if (token.empty())
      {
        continue;
      }

      const std::string_view trimmedRemainder = mcp::detail::trimAsciiWhitespace(tokenRemainder);
      const bool schemeSegment = !trimmedRemainder.empty() && trimmedRemainder.front() != '=';
      if (schemeSegment)
      {
        if (!mcp::detail::equalsIgnoreCaseAscii(token, "Bearer"))
        {
          activeBearerChallengeIndex.reset();
          continue;
        }

        bearerChallenges.emplace_back();
        activeBearerChallengeIndex = bearerChallenges.size() - 1;
        parseBearerParameter(trimmedRemainder, bearerChallenges[*activeBearerChallengeIndex]);
        continue;
      }

      if (activeBearerChallengeIndex.has_value())
      {
        parseBearerParameter(trimmedPart, bearerChallenges[*activeBearerChallengeIndex]);
      }
    }
  }

  return bearerChallenges;
}

auto parseProtectedResourceMetadata(std::string_view jsonDocument) -> ProtectedResourceMetadata
{
  return parseProtectedResourceMetadataDocument(jsonDocument, false);
}

auto parseAuthorizationServerMetadata(std::string_view jsonDocument) -> AuthorizationServerMetadata
{
  return parseAuthorizationServerMetadataDocument(jsonDocument, false);
}

auto selectScopesForAuthorization(const std::vector<BearerWwwAuthenticateChallenge> &bearerChallenges, const ProtectedResourceMetadata &metadata) -> std::optional<OAuthScopeSet>
{
  for (const auto &challenge : bearerChallenges)
  {
    if (!challenge.scope.has_value())
    {
      continue;
    }

    const OAuthScopeSet challengeScopes = sanitizeScopeSet(parseScopeString(*challenge.scope));
    if (!challengeScopes.values.empty())
    {
      return challengeScopes;
    }
  }

  if (metadata.scopesSupported.has_value())
  {
    const OAuthScopeSet supportedScopes = sanitizeScopeSet(*metadata.scopesSupported);
    if (!supportedScopes.values.empty())
    {
      return supportedScopes;
    }
  }

  return std::nullopt;
}

auto fetchDiscoveryResource(const std::string &url,
                            const DiscoveryHttpFetcher &fetcher,
                            const DiscoveryDnsResolver &resolver,
                            const DiscoverySecurityPolicy &policy,
                            std::size_t maxResponseBytes) -> DiscoveryHttpResponse
{
  return executeDiscoveryGet(url, fetcher, resolver, policy, maxResponseBytes, {});
}

auto detail::fetchDiscoveryResource(const std::string &url,
                                    const DiscoveryHttpFetcher &fetcher,
                                    const DiscoveryDnsResolver &resolver,
                                    const DiscoverySecurityPolicy &policy,
                                    std::size_t maxResponseBytes,
                                    const mcp::detail::CancelToken &stop) -> DiscoveryHttpResponse
{
  return executeDiscoveryGet(url, fetcher, resolver, policy, maxResponseBytes, stop);
}

auto discoverAuthorizationMetadata(const AuthorizationDiscoveryRequest &request) -> AuthorizationDiscoveryResult
{
  return detail::discoverAuthorizationMetadata(request, {});
}

auto detail::discoverAuthorizationMetadata(const AuthorizationDiscoveryRequest &request, const mcp::detail::CancelToken &stop) -> AuthorizationDiscoveryResult
{
  if (mcp::detail::trimAsciiWhitespace(request.mcpEndpointUrl).empty())
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "Authorization discovery requires a non-empty MCP endpoint URL");
  }

  const DiscoveryDnsResolver &dnsResolver = request.dnsResolver;
  const DiscoveryHttpFetcher &httpFetcher = request.httpFetcher;

  const ParsedUrl endpointUrl = parseAbsoluteUrl(request.mcpEndpointUrl, true);
  DiscoverySecurityPolicy policy = request.securityPolicy;
  // The loopback opt-in serves local harnesses whose MCP endpoint is on loopback too: a remote
  // resource must not use it to send discovery to local ports.
  policy.allowLoopbackHttp = policy.allowLoopbackHttp && mcp::detail::isLoopbackHost(endpointUrl.host);
  if (policy.requireHttps && endpointUrl.scheme != "https" && !isOptedInLoopbackHttp(endpointUrl, policy.allowLoopbackHttp))
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation, "Authorization discovery requires an HTTPS MCP endpoint URL");
  }

  AuthorizationDiscoveryResult result;
  result.bearerChallenges = parseBearerWwwAuthenticateChallenges(request.wwwAuthenticateHeaderValues);
  result.selectedBearerChallenge = firstResourceMetadataChallenge(result.bearerChallenges);
  if (!result.selectedBearerChallenge.has_value() && !result.bearerChallenges.empty())
  {
    result.selectedBearerChallenge = result.bearerChallenges.front();
  }

  const std::string endpointResourceIdentifier = canonicalResourceIdentifier(endpointUrl);

  if (const auto challenge = firstResourceMetadataChallenge(result.bearerChallenges); challenge.has_value())
  {
    const std::string_view challengeUrl = mcp::detail::trimAsciiWhitespace(*challenge->resourceMetadata);
    if (challengeUrl.empty())
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kInvalidInput, "WWW-Authenticate resource_metadata must not be empty");
    }

    const DiscoveryHttpResponse metadataResponse = executeDiscoveryGet(std::string(challengeUrl), httpFetcher, dnsResolver, policy, 0, stop);
    if (metadataResponse.statusCode != kHttpStatusOk)
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNotFound, "Protected resource metadata fetch failed using WWW-Authenticate resource_metadata URL");
    }

    result.protectedResourceMetadataUrl = std::string(challengeUrl);
    result.protectedResourceMetadata = parseProtectedResourceMetadataDocument(metadataResponse.body, policy.allowLoopbackHttp);
  }
  else
  {
    const std::vector<std::string> metadataCandidates = {
      buildPathBasedProtectedResourceMetadataUrl(endpointUrl),
      buildRootProtectedResourceMetadataUrl(endpointUrl),
    };

    bool metadataResolved = false;
    for (const std::string &candidateUrl : metadataCandidates)
    {
      const DiscoveryHttpResponse metadataResponse = executeDiscoveryGet(candidateUrl, httpFetcher, dnsResolver, policy, 0, stop);
      if (metadataResponse.statusCode == kHttpStatusNotFound)
      {
        continue;
      }

      if (metadataResponse.statusCode != kHttpStatusOk)
      {
        throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNetworkFailure, "Protected resource metadata fetch failed while probing RFC9728 well-known URLs");
      }

      result.protectedResourceMetadataUrl = candidateUrl;
      result.protectedResourceMetadata = parseProtectedResourceMetadataDocument(metadataResponse.body, policy.allowLoopbackHttp);
      metadataResolved = true;
      break;
    }

    if (!metadataResolved)
    {
      throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNotFound, "Protected resource metadata could not be discovered from RFC9728 well-known URLs");
    }
  }

  if (result.protectedResourceMetadata.resource != endpointResourceIdentifier)
  {
    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kMetadataValidation, "Protected resource metadata.resource does not match the MCP endpoint URL");
  }

  const std::vector<std::string> authorizationServerCandidates =
    selectAuthorizationServerCandidates(result.protectedResourceMetadata, request.authorizationServerIssuer, policy.allowLoopbackHttp, request.allowAuthorizationServerFallback);
  bool authorizationMetadataResolved = false;
  std::optional<AuthorizationDiscoveryError> lastNetworkFailure;
  for (const std::string &candidateIssuer : authorizationServerCandidates)
  {
    const std::vector<std::string> metadataEndpoints = buildAuthorizationServerMetadataCandidateUrls(candidateIssuer);
    for (const std::string &metadataEndpoint : metadataEndpoints)
    {
      DiscoveryHttpResponse authorizationMetadataResponse;
      try
      {
        authorizationMetadataResponse = executeDiscoveryGet(metadataEndpoint, httpFetcher, dnsResolver, policy, 0, stop);
      }
      catch (const AuthorizationDiscoveryError &error)
      {
        if (error.code() == AuthorizationDiscoveryErrorCode::kNetworkFailure)
        {
          lastNetworkFailure = error;
          continue;
        }

        // Security policy violations (SSRF, HTTPS downgrade, cross-origin redirect, redirect
        // limit) and invalid input fail closed instead of falling back to another issuer.
        throw;
      }

      if (authorizationMetadataResponse.statusCode != kHttpStatusOk)
      {
        continue;
      }

      AuthorizationServerMetadata parsedAuthorizationMetadata;
      try
      {
        parsedAuthorizationMetadata = parseAuthorizationServerMetadataDocument(authorizationMetadataResponse.body, policy.allowLoopbackHttp);
      }
      catch (const AuthorizationDiscoveryError &)
      {
        continue;
      }

      if (parsedAuthorizationMetadata.issuer != candidateIssuer)
      {
        continue;
      }

      result.selectedAuthorizationServer = candidateIssuer;
      result.authorizationServerMetadataUrl = metadataEndpoint;
      result.authorizationServerMetadata = std::move(parsedAuthorizationMetadata);
      authorizationMetadataResolved = true;
      break;
    }

    if (authorizationMetadataResolved)
    {
      break;
    }
  }

  if (!authorizationMetadataResolved)
  {
    if (lastNetworkFailure.has_value())
    {
      throw *lastNetworkFailure;
    }

    throw AuthorizationDiscoveryError(AuthorizationDiscoveryErrorCode::kNotFound, "Authorization server metadata discovery failed for every RFC8414/OIDC candidate endpoint");
  }

  result.selectedScopes = selectScopesForAuthorization(result.bearerChallenges, result.protectedResourceMetadata);
  return result;
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, bugprone-argument-comment, misc-const-correctness, performance-unnecessary-value-param, performance-no-automatic-move,
// hicpp-move-const-arg, performance-move-const-arg, misc-include-cleaner, bugprone-unchecked-optional-access)

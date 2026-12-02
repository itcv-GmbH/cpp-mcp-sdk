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

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <jsoncons/json.hpp>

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
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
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

auto originOfUrl(std::string_view url) -> std::optional<std::string>
{
  const std::optional<ParsedAbsoluteUrl> parsed = parseHttpUrl(url);
  if (!parsed.has_value())
  {
    return std::nullopt;
  }
  return originOf(*parsed);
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
    const std::size_t comma = remaining.find(',');
    const std::string directive = mcp::detail::toLowerAscii(mcp::detail::trimAsciiWhitespace(remaining.substr(0, comma)));
    remaining = comma == std::string_view::npos ? std::string_view {} : remaining.substr(comma + 1);

    if (directive == "no-store")
    {
      policy.store = false;
    }
    else if (directive == "no-cache")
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
        seconds = std::min((seconds * kDecimalBase) + (digit - '0'), kMaxAgeCapSeconds);
      }
      policy.maxAge = std::chrono::seconds(seconds);
    }
  }
  return policy;
}

auto freshUntil(const CachePolicy &policy, Clock::time_point now) -> Clock::time_point
{
  if (policy.alwaysRevalidate || !policy.maxAge.has_value())
  {
    return now;
  }
  return now + *policy.maxAge;
}

auto resolveHostWithSystemDns(std::string_view host) -> std::vector<std::string>
{
  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::resolver resolver(ioContext);
  boost::system::error_code error;
  const auto endpoints = resolver.resolve(host, std::string_view {}, error);
  if (error)
  {
    fail(ServerCardErrorCode::kHttpFailure, "could not resolve host " + std::string(host));
  }

  std::vector<std::string> addresses;
  for (const auto &endpoint : endpoints)
  {
    addresses.push_back(endpoint.endpoint().address().to_string());
  }
  return addresses;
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

auto defaultHttpFetcher(const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
{
  transport::http::HttpClientOptions options;
  options.endpointUrl = request.url;
  options.tls.verifyPeer = true;
  options.requestTimeout = request.timeout;
  options.maxResponseBodyBytes = request.maxResponseBytes;
  const transport::http::HttpClientRuntime runtime(std::move(options));

  transport::http::ServerRequest runtimeRequest;
  runtimeRequest.method = transport::http::ServerRequestMethod::kGet;
  runtimeRequest.path.clear();
  for (const auth::DiscoveryHeader &header : request.headers)
  {
    runtimeRequest.headers.push_back(transport::http::Header {header.name, header.value});
  }

  const transport::http::ServerResponse runtimeResponse = runtime.execute(runtimeRequest);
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

auto resolveRemoteUrl(const Remote &remote, const std::map<std::string, std::string> &variables) -> std::string
{
  const std::string url = substitute(remote.url, [&](const std::string &name) -> std::string { return variableValue(name, remote.variables, std::nullopt, variables); });
  if (!parseHttpUrl(url).has_value())
  {
    fail(ServerCardErrorCode::kUnresolvedInput, "url: does not resolve to an absolute http(s) URL");
  }
  return url;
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
  resolved.url = resolveRemoteUrl(remote, values.variables);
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

  if (originOfUrl(resolveRemoteUrl(remote, values.variables)) != origins.back())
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

    if (url.host == "localhost"
        || (url.host.size() > std::string_view(".localhost").size() && url.host.substr(url.host.size() - std::string_view(".localhost").size()) == ".localhost"))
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

  auto checkHost(const ParsedAbsoluteUrl &url, const auth::DiscoverySecurityPolicy &policy) const -> void
  {
    if (!checkHostWithoutDns(url, policy))
    {
      return;
    }

    const std::vector<std::string> addresses = options.dnsResolver ? options.dnsResolver(url.host) : resolveHostWithSystemDns(url.host);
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

  auto send(const auth::DiscoveryHttpRequest &request) const -> auth::DiscoveryHttpResponse
  {
    try
    {
      return options.httpFetcher ? options.httpFetcher(request) : defaultHttpFetcher(request);
    }
    catch (const ServerCardError &)
    {
      throw;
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
      checkHost(*current, policy);

      auth::DiscoveryHttpRequest request;
      request.method = "GET";
      request.url = exchange.urlChain.back();
      request.headers = headers;
      request.timeout = timeLeft(deadline, policy.requestTimeout);
      request.maxResponseBytes = options.maxDocumentBytes;
      exchange.response = send(request);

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
      const std::optional<std::string> cacheControl = headerValue(exchange.response.headers, "Cache-Control");

      if (exchange.response.statusCode == kStatusNotModified && cached.has_value())
      {
        if (exchange.urlChain != cached->card.urlChain())
        {
          // The validator was answered along another path than the one the
          // cached bytes came from: refetch so the provenance is the actual one.
          const std::scoped_lock lock(mutex);
          cache.erase(cardUrl);
          allowConditional = false;
          continue;
        }

        if (cacheControl.has_value())
        {
          cached->policy = parseCacheControl(cacheControl);
        }
        if (std::optional<std::string> etag = headerValue(exchange.response.headers, "ETag"); etag.has_value())
        {
          cached->card = ServerCardClient::withProvenance(cached->card.card(), cached->card.urlChain(), /*inlineCatalogEntry=*/false, std::move(etag));
        }
        cached->freshUntil = freshUntil(cached->policy, now());
        {
          const std::scoped_lock lock(mutex);
          storeLocked(cardUrl, *cached);
        }
        return cached->card;
      }

      if (exchange.response.statusCode != kStatusOk)
      {
        fail(ServerCardErrorCode::kHttpFailure, "GET " + cardUrl + " answered HTTP " + std::to_string(exchange.response.statusCode));
      }

      RetrievedServerCard retrieved = ServerCardClient::withProvenance(
        ServerCard::parse(exchange.response.body), std::move(exchange.urlChain), /*inlineCatalogEntry=*/false, headerValue(exchange.response.headers, "ETag"));

      const CachePolicy policy = parseCacheControl(cacheControl);
      const Clock::time_point fresh = freshUntil(policy, now());
      {
        const std::scoped_lock lock(mutex);
        if (policy.store && (retrieved.etag().has_value() || fresh > requestTime))
        {
          storeLocked(cardUrl, CacheEntry {retrieved, policy, fresh, 0});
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

    Json catalog;
    try
    {
      catalog = Json::parse(exchange.response.body);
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
  if (domain.empty() || domain.find_first_of("/?#@\\") != std::string_view::npos || containsControl(domain) || domain.find(' ') != std::string_view::npos)
  {
    fail(ServerCardErrorCode::kInvalidArgument, "not a domain name: " + std::string(domain));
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

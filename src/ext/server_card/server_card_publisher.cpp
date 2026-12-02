#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/server_card/server_card_publisher.hpp"

#include <boost/asio/ip/address.hpp>
#include <jsoncons/json.hpp>

#include "mcp/detail/ascii.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/ext/server_card/input.hpp"
#include "mcp/ext/server_card/key_value_input.hpp"
#include "mcp/ext/server_card/remote.hpp"
#include "mcp/ext/server_card/server_card.hpp"
#include "mcp/ext/server_card/server_card_error.hpp"
#include "mcp/ext/server_card/server_card_publisher_options.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/server_factory.hpp"
#include "mcp/server/streamable_http_server_runner_options.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_route.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"

namespace mcp::ext::server_card
{

namespace
{

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

using Problems = std::vector<std::string>;
namespace http = transport::http;

constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusNotModified = 304;
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr unsigned kHexDigitBits = 4U;
constexpr std::uint64_t kHexDigitMask = 0xFU;
constexpr std::size_t kFnvHexDigits = 16;

// docs/discovery.md, "CORS Requirements".
constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kCorsHeaders = {
  {
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET"},
    {"Access-Control-Allow-Headers", "Content-Type, If-None-Match"},
    {"Access-Control-Expose-Headers", "ETag"},
  },
};

/// Header names whose literal values are credentials.
constexpr std::array<std::string_view, 5> kCredentialHeaders = {"authorization", "proxy-authorization", "cookie", "x-api-key", "api-key"};

/// Query parameter names that carry credentials.
constexpr std::array<std::string_view, 10> kCredentialQueryParameters = {
  "access_token",
  "id_token",
  "refresh_token",
  "token",
  "api_key",
  "apikey",
  "api-key",
  "client_secret",
  "password",
  "secret",
};

/// Host name suffixes reserved for local or internal use (RFC 6761, RFC 6762,
/// RFC 8375, ICANN `.internal`).
constexpr std::array<std::string_view, 4> kInternalHostSuffixes = {".localhost", ".local", ".internal", ".home.arpa"};

auto hexDigits(std::uint64_t value, std::size_t digits) -> std::string
{
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string text(digits, '0');
  for (std::size_t index = digits; index > 0; --index)
  {
    text[index - 1] = kHex[value & kHexDigitMask];
    value >>= kHexDigitBits;
  }
  return text;
}

/// Strong entity tag: FNV-1a (64 bit) of the exact body plus its length. The
/// tag is opaque (discovery.md); it changes whenever the bytes change.
auto strongEtag(std::string_view body) -> std::string
{
  std::uint64_t hash = kFnvOffsetBasis;
  for (const char character : body)
  {
    hash ^= static_cast<unsigned char>(character);
    hash *= kFnvPrime;
  }
  return "\"" + hexDigits(hash, kFnvHexDigits) + "-" + std::to_string(body.size()) + "\"";
}

/// RFC 9110 section 13.1.2: If-None-Match uses the weak comparison, "*"
/// matches any current representation.
auto ifNoneMatchMatches(const http::HeaderList &headers, std::string_view etag) -> bool
{
  for (const http::Header &header : headers)
  {
    if (!mcp::detail::equalsIgnoreCaseAscii(header.name, "If-None-Match"))
    {
      continue;
    }

    std::string_view remaining = header.value;
    while (!remaining.empty())
    {
      const std::size_t comma = remaining.find(',');
      std::string_view candidate = mcp::detail::trimAsciiWhitespace(remaining.substr(0, comma));
      remaining = comma == std::string_view::npos ? std::string_view {} : remaining.substr(comma + 1);

      if (candidate == "*")
      {
        return true;
      }
      if (candidate.substr(0, 2) == "W/")
      {
        candidate.remove_prefix(2);
      }
      if (candidate == etag)
      {
        return true;
      }
    }
  }
  return false;
}

auto serveDocument(const std::string &body, const std::string &etag, std::string_view mediaType, const std::string &cacheControl, const http::ServerRequest &request)
  -> http::ServerResponse
{
  http::ServerResponse response;
  for (const auto &[name, value] : kCorsHeaders)
  {
    http::setHeader(response.headers, name, std::string(value));
  }
  http::setHeader(response.headers, "Cache-Control", cacheControl);
  http::setHeader(response.headers, "ETag", etag);

  if (ifNoneMatchMatches(request.headers, etag))
  {
    response.statusCode = kStatusNotModified;
    return response;
  }

  response.statusCode = kStatusOk;
  http::setHeader(response.headers, http::kHeaderContentType, std::string(mediaType));
  response.body = body;
  return response;
}

auto corsPreflightHeaders() -> http::HeaderList
{
  http::HeaderList headers;
  for (const auto &[name, value] : kCorsHeaders)
  {
    headers.push_back(http::Header {std::string(name), std::string(value)});
  }
  return headers;
}

auto isTemplateReference(std::string_view text) -> bool
{
  const std::size_t open = text.find('{');
  return open != std::string_view::npos && text.find('}', open) != std::string_view::npos;
}

/// The `{identifier}` placeholders of a remote URL or header value template.
auto templateVariables(std::string_view text) -> std::vector<std::string>
{
  const auto isIdentifier = [](std::string_view name) -> bool
  {
    const auto isLetter = [](char character) -> bool { return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_'; };
    return !name.empty() && isLetter(name.front())
      && std::all_of(name.begin(), name.end(), [&isLetter](char character) -> bool { return isLetter(character) || (character >= '0' && character <= '9'); });
  };

  std::vector<std::string> names;
  std::size_t open = text.find('{');
  while (open != std::string_view::npos)
  {
    const std::size_t close = text.find('}', open);
    if (close == std::string_view::npos)
    {
      break;
    }
    const std::string_view name = text.substr(open + 1, close - open - 1);
    if (isIdentifier(name))
    {
      names.emplace_back(name);
    }
    open = text.find('{', close + 1);
  }
  return names;
}

/// @p host (lowercased) is a reserved or single-label name; a trailing dot
/// (absolute DNS name) does not change that.
auto isInternalHostName(std::string_view host) -> bool
{
  if (host == "localhost" || host.find('.') == std::string_view::npos)
  {
    return true;
  }

  return std::any_of(kInternalHostSuffixes.begin(),
                     kInternalHostSuffixes.end(),
                     [host](std::string_view suffix) -> bool { return host.size() > suffix.size() && host.substr(host.size() - suffix.size()) == suffix; });
}

/// Flags credential query parameters in the query of @p url (up to the
/// fragment), whether or not the URL parses: templated hosts and ports do not.
auto checkQuery(std::string_view url, const std::string &path, Problems &problems) -> void
{
  const std::string_view beforeFragment = url.substr(0, url.find('#'));
  const std::size_t questionMark = beforeFragment.find('?');
  if (questionMark == std::string_view::npos)
  {
    return;
  }

  std::string_view query = beforeFragment.substr(questionMark + 1);
  while (!query.empty())
  {
    const std::size_t ampersand = query.find('&');
    const std::string_view pair = query.substr(0, ampersand);
    const std::string key = mcp::detail::toLowerAscii(pair.substr(0, pair.find('=')));
    if (std::find(kCredentialQueryParameters.begin(), kCredentialQueryParameters.end(), key) != kCredentialQueryParameters.end())
    {
      std::string problem = path;
      problem += ": query parameter \"";
      problem += key;
      problem += "\" carries a credential";
      problems.push_back(std::move(problem));
    }
    query = ampersand == std::string_view::npos ? std::string_view {} : query.substr(ampersand + 1);
  }
}

/// Flags credentials (user information, credential query parameters) in an
/// http(s) or template-led URL and, unless @p allowPrivate, internal hosts in
/// an http(s) URL. Other schemes (data: icons) carry no host to judge.
auto checkUrl(std::string_view url, const std::string &path, bool allowPrivate, Problems &problems) -> void
{
  const std::string lowered = mcp::detail::toLowerAscii(url);
  const std::size_t schemeEnd = lowered.find("://");
  const bool templateLed = !url.empty() && url.front() == '{';
  const bool http = schemeEnd != std::string::npos && (lowered.substr(0, schemeEnd) == "http" || lowered.substr(0, schemeEnd) == "https");
  if (!templateLed && !http)
  {
    return;
  }

  if (schemeEnd != std::string::npos)
  {
    const std::string_view afterScheme = url.substr(schemeEnd + 3);
    if (afterScheme.substr(0, afterScheme.find_first_of("/?#")).find('@') != std::string_view::npos)
    {
      problems.push_back(path + ": must not carry user information (credentials)");
      return;
    }
  }

  checkQuery(url, path, problems);

  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = http ? mcp::detail::parseAbsoluteUrl(url) : std::nullopt;
  if (allowPrivate || !parsed.has_value() || isTemplateReference(parsed->host))
  {
    return;
  }

  // "localhost." and "10.0.0.1." name the same hosts as without the dot.
  std::string_view host = parsed->host;
  while (!host.empty() && host.back() == '.')
  {
    host.remove_suffix(1);
  }

  boost::system::error_code addressError;
  const boost::asio::ip::address address = boost::asio::ip::make_address(host, addressError);
  if (!addressError)
  {
    if (mcp::detail::isBlockedAddress(address))
    {
      problems.push_back(path + ": points at a private or local address");
    }
    return;
  }

  if (isInternalHostName(host))
  {
    problems.push_back(path + ": points at an internal host name");
  }
}

/// A secret input, or a variable a credential header refers to (@p kind),
/// never carries a literal value or a default.
auto checkNoLiteral(const Input &input, const std::string &path, std::string_view kind, Problems &problems) -> void
{
  if (input.defaultValue.has_value())
  {
    problems.push_back(path + ": " + std::string(kind) + " must not carry a default");
  }
  if (input.value.has_value() && !isTemplateReference(*input.value))
  {
    problems.push_back(path + ": " + std::string(kind) + " must not carry a literal value");
  }
}

/// `<base>["<name>"]`, the JSON path of an input in a map.
auto inputPath(const std::string &base, const std::string &name) -> std::string
{
  std::string path = base;
  path += "[\"";
  path += name;
  path += "\"]";
  return path;
}

auto checkInputs(const std::optional<std::map<std::string, Input>> &inputs, const std::string &path, Problems &problems) -> void
{
  if (!inputs.has_value())
  {
    return;
  }

  for (const auto &[name, input] : *inputs)
  {
    if (input.isSecret == true)
    {
      checkNoLiteral(input, inputPath(path, name), "a secret input", problems);
    }
  }
}

auto findInput(const std::optional<std::map<std::string, Input>> &inputs, const std::string &name) -> const Input *
{
  if (!inputs.has_value())
  {
    return nullptr;
  }
  const auto found = inputs->find(name);
  return found == inputs->end() ? nullptr : &found->second;
}

/// The variables a credential header's value refers to are credentials too,
/// whatever their `isSecret`: `Bearer {token}` with a literal `token` default
/// publishes the token. Looked up as resolveRemote() does: the header's own
/// variables first, then the remote's. Secret ones are checked already.
auto checkCredentialVariables(const Remote &remote, const KeyValueInput &header, const std::string &remotePath, const std::string &headerPath, Problems &problems) -> void
{
  if (!header.value.has_value())
  {
    return;
  }

  std::vector<std::string> checked;
  for (const std::string &name : templateVariables(*header.value))
  {
    if (std::find(checked.begin(), checked.end(), name) != checked.end())
    {
      continue;
    }
    checked.push_back(name);

    const Input *own = findInput(header.variables, name);
    const Input *definition = own != nullptr ? own : findInput(remote.variables, name);
    if (definition != nullptr && definition->isSecret != true)
    {
      checkNoLiteral(*definition, inputPath((own != nullptr ? headerPath : remotePath) + ".variables", name), "a variable of a credential header", problems);
    }
  }
}

auto disclosureProblems(const ServerCard &card, bool allowPrivate) -> Problems  // NOLINT(readability-function-cognitive-complexity)
{
  Problems problems;
  if (card.websiteUrl().has_value())
  {
    checkUrl(*card.websiteUrl(), "websiteUrl", allowPrivate, problems);
  }
  if (card.repository().has_value())
  {
    checkUrl(card.repository()->url, "repository.url", allowPrivate, problems);
  }
  for (std::size_t index = 0; index < card.icons().size(); ++index)
  {
    checkUrl(card.icons()[index].src(), "icons[" + std::to_string(index) + "].src", allowPrivate, problems);
  }

  for (std::size_t index = 0; index < card.remotes().size(); ++index)
  {
    const Remote &remote = card.remotes()[index];
    const std::string path = "remotes[" + std::to_string(index) + "]";
    checkUrl(remote.url, path + ".url", allowPrivate, problems);
    checkInputs(remote.variables, path + ".variables", problems);

    if (!remote.headers.has_value())
    {
      continue;
    }

    for (std::size_t headerIndex = 0; headerIndex < remote.headers->size(); ++headerIndex)
    {
      const KeyValueInput &header = (*remote.headers)[headerIndex];
      const std::string headerPath = path + ".headers[" + std::to_string(headerIndex) + "]";
      if (header.isSecret == true)
      {
        checkNoLiteral(header, headerPath, "a secret input", problems);
      }
      checkInputs(header.variables, headerPath + ".variables", problems);

      const std::string lowered = mcp::detail::toLowerAscii(header.name);
      const bool credentialName = std::find(kCredentialHeaders.begin(), kCredentialHeaders.end(), lowered) != kCredentialHeaders.end();
      if (header.isSecret != true && credentialName)
      {
        if (header.value.has_value() && !isTemplateReference(*header.value))
        {
          problems.push_back(headerPath + ": a literal " + header.name + " value is a credential");
        }
        if (header.defaultValue.has_value())
        {
          problems.push_back(headerPath + ": a default " + header.name + " value is a credential");
        }
      }
      if (header.isSecret == true || credentialName)
      {
        checkCredentialVariables(remote, header, path, headerPath, problems);
      }
    }
  }
  return problems;
}

auto cardRoutePath(std::string_view endpointPath) -> std::string
{
  std::string path(endpointPath);
  while (!path.empty() && path.back() == '/')
  {
    path.pop_back();
  }
  return path + std::string(kServerCardPathSuffix);
}

auto supportedVersions() -> std::vector<std::string>
{
  return {sdk::kSupportedProtocolVersions.begin(), sdk::kSupportedProtocolVersions.end()};
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)

}  // namespace

struct ServerCardPublisher::State
{
  ServerCard card;
  ServerCardPublisherOptions options;
  std::string body;
  std::string etag;
  std::string catalogBody;
  std::string catalogEtag;
};

ServerCardPublisher::ServerCardPublisher(ServerCard card, ServerCardPublisherOptions options)
{
  Problems disclosure = disclosureProblems(card, options.allowPrivateAddresses);
  if (options.catalogCardUrl.has_value())
  {
    const std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(*options.catalogCardUrl);
    if (!parsed.has_value() || (parsed->scheme != "https" && parsed->scheme != "http"))
    {
      throw ServerCardError(ServerCardErrorCode::kInvalidArgument, {"catalogCardUrl: must be an absolute http(s) URL"});
    }
    checkUrl(*options.catalogCardUrl, "catalogCardUrl", options.allowPrivateAddresses, disclosure);
  }
  if (!disclosure.empty())
  {
    throw ServerCardError(ServerCardErrorCode::kDisclosure, std::move(disclosure));
  }

  if (options.publishAiCatalog && options.catalogEntryIdentifier.empty())
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidArgument, {"catalogEntryIdentifier: required when publishing an AI Catalog"});
  }

  auto state = std::make_shared<State>(State {std::move(card), std::move(options), {}, {}, {}, {}});
  state->body = state->card.serialize();
  state->etag = strongEtag(state->body);

  if (state->options.publishAiCatalog)
  {
    jsoncons::json entry = jsoncons::json::object();
    entry["identifier"] = state->options.catalogEntryIdentifier;
    entry["type"] = std::string(kServerCardMediaType);
    if (state->options.catalogCardUrl.has_value())
    {
      entry["url"] = *state->options.catalogCardUrl;
    }
    else
    {
      entry["data"] = state->card.toJson();
    }

    jsoncons::json catalog = jsoncons::json::object();
    catalog["specVersion"] = std::string(kAiCatalogSpecVersion);
    catalog["entries"] = jsoncons::json::array();
    catalog["entries"].push_back(std::move(entry));
    catalog.dump(state->catalogBody);
    state->catalogEtag = strongEtag(state->catalogBody);
  }

  state_ = std::move(state);
}

auto ServerCardPublisher::card() const noexcept -> const ServerCard &
{
  return state_->card;
}

auto ServerCardPublisher::etag() const noexcept -> const std::string &
{
  return state_->etag;
}

auto ServerCardPublisher::verifyConsistency(const server::Server &server) const -> void
{
  const std::optional<lifecycle::session::Implementation> &serverInfo = server.configuration().serverInfo;
  const lifecycle::session::Implementation identity = serverInfo.value_or(lifecycle::session::Implementation(state_->card.name(), state_->card.version()));
  Problems contradictions = state_->card.contradictions(identity, supportedVersions());
  if (!contradictions.empty())
  {
    throw ServerCardError(ServerCardErrorCode::kContradiction, std::move(contradictions));
  }
}

auto ServerCardPublisher::routes(const server::Server &server, std::string_view endpointPath) const -> std::vector<transport::http::HttpRoute>
{
  verifyConsistency(server);

  std::vector<http::HttpRoute> routes;

  http::HttpRoute cardRoute;
  cardRoute.path = cardRoutePath(endpointPath);
  cardRoute.servedBeforeAuthorization = true;
  cardRoute.optionsResponseHeaders = corsPreflightHeaders();
  cardRoute.handler = [state = state_](const http::ServerRequest &request) -> http::ServerResponse
  { return serveDocument(state->body, state->etag, kServerCardMediaType, state->options.cacheControl, request); };
  routes.push_back(std::move(cardRoute));

  if (state_->options.publishAiCatalog)
  {
    http::HttpRoute catalogRoute;
    catalogRoute.path = std::string(kAiCatalogPath);
    catalogRoute.servedBeforeAuthorization = true;
    catalogRoute.optionsResponseHeaders = corsPreflightHeaders();
    catalogRoute.handler = [state = state_](const http::ServerRequest &request) -> http::ServerResponse
    { return serveDocument(state->catalogBody, state->catalogEtag, kAiCatalogMediaType, state->options.cacheControl, request); };
    routes.push_back(std::move(catalogRoute));
  }

  return routes;
}

auto ServerCardPublisher::attach(server::StreamableHttpServerRunnerOptions &options, const server::ServerFactory &factory) const -> void
{
  if (!factory)
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidArgument, {"factory: must not be empty"});
  }

  const std::shared_ptr<server::Server> server = factory();
  if (!server)
  {
    throw ServerCardError(ServerCardErrorCode::kInvalidArgument, {"factory: returned no server"});
  }

  std::vector<http::HttpRoute> added = routes(*server, options.transportOptions.http.endpoint.path);
  options.routes.insert(options.routes.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
}

}  // namespace mcp::ext::server_card

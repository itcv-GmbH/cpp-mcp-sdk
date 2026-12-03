// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>

#include "mcp/auth/client_authentication_method.hpp"
#include "mcp/auth/client_credentials_store.hpp"
#include "mcp/auth/client_id_metadata_document_configuration.hpp"
#include "mcp/auth/client_registration_error.hpp"
#include "mcp/auth/client_registration_header.hpp"
#include "mcp/auth/client_registration_http_request.hpp"
#include "mcp/auth/client_registration_http_response.hpp"
#include "mcp/auth/client_registration_result.hpp"
#include "mcp/auth/client_registration_strategy.hpp"
#include "mcp/auth/dynamic_client_registration_configuration.hpp"
#include "mcp/auth/in_memory_client_credentials_store.hpp"
#include "mcp/auth/oauth_http_security_policy.hpp"
#include "mcp/auth/pre_registered_client_configuration.hpp"
#include "mcp/auth/resolve_client_registration_request.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/blocked_address.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_address_blocked_error.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-static-definition-in-anonymous-namespace)

namespace mcp::auth
{
namespace
{

using transport::http::ServerRequestMethod;

constexpr std::uint16_t kHttpStatusOk = 200;
constexpr std::uint16_t kHttpStatusCreated = 201;
constexpr std::uint64_t kMaximumRegistrationResponseBytes = 1048576U;

struct ParsedUrl
{
  std::string scheme;
  std::string host;
  std::string path;
};
static auto validateAbsoluteUrl(std::string_view rawUrl, std::string_view fieldName, ClientRegistrationErrorCode errorCode) -> ParsedUrl
{
  const std::string_view trimmedUrl = mcp::detail::trimAsciiWhitespace(rawUrl);
  if (trimmedUrl.empty())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must not be empty");
  }

  if (mcp::detail::containsAsciiWhitespaceOrControl(trimmedUrl))
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must not contain whitespace or control characters");
  }

  if (trimmedUrl.find('#') != std::string_view::npos)
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must not contain URL fragments");
  }

  const auto parsedAbsolute = mcp::detail::parseAbsoluteUrl(trimmedUrl);
  if (!parsedAbsolute.has_value())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must be an absolute URL");
  }

  ParsedUrl parsed;
  parsed.scheme = parsedAbsolute->scheme;
  parsed.host = parsedAbsolute->host;
  parsed.path = parsedAbsolute->path.empty() ? "/" : parsedAbsolute->path;

  return parsed;
}

static auto sanitizeStringList(const std::vector<std::string> &values, std::string_view fieldName, ClientRegistrationErrorCode errorCode, bool requireNonEmpty)
  -> std::vector<std::string>
{
  std::vector<std::string> sanitized;
  for (const std::string &value : values)
  {
    const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(value);
    if (trimmed.empty())
    {
      continue;
    }

    if (mcp::detail::containsAsciiWhitespaceOrControl(trimmed))
    {
      throw ClientRegistrationError(errorCode, std::string(fieldName) + " contains invalid whitespace or control characters");
    }

    if (std::find(sanitized.begin(), sanitized.end(), trimmed) == sanitized.end())
    {
      sanitized.emplace_back(trimmed);
    }
  }

  if (requireNonEmpty && sanitized.empty())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must contain at least one value");
  }

  return sanitized;
}

static auto requireTrimmedValue(std::string_view value, std::string_view fieldName, ClientRegistrationErrorCode errorCode) -> std::string
{
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(value);
  if (trimmed.empty())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must not be empty");
  }

  if (mcp::detail::containsAsciiWhitespaceOrControl(trimmed))
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " contains invalid whitespace or control characters");
  }

  return std::string(trimmed);
}

static auto parseTokenEndpointAuthMethod(std::string_view methodText, ClientRegistrationErrorCode errorCode) -> ClientAuthenticationMethod
{
  const std::string normalized = mcp::detail::toLowerAscii(mcp::detail::trimAsciiWhitespace(methodText));
  if (normalized.empty() || normalized == "none")
  {
    return ClientAuthenticationMethod::kNone;
  }

  if (normalized == "client_secret_basic")
  {
    return ClientAuthenticationMethod::kClientSecretBasic;
  }

  if (normalized == "client_secret_post")
  {
    return ClientAuthenticationMethod::kClientSecretPost;
  }

  if (normalized == "private_key_jwt")
  {
    return ClientAuthenticationMethod::kPrivateKeyJwt;
  }

  throw ClientRegistrationError(errorCode, "Unsupported token_endpoint_auth_method: '" + std::string(methodText) + "'");
}

static auto methodRequiresClientSecret(ClientAuthenticationMethod method) -> bool
{
  return method == ClientAuthenticationMethod::kClientSecretBasic || method == ClientAuthenticationMethod::kClientSecretPost;
}

static auto parseJsonObject(std::string_view document, std::string_view context, ClientRegistrationErrorCode errorCode) -> jsonrpc::JsonValue
{
  try
  {
    jsonrpc::JsonValue parsed = jsonrpc::JsonValue::parse(std::string(document));
    if (!parsed.is_object())
    {
      throw ClientRegistrationError(errorCode, std::string(context) + " must be a JSON object");
    }

    return parsed;
  }
  catch (const ClientRegistrationError &)
  {
    throw;
  }
  catch (const std::exception &error)
  {
    throw ClientRegistrationError(errorCode, "Failed to parse " + std::string(context) + ": " + error.what());
  }
}

static auto parseOptionalStringArray(const jsonrpc::JsonValue &object, std::string_view fieldName, ClientRegistrationErrorCode errorCode, bool required, bool requireNonEmpty)
  -> std::vector<std::string>
{
  if (!object.contains(fieldName))
  {
    if (required)
    {
      throw ClientRegistrationError(errorCode, std::string(fieldName) + " must be present");
    }

    return {};
  }

  const jsonrpc::JsonValue &fieldValue = object[fieldName];  // NOLINT(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
  if (!fieldValue.is_array())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must be an array");
  }

  std::vector<std::string> values;
  for (const auto &entry : fieldValue.array_range())
  {
    if (!entry.is_string())
    {
      throw ClientRegistrationError(errorCode, std::string(fieldName) + " entries must be strings");
    }

    values.push_back(entry.as<std::string>());
  }

  return sanitizeStringList(values, fieldName, errorCode, requireNonEmpty);
}

static auto parseOptionalStringField(const jsonrpc::JsonValue &object, std::string_view fieldName, ClientRegistrationErrorCode errorCode) -> std::optional<std::string>
{
  if (!object.contains(fieldName))
  {
    return std::nullopt;
  }

  const jsonrpc::JsonValue &fieldValue = object[fieldName];  // NOLINT(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
  if (!fieldValue.is_string())
  {
    throw ClientRegistrationError(errorCode, std::string(fieldName) + " must be a string when present");
  }

  const std::string fieldText = fieldValue.as<std::string>();
  const std::string_view trimmed = mcp::detail::trimAsciiWhitespace(fieldText);
  if (trimmed.empty())
  {
    return std::nullopt;
  }

  return std::string(trimmed);
}

static auto parseRequestMethod(std::string_view method) -> ServerRequestMethod
{
  const std::string normalized = mcp::detail::toLowerAscii(mcp::detail::trimAsciiWhitespace(method));
  if (normalized == "post")
  {
    return ServerRequestMethod::kPost;
  }

  if (normalized == "get")
  {
    return ServerRequestMethod::kGet;
  }

  if (normalized == "delete")
  {
    return ServerRequestMethod::kDelete;
  }

  throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Unsupported registration HTTP method: '" + std::string(method) + "'");
}

static auto resolveRegistrationHostWithSystemDns(std::string_view host) -> std::vector<std::string>
{
  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::resolver resolver(ioContext);
  boost::system::error_code resolveError;
  const auto endpoints = resolver.resolve(host, "", resolveError);
  if (resolveError)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kNetworkFailure, "Failed to resolve registration_endpoint host: " + resolveError.message());
  }

  std::vector<std::string> addresses;
  for (const auto &endpoint : endpoints)
  {
    addresses.push_back(endpoint.endpoint().address().to_string());
  }

  std::sort(addresses.begin(), addresses.end());
  addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
  return addresses;
}

static auto validateRegistrationEndpointHostWithoutDns(std::string_view host, const OAuthHttpSecurityPolicy &policy) -> bool
{
  if (policy.allowPrivateAndLocalAddresses || (policy.allowLoopbackHttp && mcp::detail::isLoopbackHost(host)))
  {
    return false;
  }

  if (mcp::detail::isLocalhostHostName(host))
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "registration_endpoint host resolves to localhost");
  }

  boost::system::error_code addressError;
  const boost::asio::ip::address parsedAddress = boost::asio::ip::make_address(std::string(host), addressError);
  if (!addressError)
  {
    if (mcp::detail::isBlockedAddress(parsedAddress))
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "registration_endpoint resolves to a blocked private or local address");
    }

    return false;
  }

  return true;
}

static auto validateRegistrationEndpointHostStrict(std::string_view host, const OAuthHttpSecurityPolicy &policy) -> void
{
  if (!validateRegistrationEndpointHostWithoutDns(host, policy))
  {
    return;
  }

  const std::vector<std::string> resolvedAddresses = policy.dnsResolver ? policy.dnsResolver(host) : resolveRegistrationHostWithSystemDns(host);
  if (resolvedAddresses.empty())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kNetworkFailure, "registration_endpoint DNS resolution produced no addresses");
  }

  for (const std::string &resolvedAddressText : resolvedAddresses)
  {
    boost::system::error_code resolvedAddressError;
    const boost::asio::ip::address resolvedAddress = boost::asio::ip::make_address(resolvedAddressText, resolvedAddressError);
    if (resolvedAddressError)
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kNetworkFailure, "registration_endpoint DNS resolver returned an invalid address value");
    }

    if (!mcp::detail::isAllowedOutboundAddress(resolvedAddress, host, policy.allowPrivateAndLocalAddresses, policy.allowLoopbackHttp))
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "registration_endpoint DNS resolver returned a blocked private or local address");
    }
  }
}

static auto defaultHttpExecutor(const ClientRegistrationHttpRequest &request, std::string_view host, const OAuthHttpSecurityPolicy &policy, std::chrono::milliseconds timeout)
  -> ClientRegistrationHttpResponse
{
  transport::http::HttpClientOptions options;
  options.endpointUrl = request.url;
  options.tls.verifyPeer = true;
  options.requestTimeout = timeout;
  options.maxResponseBodyBytes = kMaximumRegistrationResponseBytes;
  options.dnsResolver = policy.dnsResolver;
  options.addressFilter = [requestHost = std::string(host), allowPrivate = policy.allowPrivateAndLocalAddresses, allowLoopback = policy.allowLoopbackHttp](
                            std::string_view address) -> bool { return mcp::detail::isAllowedOutboundAddressText(address, requestHost, allowPrivate, allowLoopback); };

  transport::http::ServerRequest runtimeRequest;
  runtimeRequest.method = parseRequestMethod(request.method);
  runtimeRequest.path.clear();
  runtimeRequest.body = request.body;
  for (const ClientRegistrationHeader &header : request.headers)
  {
    runtimeRequest.headers.push_back(transport::http::Header {header.name, header.value});
  }

  transport::http::ServerResponse runtimeResponse;
  try
  {
    const transport::http::HttpClientRuntime runtime(std::move(options));
    runtimeResponse = runtime.execute(runtimeRequest);
  }
  catch (const transport::http::HttpClientAddressBlockedError &error)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, std::string("Dynamic client registration request blocked: ") + error.what());
  }
  catch (const std::exception &error)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kNetworkFailure, std::string("Dynamic client registration request failed: ") + error.what());
  }

  ClientRegistrationHttpResponse response;
  response.statusCode = runtimeResponse.statusCode;
  response.body = std::move(runtimeResponse.body);
  response.headers.reserve(runtimeResponse.headers.size());
  for (transport::http::Header &header : runtimeResponse.headers)
  {
    response.headers.push_back(ClientRegistrationHeader {std::move(header.name), std::move(header.value)});
  }

  return response;
}
static auto resolvePreRegistered(const PreRegisteredClientConfiguration &configuration, std::string_view discoveredAuthorizationServerIssuer) -> ClientRegistrationResult
{
  ClientRegistrationResult result;
  result.strategy = ClientRegistrationStrategy::kPreRegistered;
  result.client.clientId = requireTrimmedValue(configuration.clientId, "pre-registered client_id", ClientRegistrationErrorCode::kInvalidInput);
  result.client.redirectUris = sanitizeStringList(configuration.redirectUris,
                                                  "pre-registered redirect_uris",
                                                  ClientRegistrationErrorCode::kInvalidInput,
                                                  /*requireNonEmpty=*/true);
  result.client.authenticationMethod = configuration.authenticationMethod;
  result.client.clientSecret = configuration.clientSecret;

  if (methodRequiresClientSecret(result.client.authenticationMethod)
      && (!result.client.clientSecret.has_value() || mcp::detail::trimAsciiWhitespace(*result.client.clientSecret).empty()))
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Pre-registered client authentication method requires a non-empty client_secret");
  }

  // Pre-registered credentials are inherently specific to the authorization server they
  // were registered with: when the configuration records that issuer, it must match the
  // authorization server indicated by protected resource metadata, otherwise the
  // credentials could silently be reused with a different authorization server.
  const std::string_view configuredIssuer =
    configuration.authorizationServerIssuer.has_value() ? mcp::detail::trimAsciiWhitespace(*configuration.authorizationServerIssuer) : std::string_view {};
  if (!configuredIssuer.empty())
  {
    const std::string_view metadataIssuer = mcp::detail::trimAsciiWhitespace(discoveredAuthorizationServerIssuer);
    if (metadataIssuer.empty() || metadataIssuer != configuredIssuer)
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput,
                                    "Pre-registered client credentials are bound to a different authorization server issuer than the discovered "
                                    "authorization server");
    }
  }

  return result;
}

static auto resolveClientIdMetadataDocument(const ClientIdMetadataDocumentConfiguration &configuration) -> ClientRegistrationResult
{
  validateClientIdMetadataDocumentClientIdUrl(configuration.clientId);

  if (mcp::detail::trimAsciiWhitespace(configuration.clientName).empty())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Client ID metadata document configuration requires client_name");
  }

  if (methodRequiresClientSecret(configuration.authenticationMethod))
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput,
                                  "Client ID metadata document registration does not support client_secret authentication methods without host-managed secrets");
  }

  ClientRegistrationResult result;
  result.strategy = ClientRegistrationStrategy::kClientIdMetadataDocument;
  result.client.clientId = std::string(mcp::detail::trimAsciiWhitespace(configuration.clientId));
  result.client.redirectUris = sanitizeStringList(configuration.redirectUris,
                                                  "Client ID metadata document redirect_uris",
                                                  ClientRegistrationErrorCode::kInvalidInput,
                                                  /*requireNonEmpty=*/true);
  result.client.authenticationMethod = configuration.authenticationMethod;
  return result;
}

static auto buildDynamicClientRegistrationPayload(const DynamicClientRegistrationConfiguration &configuration) -> std::string
{
  jsonrpc::JsonValue payload = jsonrpc::JsonValue::object();

  if (configuration.clientName.has_value())
  {
    const std::string_view trimmedClientName = mcp::detail::trimAsciiWhitespace(*configuration.clientName);
    if (trimmedClientName.empty())
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Dynamic registration client_name must not be empty when provided");
    }

    payload["client_name"] = std::string(trimmedClientName);
  }

  const std::vector<std::string> redirectUris = sanitizeStringList(configuration.redirectUris,
                                                                   "dynamic registration redirect_uris",
                                                                   ClientRegistrationErrorCode::kInvalidInput,
                                                                   /*requireNonEmpty=*/false);
  if (!redirectUris.empty())
  {
    payload["redirect_uris"] = jsonrpc::JsonValue::array();
    for (const std::string &redirectUri : redirectUris)
    {
      payload["redirect_uris"].push_back(redirectUri);
    }
  }

  payload["grant_types"] = jsonrpc::JsonValue::array();
  payload["grant_types"].push_back("authorization_code");

  payload["response_types"] = jsonrpc::JsonValue::array();
  payload["response_types"].push_back("code");

  payload["token_endpoint_auth_method"] = clientAuthenticationMethodName(configuration.authenticationMethod);

  // Required by the 2026-07-28 revision: MCP clients MUST specify an appropriate
  // OIDC application_type during Dynamic Client Registration. Defaults to "web",
  // which is the OIDC default for an omitted value; native clients should set kNative.
  payload["application_type"] = toApplicationTypeText(configuration.applicationType);

  std::string encodedPayload;
  payload.dump(encodedPayload);
  return encodedPayload;
}

static auto parseDynamicClientRegistrationResponse(const ClientRegistrationHttpResponse &response, const DynamicClientRegistrationConfiguration &configuration)
  -> ResolvedClientIdentity
{
  if (response.statusCode != kHttpStatusOk && response.statusCode != kHttpStatusCreated)
  {
    std::ostringstream stream;
    stream << "Dynamic client registration failed with HTTP status " << response.statusCode;
    throw ClientRegistrationError(ClientRegistrationErrorCode::kNetworkFailure, stream.str());
  }

  const jsonrpc::JsonValue parsedResponse = parseJsonObject(response.body, "dynamic client registration response", ClientRegistrationErrorCode::kMetadataValidation);

  if (!parsedResponse.contains("client_id") || !parsedResponse["client_id"].is_string())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Dynamic client registration response.client_id must be a string");
  }

  ResolvedClientIdentity identity;
  identity.clientId =
    requireTrimmedValue(parsedResponse["client_id"].as<std::string>(), "dynamic registration response.client_id", ClientRegistrationErrorCode::kMetadataValidation);

  identity.redirectUris = parseOptionalStringArray(parsedResponse,
                                                   "redirect_uris",
                                                   ClientRegistrationErrorCode::kMetadataValidation,
                                                   /*required=*/false,
                                                   /*requireNonEmpty=*/false);
  if (identity.redirectUris.empty())
  {
    identity.redirectUris = sanitizeStringList(configuration.redirectUris,
                                               "dynamic registration redirect_uris",
                                               ClientRegistrationErrorCode::kInvalidInput,
                                               /*requireNonEmpty=*/false);
  }

  if (identity.redirectUris.empty())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Dynamic client registration did not return redirect_uris and no defaults were configured");
  }

  const auto responseAuthMethod = parseOptionalStringField(parsedResponse, "token_endpoint_auth_method", ClientRegistrationErrorCode::kMetadataValidation);
  if (responseAuthMethod.has_value())
  {
    identity.authenticationMethod = parseTokenEndpointAuthMethod(*responseAuthMethod, ClientRegistrationErrorCode::kMetadataValidation);
  }
  else if (configuration.authenticationMethod != ClientAuthenticationMethod::kNone)
  {
    identity.authenticationMethod = configuration.authenticationMethod;
  }
  else
  {
    identity.authenticationMethod = ClientAuthenticationMethod::kNone;
  }

  if (const auto clientSecret = parseOptionalStringField(parsedResponse, "client_secret", ClientRegistrationErrorCode::kMetadataValidation); clientSecret.has_value())
  {
    identity.clientSecret = *clientSecret;
  }

  if (methodRequiresClientSecret(identity.authenticationMethod) && (!identity.clientSecret.has_value() || mcp::detail::trimAsciiWhitespace(*identity.clientSecret).empty()))
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation,
                                  "Dynamic client registration response selected a client_secret authentication method without returning client_secret");
  }

  if (const auto responseApplicationType = parseOptionalStringField(parsedResponse, "application_type", ClientRegistrationErrorCode::kMetadataValidation);
      responseApplicationType.has_value())
  {
    if (!parseApplicationType(*responseApplicationType).has_value())
    {
      throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation,
                                    "Dynamic client registration response application_type must be 'native' or 'web' when present");
    }
  }

  return identity;
}

static auto resolveDynamic(const ResolveClientRegistrationRequest &request) -> ClientRegistrationResult
{
  const auto registrationEndpoint = request.authorizationServerMetadata.registrationEndpoint;
  if (!registrationEndpoint.has_value() || mcp::detail::trimAsciiWhitespace(*registrationEndpoint).empty())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kHostInteractionRequired, "Authorization server does not advertise registration_endpoint for dynamic registration");
  }

  const ParsedUrl parsedRegistrationEndpoint = validateAbsoluteUrl(*registrationEndpoint, "registration_endpoint", ClientRegistrationErrorCode::kMetadataValidation);
  OAuthHttpSecurityPolicy effectivePolicy = request.securityPolicy;
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsedIssuer = mcp::detail::parseAbsoluteUrl(mcp::detail::trimAsciiWhitespace(request.authorizationServerMetadata.issuer));
  const bool loopbackIssuer = parsedIssuer.has_value() && (parsedIssuer->scheme == "http" || parsedIssuer->scheme == "https") && mcp::detail::isLoopbackHost(parsedIssuer->host);
  effectivePolicy.allowLoopbackHttp = effectivePolicy.allowLoopbackHttp && loopbackIssuer;

  const bool loopbackHttp = effectivePolicy.allowLoopbackHttp && parsedRegistrationEndpoint.scheme == "http" && mcp::detail::isLoopbackHost(parsedRegistrationEndpoint.host);
  const bool allowedScheme = parsedRegistrationEndpoint.scheme == "https" || (parsedRegistrationEndpoint.scheme == "http" && (!effectivePolicy.requireHttps || loopbackHttp));
  if (!allowedScheme)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "registration_endpoint must use HTTPS for dynamic client registration");
  }
  if (request.requestTimeout <= std::chrono::milliseconds::zero())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Dynamic client registration requires a positive requestTimeout");
  }

  const std::string issuer = requireTrimmedValue(request.authorizationServerMetadata.issuer, "authorization server issuer", ClientRegistrationErrorCode::kInvalidInput);

  std::shared_ptr<ClientCredentialsStore> credentialsStore = request.credentialsStore;
  if (!credentialsStore)
  {
    credentialsStore = std::make_shared<InMemoryClientCredentialsStore>();
  }

  if (const auto cachedIdentity = credentialsStore->load(issuer); cachedIdentity.has_value())
  {
    ClientRegistrationResult result;
    result.strategy = ClientRegistrationStrategy::kDynamic;
    result.client = *cachedIdentity;
    return result;
  }

  ClientRegistrationHttpRequest httpRequest;
  httpRequest.method = "POST";
  httpRequest.url = std::string(mcp::detail::trimAsciiWhitespace(*registrationEndpoint));
  httpRequest.headers.push_back(ClientRegistrationHeader {"Content-Type", "application/json"});
  httpRequest.headers.push_back(ClientRegistrationHeader {"Accept", "application/json"});
  httpRequest.body = buildDynamicClientRegistrationPayload(request.strategyConfiguration.dynamic);

  ClientRegistrationHttpResponse httpResponse;
  if (request.httpExecutor)
  {
    validateRegistrationEndpointHostStrict(parsedRegistrationEndpoint.host, effectivePolicy);
    httpResponse = request.httpExecutor(httpRequest);
  }
  else
  {
    static_cast<void>(validateRegistrationEndpointHostWithoutDns(parsedRegistrationEndpoint.host, effectivePolicy));
    httpResponse = defaultHttpExecutor(httpRequest, parsedRegistrationEndpoint.host, effectivePolicy, request.requestTimeout);
  }
  const ResolvedClientIdentity dynamicIdentity = parseDynamicClientRegistrationResponse(httpResponse, request.strategyConfiguration.dynamic);
  credentialsStore->save(issuer, dynamicIdentity);

  ClientRegistrationResult result;
  result.strategy = ClientRegistrationStrategy::kDynamic;
  result.client = dynamicIdentity;
  return result;
}

}  // namespace

auto clientAuthenticationMethodName(ClientAuthenticationMethod method) noexcept -> std::string_view
{
  switch (method)
  {
    case ClientAuthenticationMethod::kNone:
      return "none";
    case ClientAuthenticationMethod::kClientSecretBasic:
      return "client_secret_basic";
    case ClientAuthenticationMethod::kClientSecretPost:
      return "client_secret_post";
    case ClientAuthenticationMethod::kPrivateKeyJwt:
      return "private_key_jwt";
  }

  return "none";
}

ClientRegistrationError::ClientRegistrationError(ClientRegistrationErrorCode code, const std::string &message)
  : std::runtime_error(message)
  , code_(code)
{
}

auto ClientRegistrationError::code() const noexcept -> ClientRegistrationErrorCode
{
  return code_;
}

auto toApplicationTypeText(ApplicationType applicationType) -> std::string_view
{
  switch (applicationType)
  {
    case ApplicationType::kNative:
      return "native";
    case ApplicationType::kWeb:
      return "web";
  }

  return "web";
}

auto parseApplicationType(std::string_view applicationTypeText) -> std::optional<ApplicationType>
{
  const std::string normalized = mcp::detail::toLowerAscii(mcp::detail::trimAsciiWhitespace(applicationTypeText));
  if (normalized == "native")
  {
    return ApplicationType::kNative;
  }

  if (normalized == "web")
  {
    return ApplicationType::kWeb;
  }

  return std::nullopt;
}

auto InMemoryClientCredentialsStore::load(std::string_view authorizationServerIssuer) const -> std::optional<ResolvedClientIdentity>
{
  const std::scoped_lock lock(mutex_);
  const auto found = credentialsByIssuer_.find(std::string(authorizationServerIssuer));
  if (found == credentialsByIssuer_.end())
  {
    return std::nullopt;
  }

  return found->second;
}

auto InMemoryClientCredentialsStore::save(std::string authorizationServerIssuer, ResolvedClientIdentity identity) -> void
{
  const std::scoped_lock lock(mutex_);
  credentialsByIssuer_[std::move(authorizationServerIssuer)] = std::move(identity);
}

auto validateClientIdMetadataDocumentClientIdUrl(std::string_view clientIdUrl) -> void
{
  const ParsedUrl parsedClientIdUrl = validateAbsoluteUrl(clientIdUrl, "Client ID metadata document client_id", ClientRegistrationErrorCode::kInvalidInput);
  if (parsedClientIdUrl.scheme != "https")
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Client ID metadata document client_id must use HTTPS");
  }

  if (parsedClientIdUrl.path.size() <= 1)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput, "Client ID metadata document client_id URL must include a non-root path component");
  }
}

auto buildClientIdMetadataDocumentPayload(const ClientIdMetadataDocumentConfiguration &configuration) -> std::string
{
  validateClientIdMetadataDocumentClientIdUrl(configuration.clientId);

  const std::string clientName = requireTrimmedValue(configuration.clientName, "client_name", ClientRegistrationErrorCode::kInvalidInput);
  const std::vector<std::string> redirectUris = sanitizeStringList(configuration.redirectUris,
                                                                   "redirect_uris",
                                                                   ClientRegistrationErrorCode::kInvalidInput,
                                                                   /*requireNonEmpty=*/true);

  if (methodRequiresClientSecret(configuration.authenticationMethod))
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kInvalidInput,
                                  "Client ID metadata document payload generation does not support client_secret authentication methods");
  }

  jsonrpc::JsonValue payload = jsonrpc::JsonValue::object();
  payload["client_id"] = std::string(mcp::detail::trimAsciiWhitespace(configuration.clientId));
  payload["client_name"] = clientName;

  payload["redirect_uris"] = jsonrpc::JsonValue::array();
  for (const std::string &redirectUri : redirectUris)
  {
    payload["redirect_uris"].push_back(redirectUri);
  }

  payload["grant_types"] = jsonrpc::JsonValue::array();
  payload["grant_types"].push_back("authorization_code");

  payload["response_types"] = jsonrpc::JsonValue::array();
  payload["response_types"].push_back("code");

  payload["token_endpoint_auth_method"] = clientAuthenticationMethodName(configuration.authenticationMethod);

  if (configuration.clientUri.has_value())
  {
    const std::string_view trimmedClientUri = mcp::detail::trimAsciiWhitespace(*configuration.clientUri);
    if (!trimmedClientUri.empty())
    {
      payload["client_uri"] = std::string(trimmedClientUri);
    }
  }

  if (configuration.logoUri.has_value())
  {
    const std::string_view trimmedLogoUri = mcp::detail::trimAsciiWhitespace(*configuration.logoUri);
    if (!trimmedLogoUri.empty())
    {
      payload["logo_uri"] = std::string(trimmedLogoUri);
    }
  }

  std::string encodedPayload;
  payload.dump(encodedPayload);
  return encodedPayload;
}

auto validateClientIdMetadataDocumentPayload(std::string_view metadataDocumentJson, std::string_view expectedClientIdUrl) -> void
{
  validateClientIdMetadataDocumentClientIdUrl(expectedClientIdUrl);
  const jsonrpc::JsonValue parsedPayload = parseJsonObject(metadataDocumentJson, "Client ID metadata document", ClientRegistrationErrorCode::kMetadataValidation);

  if (!parsedPayload.contains("client_id") || !parsedPayload["client_id"].is_string())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Client ID metadata document.client_id must be a string");
  }

  const std::string documentClientId = parsedPayload["client_id"].as<std::string>();
  if (documentClientId != expectedClientIdUrl)
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Client ID metadata document.client_id must exactly match the hosted document URL");
  }

  validateClientIdMetadataDocumentClientIdUrl(documentClientId);

  if (!parsedPayload.contains("client_name") || !parsedPayload["client_name"].is_string())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Client ID metadata document.client_name must be a non-empty string");
  }

  const std::string documentClientName = parsedPayload["client_name"].as<std::string>();
  if (mcp::detail::trimAsciiWhitespace(documentClientName).empty())
  {
    throw ClientRegistrationError(ClientRegistrationErrorCode::kMetadataValidation, "Client ID metadata document.client_name must be a non-empty string");
  }

  static_cast<void>(parseOptionalStringArray(parsedPayload,
                                             "redirect_uris",
                                             ClientRegistrationErrorCode::kMetadataValidation,
                                             /*required=*/true,
                                             /*requireNonEmpty=*/true));

  if (const auto authMethod = parseOptionalStringField(parsedPayload, "token_endpoint_auth_method", ClientRegistrationErrorCode::kMetadataValidation); authMethod.has_value())
  {
    static_cast<void>(parseTokenEndpointAuthMethod(*authMethod, ClientRegistrationErrorCode::kMetadataValidation));
  }
}

auto resolveClientRegistration(const ResolveClientRegistrationRequest &request) -> ClientRegistrationResult
{
  if (request.strategyConfiguration.preRegistered.has_value())
  {
    return resolvePreRegistered(*request.strategyConfiguration.preRegistered, request.authorizationServerMetadata.issuer);
  }

  if (request.authorizationServerMetadata.clientIdMetadataDocumentSupported && request.strategyConfiguration.clientIdMetadataDocument.has_value())
  {
    return resolveClientIdMetadataDocument(*request.strategyConfiguration.clientIdMetadataDocument);
  }

  if (request.strategyConfiguration.dynamic.enabled && request.authorizationServerMetadata.registrationEndpoint.has_value())
  {
    return resolveDynamic(request);
  }

  throw ClientRegistrationError(ClientRegistrationErrorCode::kHostInteractionRequired,
                                "No feasible client registration strategy was available. Provide pre-registered client information, configure an HTTPS client_id metadata document "
                                "URL, or enable dynamic registration when the authorization server exposes registration_endpoint.");
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-static-definition-in-anonymous-namespace)
// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

}  // namespace mcp::auth

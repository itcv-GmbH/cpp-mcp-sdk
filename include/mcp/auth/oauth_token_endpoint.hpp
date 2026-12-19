#pragma once

#include <chrono>
#include <string>
#include <string_view>

#include <mcp/auth/authorization_server_metadata.hpp>
#include <mcp/auth/client_authentication_method.hpp>
#include <mcp/auth/oauth_client_authentication.hpp>
#include <mcp/auth/oauth_http_request_executor.hpp>
#include <mcp/auth/oauth_http_response.hpp>
#include <mcp/auth/oauth_token_http_request.hpp>
#include <mcp/auth/oauth_token_request.hpp>
#include <mcp/auth/oauth_token_result.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

inline constexpr std::string_view kGrantTypeClientCredentials = "client_credentials";
inline constexpr std::string_view kGrantTypeJwtBearer = "urn:ietf:params:oauth:grant-type:jwt-bearer";
inline constexpr std::string_view kGrantTypeTokenExchange = "urn:ietf:params:oauth:grant-type:token-exchange";
inline constexpr std::string_view kClientAssertionTypeJwtBearer = "urn:ietf:params:oauth:client-assertion-type:jwt-bearer";
/// RFC 10070 section 4 explicit type for client authentication JWTs.
inline constexpr std::string_view kClientAuthenticationJwtType = "client-authentication+jwt";

/// Chooses how `client` authenticates at the authorization server described by `metadata`.
/// Advertised methods come from token_endpoint_auth_methods_supported, or are
/// client_secret_basic alone when the field is absent (RFC 8414 section 2). An explicit
/// client.method must be advertised, have its credential, and (for private_key_jwt) use a
/// signer algorithm listed in token_endpoint_auth_signing_alg_values_supported; otherwise
/// the first advertised method the client holds a credential for wins, in the order
/// private_key_jwt, client_secret_basic, client_secret_post, then none for a client without
/// credentials. Throws OAuthClientError(kMetadataValidation or kInvalidInput) when nothing fits.
MCP_SDK_EXPORT auto selectClientAuthenticationMethod(const AuthorizationServerMetadata &metadata, const OAuthClientAuthentication &client) -> ClientAuthenticationMethod;

/// Builds a private_key_jwt client assertion (RFC 7523 section 3, RFC 10070 section 4):
/// header alg (which must be listed in token_endpoint_auth_signing_alg_values_supported),
/// kid when the signer has one, typ "client-authentication+jwt"; claims iss = sub = client
/// id, aud = metadata issuer as the sole string value (never the token endpoint), iat =
/// `issuedAt`, exp = iat + client.assertionLifetime (clamped on overflow), and a fresh random jti.
MCP_SDK_EXPORT auto buildClientAssertion(const AuthorizationServerMetadata &metadata, const OAuthClientAuthentication &client, std::chrono::system_clock::time_point issuedAt)
  -> std::string;

/// Builds the form-encoded POST for `request`: body grant_type, the grant parameters,
/// resource, scope, then the client authentication (Authorization: Basic for
/// client_secret_basic; client_id and client_secret, client_assertion_type and
/// client_assertion, or client_id alone in the body for the other methods). Validates
/// before anything is sent: HTTPS token endpoint (unless securityPolicy.requireHttps is
/// false), absolute resource without fragment, credentials bound to the metadata issuer.
/// Throws OAuthClientError.
MCP_SDK_EXPORT auto buildTokenEndpointHttpRequest(const OAuthTokenRequest &request) -> OAuthTokenHttpRequest;

/// Parses a token endpoint response. HTTP 200 must carry a JSON object with access_token
/// and token_type (RFC 6749 section 5.1); any other status with a JSON object carrying a
/// valid error code becomes an OAuthTokenErrorResponse (section 5.2). `issuer` is recorded
/// on success. Throws OAuthClientError(kInvalidTokenResponse) for anything else; the body
/// never appears in the message.
MCP_SDK_EXPORT auto parseTokenEndpointResponse(const OAuthHttpResponse &response, std::string_view issuer) -> OAuthTokenResult;

/// buildTokenEndpointHttpRequest, then executeTokenRequestWithPolicy with
/// request.securityPolicy, then parseTokenEndpointResponse with the metadata issuer.
///
/// Callable from any thread, a thread of a runtime included, and while the process exits. The
/// system DNS check of the token endpoint host (without securityPolicy.dnsResolver) runs on a
/// lookup thread of runtime::Runtime::shared() (which it creates when there is none yet), and
/// the call waits for it at most 30 seconds; once the shared runtime has ended at process exit,
/// the check runs on the calling thread and the system resolver alone bounds it. `executor`
/// runs on the calling thread.
MCP_SDK_EXPORT auto requestToken(const OAuthTokenRequest &request, const OAuthHttpRequestExecutor &executor) -> OAuthTokenResult;

}  // namespace mcp::auth

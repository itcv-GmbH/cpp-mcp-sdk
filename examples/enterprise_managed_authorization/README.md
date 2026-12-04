# enterprise_managed_authorization

Enterprise-Managed Authorization (`io.modelcontextprotocol/enterprise-managed-authorization`): an MCP client gets its access token from the user's enterprise single sign-on, without a browser redirect to the MCP server's authorization server.

Built only when the SDK is configured with `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`.

This example demonstrates `EnterpriseManagedAuthorizationProvider`. On the MCP server's `401` it:
1. discovers the server's authorization server (as for client credentials, with an exact issuer match) and checks that it is the one given with `--issuer`: the client secret is registered there and is never sent to another server;
2. asks the application for the identity assertion (here: an ID Token read from a file; the SDK performs no SSO itself);
3. exchanges it at the IdP token endpoint (RFC 8693) for an ID-JAG, with `audience` set to the authorization server's issuer and `resource` set to the MCP endpoint; the answer must have `issued_token_type` ID-JAG and `token_type` `N_A`;
4. presents the ID-JAG with the jwt-bearer grant (RFC 7523) and `resource` to get the access token.

The IdP is configured by the application (`identityProvider.issuer`, `identityProvider.tokenEndpoint`); the SDK does no IdP discovery. Refresh tokens are never used: when the access token expires the ID-JAG is presented again while it is valid, and a refused ID-JAG triggers one fresh exchange.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_enterprise_managed_authorization
```

## Run

Needs the IdP, the MCP server and its authorization server. Secrets are read from the environment. [`tests/idp_e2e/`](../../tests/idp_e2e/README.md) runs this example with Keycloak as the authorization server and a stand-in IdP, and shows a working setup.

```bash
MCP_EXAMPLE_CLIENT_SECRET=<secret at the MCP authorization server> \
MCP_EXAMPLE_IDP_CLIENT_SECRET=<secret at the IdP, optional> \
./build/ci/examples/enterprise_managed_authorization/mcp_sdk_example_enterprise_managed_authorization \
  --endpoint https://mcp.example.com/mcp \
  --client-id <client id at the MCP authorization server> \
  --issuer https://as.example.com \
  --idp-issuer https://idp.example.com \
  --idp-token-endpoint https://idp.example.com/oauth2/token \
  --idp-client-id <client id at the IdP> \
  --id-token-file id_token.txt
```

Without `MCP_EXAMPLE_IDP_CLIENT_SECRET` the IdP client authenticates as a public client (`none`). `--allow-loopback-http` accepts plain `http://` for loopback hosts only, and only when `--endpoint` is itself a loopback URL, for local test setups. On success the example prints the issuer it was authorized by and the server's tools.

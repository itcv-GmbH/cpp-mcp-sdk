# oauth_client_credentials

OAuth Client Credentials (`io.modelcontextprotocol/oauth-client-credentials`): a machine-to-machine MCP client with credentials pre-registered at the server's authorization server. No browser, no dynamic client registration.

Built only when the SDK is configured with `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`.

This example demonstrates:
- `OAuthClientCredentialsProvider`: the first MCP request goes out without a token; its `401` starts discovery (protected resource metadata, then authorization server metadata with an exact issuer match), followed by one `grant_type=client_credentials` request that always carries `resource`. The client authenticates with `client_secret_basic`/`client_secret_post` (secret) or `private_key_jwt` (`--private-key`, RS256 or ES256), chosen from the server's `token_endpoint_auth_methods_supported`.
- Issuer binding: a client secret needs `--issuer`, the authorization server it is registered with (the provider refuses a secret without one, so the resource server cannot choose who receives it). A `private_key_jwt` client may omit it and is bound to the authorization server found first. Either way, if the resource later names another server, the request fails and the credentials are not sent there.
- `connectOAuthClientCredentials()`: connects over Streamable HTTP with the provider as token source and declares the extension.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_oauth_client_credentials
```

## Run

Needs a protected MCP server and its authorization server with a registered client. The secret is read from the environment so it does not appear in the process list. [`tests/idp_e2e/`](../../tests/idp_e2e/README.md) runs this example against Keycloak and `jwt_resource_server`, and shows a working setup.

```bash
MCP_EXAMPLE_CLIENT_SECRET=<secret> ./build/ci/examples/oauth_client_credentials/mcp_sdk_example_oauth_client_credentials \
  --endpoint https://mcp.example.com/mcp --client-id <client-id> --issuer https://as.example.com [--scope <scope>]

# private_key_jwt instead of a secret (--issuer optional):
./build/ci/examples/oauth_client_credentials/mcp_sdk_example_oauth_client_credentials \
  --endpoint https://mcp.example.com/mcp --client-id <client-id> --private-key client-key.pem
```

`--allow-loopback-http` accepts plain `http://` for `localhost`, `127.0.0.0/8` and `[::1]` only, and only when `--endpoint` is itself a loopback URL, for local test setups such as the MCP conformance suite. On success the example prints the issuer it was authorized by and the server's tools.

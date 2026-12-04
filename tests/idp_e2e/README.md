# OAuth examples against a real identity provider

These tests run three examples end to end against [Keycloak](https://www.keycloak.org/), with
nothing mocked on the SDK side:

- `examples/jwt_resource_server` is the protected MCP server. It verifies Keycloak's access
  tokens through Keycloak's JWKS.
- `examples/oauth_client_credentials` gets its token from Keycloak with a client secret and
  with `private_key_jwt`.
- `examples/enterprise_managed_authorization` presents an ID-JAG to Keycloak, which acts as
  the MCP authorization server.

| CTest name | Checks |
|---|---|
| `mcp_sdk_idp_e2e_keycloak_client_credentials_secret` | Discovery, token request with a client secret, tool listing |
| `mcp_sdk_idp_e2e_keycloak_client_credentials_private_key_jwt` | The same with a signed client assertion and no pinned issuer |
| `mcp_sdk_idp_e2e_keycloak_client_credentials_wrong_secret` | Keycloak refuses the client; the example fails and prints no secret |
| `mcp_sdk_idp_e2e_keycloak_client_credentials_wrong_audience` | Keycloak issues a token for another resource; the resource server refuses it (`audience_mismatch`) |
| `mcp_sdk_idp_e2e_keycloak_enterprise_id_jag` | Token exchange at the IdP, jwt-bearer grant at Keycloak, tool listing |
| `mcp_sdk_idp_e2e_keycloak_enterprise_unknown_user` | Keycloak refuses an ID-JAG for a user it does not know |

Each test creates its own realm, configures it through Keycloak's admin REST API and deletes
it afterwards, so the tests are independent and leave the Keycloak as they found it.

## Running

Needs Docker, Python 3.9 or newer and the `openssl` command.

```bash
tests/idp_e2e/start_keycloak.sh            # Keycloak 26.8.2 on http://127.0.0.1:8080

cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake \
  -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON -DMCP_SDK_IDP_E2E_TESTS=ON
cmake --build build/ci
ctest --test-dir build/ci -C Release -L idp_e2e --output-on-failure

docker rm -f mcp-sdk-idp-e2e-keycloak
```

For another port, pass it to `start_keycloak.sh` and configure with
`-DMCP_SDK_IDP_E2E_KEYCLOAK_URL=http://127.0.0.1:<port>`. Set `MCP_SDK_IDP_E2E_VERBOSE=1` to
see each example's output.

Keycloak must be reachable on a loopback URL: the examples accept plain http only there, and
Keycloak names the URL it is called on as its issuer. The GitLab job runs Keycloak as a
service container and forwards `127.0.0.1:8080` to it with `socat`.

## What Keycloak does and does not cover

Observed with Keycloak 26.8.2:

- **Resource parameter.** Keycloak ignores the `resource` parameter (RFC 8707). The token's
  audience comes from an audience mapper on the `mcp:tools` client scope.
- **Receiving an ID-JAG** needs the experimental feature `identity-assertion-jwt`. Keycloak
  checks the signature, issuer, audience, expiry, `client_id` and the linked user. It does
  not grant the ID-JAG's `scope` claim, so `mcp:tools` is a default scope of that client.
- **Issuing an ID-JAG** is not implemented in Keycloak (keycloak/keycloak#49998 is open), and
  no other server image was found that issues one: `navikt/mock-oauth2-server` answers a
  token exchange with `issued_token_type` access token and `token_type` Bearer, which the
  SDK refuses as the specification requires. The enterprise IdP is therefore a stand-in
  inside `keycloak_e2e.py`. It checks the token exchange request the SDK sends and signs
  the ID-JAG. Replace it with Keycloak once Keycloak can issue ID-JAGs.

The tests are not part of the extension scenario registry (`tests/extensions/registry/`).

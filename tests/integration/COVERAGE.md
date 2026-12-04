# MCP Reference SDK Coverage Matrix

This document tracks the coverage of MCP protocol surface items in the SDK's
test suites, per protocol mode. The surface gate
(`tests/integration/scripts/reference_coverage_gate.py`) verifies that every
item in a mode's gated tables is mapped to at least one test; entries under
`### Pending Surface` are informational until the corresponding product work
lands, at which point they move into the gated tables with test mappings.

Mode split:
- **Legacy Mode**: the initialize/session protocol (2024-11-05 through
  2025-11-25), exercised by the existing integration suites plus the
  revision-matrix legacy lanes.
- **Stateless Mode**: the 2026-07-28 stateless core, exercised by
  `mcp_sdk_test_revision_matrix` (stateless lanes) and
  `mcp_sdk_test_modern_conformance` (modern-surface scenarios).
- **Extensions**: the extension framework, MCP Apps, the OAuth client-credentials
  and enterprise-managed authorization extensions and the built-in JWT verifier,
  exercised against the Python reference SDK `mcp==2.2.0` in both directions
  (`mcp_sdk_integration_reference_v2_ext_*`, label `integration_reference_ext`;
  scenarios in `tests/extensions/registry/*_l3.json`). Items under
  `### Known Gaps` run under the non-gating label `reference_gap`.

## Legacy Mode (2025-11-25 and earlier)

### Requests

| Protocol Item | Test Coverage |
|--------------|---------------|
| initialize | Covered |
| ping | Covered |
| tools/list | Covered |
| tools/call | Covered |
| resources/list | Covered |
| resources/read | Covered |
| resources/templates/list | Covered |
| resources/subscribe | Covered |
| resources/unsubscribe | Covered |
| prompts/list | Covered |
| prompts/get | Covered |
| logging/setLevel | Covered |
| completion/complete | Covered |
| roots/list | Covered |
| sampling/createMessage | Pending |
| elicitation/create | Pending |
| tasks/create | Covered |
| tasks/get | Covered |
| tasks/result | Pending |
| tasks/list | Covered |
| tasks/cancel | Covered |

### Notifications

| Protocol Item | Test Coverage |
|--------------|---------------|
| notifications/initialized | Covered |
| notifications/cancelled | Covered |
| notifications/progress | Pending |
| notifications/message | Covered |
| notifications/tools/list_changed | Pending |
| notifications/resources/list_changed | Pending |
| notifications/resources/updated | Covered |
| notifications/prompts/list_changed | Pending |
| notifications/roots/list_changed | Covered |
| notifications/tasks/status | Covered |
| notifications/elicitation/complete | Pending |

### Test Mapping (legacy)

reference_client_to_cpp_server_utilities: initialize, ping, logging/setLevel, notifications/message, completion/complete, tools/list, tools/call, prompts/list, prompts/get
reference_client_to_cpp_server_resources_advanced: initialize, resources/list, resources/read, resources/templates/list, resources/subscribe, resources/unsubscribe, notifications/resources/updated, notifications/resources/list_changed
reference_client_to_cpp_server_roots: initialize, roots/list, notifications/roots/list_changed, tools/list, tools/call
reference_client_to_cpp_server_tasks: initialize, tasks/create, tasks/list, tasks/get, tasks/cancel, notifications/tasks/status, notifications/cancelled, notifications/progress, tools/list, tools/call
reference_client_to_cpp_stdio_server_utilities: initialize, ping, completion/complete, notifications/initialized
reference_client_to_cpp_stdio_server_resources_advanced: resources/list, resources/read, resources/templates/list, resources/subscribe, resources/unsubscribe, notifications/resources/list_changed, notifications/resources/updated
reference_client_to_cpp_stdio_server_roots: initialize, roots/list, tools/list, tools/call, notifications/roots/list_changed
reference_client_to_cpp_stdio_server_tasks: initialize, tasks/list, tasks/get, tasks/cancel, notifications/tasks/status, notifications/cancelled
cpp_client_to_reference_server: initialize, tools/list, tools/call, resources/list, resources/read, prompts/list, prompts/get, sampling/createMessage, elicitation/create
cpp_client_to_reference_server_utilities: initialize, ping, logging/setLevel, completion/complete, notifications/message
cpp_client_to_reference_server_resources_advanced: initialize, resources/templates/list, resources/subscribe, resources/unsubscribe
cpp_client_to_reference_server_tasks: initialize, tasks/create, tasks/get, tasks/list, tasks/cancel, tasks/result, notifications/tasks/status, notifications/elicitation/complete
reference_protocol_surface_regression: notifications/tools/list_changed, notifications/prompts/list_changed
mcp_sdk_test_revision_matrix: initialize, notifications/initialized, tools/list, ping

## Stateless Mode (2026-07-28)

### Requests

| Protocol Item | Test Coverage |
|--------------|---------------|
| server/discover | Covered |
| subscriptions/listen | Covered |
| tools/list | Covered |
| tools/call | Covered |
| tasks/update | Pending |

### Notifications

| Protocol Item | Test Coverage |
|--------------|---------------|
| notifications/tasks | Covered |

### Headers

| Protocol Item | Test Coverage |
|--------------|---------------|
| Mcp-Method | Covered |
| Mcp-Name | Covered |
| Mcp-Param-{name} | Covered |
| MCP-Protocol-Version | Covered |
| MCP-Session-Id (absent for modern peers) | Covered |

### Errors

| Protocol Item | Test Coverage |
|--------------|---------------|
| -32020 HeaderMismatch | Covered |
| -32021 MissingRequiredClientCapability | Covered |
| -32022 UnsupportedProtocolVersion | Covered |

### Meta

| Protocol Item | Test Coverage |
|--------------|---------------|
| io.modelcontextprotocol/protocolVersion | Covered |
| io.modelcontextprotocol/clientCapabilities | Covered |
| io.modelcontextprotocol/clientInfo | Covered |
| io.modelcontextprotocol/serverInfo | Covered |
| io.modelcontextprotocol/logLevel | Covered |
| io.modelcontextprotocol/subscriptionId | Covered |
| resultType (complete / input_required) | Covered |
| per-request logLevel enforcement | Pending |

### Caching

| Protocol Item | Test Coverage |
|--------------|---------------|
| ttlMs | Covered |
| cacheScope | Covered |
| ttlMs/cacheScope emission on tools/list | Pending |

### Tasks

| Protocol Item | Test Coverage |
|--------------|---------------|
| io.modelcontextprotocol/tasks extension id | Covered |
| notifications/tasks status notification | Covered |
| MRTR input_required round trip (inputRequests / inputResponses) | Pending |

### Test Mapping (stateless)

mcp_sdk_test_revision_matrix: server/discover, tools/list, tools/call, MCP-Protocol-Version, MCP-Session-Id (absent for modern peers), -32022 UnsupportedProtocolVersion
mcp_sdk_test_modern_conformance: server/discover, subscriptions/listen, notifications/tasks, Mcp-Method, Mcp-Name, Mcp-Param-{name}, MCP-Protocol-Version, -32020 HeaderMismatch, -32021 MissingRequiredClientCapability, -32022 UnsupportedProtocolVersion, io.modelcontextprotocol/protocolVersion, io.modelcontextprotocol/clientCapabilities, io.modelcontextprotocol/clientInfo, io.modelcontextprotocol/serverInfo, io.modelcontextprotocol/logLevel, io.modelcontextprotocol/subscriptionId, resultType (complete / input_required), per-request logLevel enforcement, ttlMs, cacheScope, ttlMs/cacheScope emission on tools/list, io.modelcontextprotocol/tasks extension id, notifications/tasks status notification, MRTR input_required round trip (inputRequests / inputResponses), tasks/update
mcp_sdk_integration_reference_v2_client_to_cpp_server: server/discover, tools/list, tools/call, resources/list, resources/read, prompts/list, prompts/get, MCP-Protocol-Version, Mcp-Method, Mcp-Name, MCP-Session-Id (absent for modern peers), io.modelcontextprotocol/protocolVersion, io.modelcontextprotocol/clientCapabilities, io.modelcontextprotocol/clientInfo, io.modelcontextprotocol/serverInfo, resultType (complete), ttlMs, cacheScope
mcp_sdk_integration_reference_cpp_client_to_v2_server: server/discover, tools/list, tools/call, resources/list, resources/read, prompts/list, prompts/get, MCP-Protocol-Version, Mcp-Method, Mcp-Name, MCP-Session-Id (absent for modern peers), io.modelcontextprotocol/protocolVersion, io.modelcontextprotocol/clientCapabilities, io.modelcontextprotocol/clientInfo, io.modelcontextprotocol/serverInfo, resultType (complete), ttlMs, cacheScope

### Pending Surface

Rows with status Pending above are gated like any other row: they are mapped to a
test even while the corresponding product work is not complete. When the
product work lands, the status flips to Covered (and the mapped test asserts
the full contract); until then the mapping pins the currently real observable
(constants / absence semantics) so the row can never silently vanish.

## Extensions (Python reference SDK v2)

Cross-implementation only: every mapped test runs the C++ SDK against
`mcp==2.2.0` (and, for auth, the test-owned authorization server and IdP in
`python/oauth_test_server.py`). A Known Gaps row names the side at fault; its
test runs under the non-gating label `reference_gap` and never counts as
coverage for another row.

### Framework

| Protocol Item | Test Coverage |
|--------------|---------------|
| server extension advertisement (2026-07-28) | Covered |
| server extension advertisement (initialize) | Covered (C++ server; Python server is a known gap) |
| client extension declaration (2026-07-28 per request) | Covered |
| client extension declaration (initialize) | Covered |
| extension settings round trip | Covered |
| unknown extension revision refused | Covered |
| undeclared extension absent | Covered |

### Apps

| Protocol Item | Test Coverage |
|--------------|---------------|
| io.modelcontextprotocol/ui advertisement | Covered (C++ server; Python server on initialize is a known gap) |
| Apps not advertised unless enabled | Covered |
| ui:// resource read with the exact MIME type | Covered |
| _meta.ui on resource list entry and content | Covered |
| _meta.ui.resourceUri and visibility on tool | Covered |
| deprecated ui/resourceUri key absent by default | Covered |
| Apps client declaration (mimeTypes) | Covered |
| exact MIME string required for Apps support | Covered |
| tool text with and without Apps declaration | Covered |
| tools/list independent of client capability | Covered |
| typed _meta.ui parse tolerating unknown keys | Covered |

### Auth

| Protocol Item | Test Coverage |
|--------------|---------------|
| client_credentials with client_secret_basic | Covered |
| client_credentials with private_key_jwt | Covered |
| RFC 9728 discovery from the 401 challenge | Covered |
| RFC 8707 resource in every token request | Covered |
| no authorization endpoint or dynamic registration | Covered |
| oauth-client-credentials declaration and advertisement | Covered |
| enterprise-managed-authorization declaration and advertisement | Covered |
| token exchange for an ID-JAG (IdP leg) | Covered |
| jwt-bearer grant with an ID-JAG | Covered |
| ID-JAG re-presented after access token expiry | Covered |
| wrong issued_token_type refused before the jwt-bearer leg | Covered |
| expired access token re-acquired exactly once | Covered |
| 403 insufficient_scope without step-up | Covered |
| authorization failure reported on the first request | Covered |

### JWT Verifier

| Protocol Item | Test Coverage |
|--------------|---------------|
| JWT access token accepted (RS256) | Covered |
| JWT access token accepted (ES256) | Covered |
| 401 without token carries resource_metadata | Covered |
| wrong audience refused with 401 invalid_token | Covered |
| expired token refused with 401 invalid_token | Covered |
| foreign issuer refused with 401 invalid_token | Covered |
| unpublished key refused with 401 invalid_token | Covered |
| missing scope refused with 403 insufficient_scope | Covered |
| ID-JAG presented as access token refused | Covered |
| key rotation with exactly one JWKS refetch | Covered |
| withdrawn key refused after cache refresh | Covered |
| cached key accepted during JWKS outage | Covered |
| unknown key refused during JWKS outage | Covered |

### Known Gaps

| Protocol Item | Side at fault | Reference |
|--------------|---------------|-----------|
| Python server extension advertisement in initialize result | Python (mcp 2.2.0) | python-sdk#3776, fix on main only, not in 2.2.0 or 2.3.0; plan deviation DEV-2 |
| Python server Apps advertisement in initialize result | Python (mcp 2.2.0) | python-sdk#3776; plan deviation DEV-2 |
| Python stateless server sees the legacy client extension declaration | Python (mcp 2.2.0), unconfirmed | With stateless_http=True later legacy requests never see the initialize capabilities. No upstream issue covers this case and upstream may not intend to support it (a stateless server keeps nothing between requests). Related: python-sdk#3800 (open), which reports the 2026-07-28 per-request path; plan deviation DEV-2 |
| Python stateless server sees the legacy Apps declaration | Python (mcp 2.2.0), unconfirmed | Same case; related to python-sdk#3800 (open), not identical; plan deviation DEV-2 |

### Test Mapping (extensions)

mcp_sdk_integration_reference_v2_ext_framework_python_client_modern: server extension advertisement (2026-07-28), client extension declaration (2026-07-28 per request), extension settings round trip, unknown extension revision refused, undeclared extension absent
mcp_sdk_integration_reference_v2_ext_framework_python_client_legacy: server extension advertisement (initialize), client extension declaration (initialize), extension settings round trip, undeclared extension absent
mcp_sdk_integration_reference_v2_ext_framework_cpp_client_modern: server extension advertisement (2026-07-28), client extension declaration (2026-07-28 per request), extension settings round trip, unknown extension revision refused, undeclared extension absent
mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy: client extension declaration (initialize), extension settings round trip, undeclared extension absent
mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy_server_advertisement: Python server extension advertisement in initialize result
mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy_stateless_server: Python stateless server sees the legacy client extension declaration
mcp_sdk_integration_reference_v2_ext_apps_python_client_modern: io.modelcontextprotocol/ui advertisement, ui:// resource read with the exact MIME type, _meta.ui on resource list entry and content, _meta.ui.resourceUri and visibility on tool, deprecated ui/resourceUri key absent by default, Apps client declaration (mimeTypes), exact MIME string required for Apps support, tool text with and without Apps declaration, tools/list independent of client capability
mcp_sdk_integration_reference_v2_ext_apps_python_client_legacy: io.modelcontextprotocol/ui advertisement, ui:// resource read with the exact MIME type, _meta.ui on resource list entry and content, _meta.ui.resourceUri and visibility on tool, deprecated ui/resourceUri key absent by default, Apps client declaration (mimeTypes), exact MIME string required for Apps support, tool text with and without Apps declaration, tools/list independent of client capability
mcp_sdk_integration_reference_v2_ext_apps_cpp_client_modern: io.modelcontextprotocol/ui advertisement, ui:// resource read with the exact MIME type, _meta.ui on resource list entry and content, _meta.ui.resourceUri and visibility on tool, Apps client declaration (mimeTypes), tool text with and without Apps declaration, typed _meta.ui parse tolerating unknown keys
mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy: ui:// resource read with the exact MIME type, _meta.ui on resource list entry and content, _meta.ui.resourceUri and visibility on tool, Apps client declaration (mimeTypes), tool text with and without Apps declaration, typed _meta.ui parse tolerating unknown keys
mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy_server_advertisement: Python server Apps advertisement in initialize result
mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy_stateless_server: Python stateless server sees the legacy Apps declaration
mcp_sdk_integration_reference_v2_ext_auth_python_client_credentials_basic: client_credentials with client_secret_basic, RFC 9728 discovery from the 401 challenge, RFC 8707 resource in every token request, no authorization endpoint or dynamic registration, oauth-client-credentials declaration and advertisement, enterprise-managed-authorization declaration and advertisement, Apps not advertised unless enabled, JWT access token accepted (RS256), 401 without token carries resource_metadata
mcp_sdk_integration_reference_v2_ext_auth_python_private_key_jwt: client_credentials with private_key_jwt, RFC 9728 discovery from the 401 challenge, RFC 8707 resource in every token request, no authorization endpoint or dynamic registration, JWT access token accepted (RS256)
mcp_sdk_integration_reference_v2_ext_auth_python_identity_assertion: jwt-bearer grant with an ID-JAG, RFC 8707 resource in every token request, no authorization endpoint or dynamic registration, enterprise-managed-authorization declaration and advertisement, JWT access token accepted (RS256), ID-JAG presented as access token refused
mcp_sdk_integration_reference_v2_ext_auth_cpp_resource_server_negatives: JWT access token accepted (RS256), wrong audience refused with 401 invalid_token, expired token refused with 401 invalid_token, foreign issuer refused with 401 invalid_token, unpublished key refused with 401 invalid_token, missing scope refused with 403 insufficient_scope
mcp_sdk_integration_reference_v2_ext_auth_cpp_resource_server_jwks_rotation: JWT access token accepted (RS256), JWT access token accepted (ES256), key rotation with exactly one JWKS refetch, withdrawn key refused after cache refresh, cached key accepted during JWKS outage, unknown key refused during JWKS outage
mcp_sdk_integration_reference_v2_ext_auth_cpp_client_credentials: client_credentials with client_secret_basic, client_credentials with private_key_jwt, RFC 9728 discovery from the 401 challenge, RFC 8707 resource in every token request, no authorization endpoint or dynamic registration, oauth-client-credentials declaration and advertisement
mcp_sdk_integration_reference_v2_ext_auth_cpp_client_expired_token: expired access token re-acquired exactly once
mcp_sdk_integration_reference_v2_ext_auth_cpp_client_insufficient_scope: 403 insufficient_scope without step-up
mcp_sdk_integration_reference_v2_ext_auth_cpp_client_enterprise: token exchange for an ID-JAG (IdP leg), jwt-bearer grant with an ID-JAG, ID-JAG re-presented after access token expiry, wrong issued_token_type refused before the jwt-bearer leg, RFC 9728 discovery from the 401 challenge, RFC 8707 resource in every token request, no authorization endpoint or dynamic registration, enterprise-managed-authorization declaration and advertisement
mcp_sdk_integration_reference_v2_ext_auth_cpp_client_auth_failure_reporting: authorization failure reported on the first request

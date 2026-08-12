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

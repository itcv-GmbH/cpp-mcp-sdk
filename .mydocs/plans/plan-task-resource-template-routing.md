# Plan: Route `resources/read` / `resources/subscribe` for URIs matching registered resource templates

**Issue:** https://github.com/itcv-GmbH/cpp-mcp-sdk/issues/2
**Spec:** MCP 2025-11-25, Server Resources — Resource Templates

## Current State

1. `Server::registerResourceTemplate(ResourceTemplateDefinition)` (`src/server/server.cpp:484`) stores only a definition — no handler parameter.
2. `resourceTemplates_` is `std::vector<ResourceTemplateDefinition>` (`server.hpp:121`) — cannot hold a handler.
3. `Server::handleResourcesReadRequest` (`src/server/server.cpp:1102`) does exact-URI lookup against `resources_` only. It never consults `resourceTemplates_`.
4. Templates are advertised correctly via `resources/templates/list`, but reading a URI matching a template returns "resource not found".
5. `SimpleServer` (`simple_server.hpp`) has no `resourceTemplate(...)` method.
6. `ResourceReadContext` has no field for template variables.
7. `Server::handleResourcesSubscribeRequest` (`src/server/server.cpp:1249`) does the same exact-URI lookup against `resources_` only. Subscribing to a URI matching a template fails with "resource not found". `handleResourcesUnsubscribeRequest` (line 1290) is unaffected since it doesn't validate URI existence.

## Implementation Steps

### Step 1: URI template matcher utility

Create `src/server/detail/uri_template_matcher.hpp` and `src/server/detail/uri_template_matcher.cpp`.

Implement a function that matches a URI template pattern against a concrete URI, extracting single-segment `{var}` captures:

```cpp
namespace mcp::server::detail {

struct UriTemplateMatch
{
  bool matched;
  std::unordered_map<std::string, std::string> captures;
};

/**
 * Match a URI template (e.g. "retivum://entities/{tenant_id}/{entity_id}")
 * against a concrete URI (e.g. "retivum://entities/acme/123").
 *
 * Supports single-segment {var} placeholders only (each captures one path
 * segment, no '/' in the captured value).
 */
auto matchUriTemplate(std::string_view uriTemplate, std::string_view uri) -> UriTemplateMatch;

} // namespace mcp::server::detail
```

**Approach:** Split both template and URI by `/`. For each segment pair:
- If the template segment is `{var}`, record the capture (one segment only).
- Otherwise, do an exact segment comparison.
- If segment count differs or any segment doesn't match, return `matched = false`.

### Step 2: Create `RegisteredResourceTemplate` type

New header `include/mcp/server/registered_resource_template.hpp`:

```cpp
#pragma once

#include <mcp/server/resource_read_handler.hpp>
#include <mcp/server/resource_template_definition.hpp>

namespace mcp::server
{

struct RegisteredResourceTemplate
{
  ResourceTemplateDefinition definition;
  ResourceReadHandler handler;
};

} // namespace mcp::server
```

Update `include/mcp/server/server.hpp` includes to add the new header.

### Step 3: Change `resourceTemplates_` member type

In `include/mcp/server/server.hpp`:

- Change `std::vector<ResourceTemplateDefinition> resourceTemplates_` → `std::vector<RegisteredResourceTemplate> resourceTemplates_`

### Step 4: Add `templateVariables` to `ResourceReadContext`

In `include/mcp/server/resource_read_context.hpp`, add:

```cpp
#include <string>
#include <unordered_map>
// ...
std::unordered_map<std::string, std::string> templateVariables;
```

Initialize empty for exact-URI reads; populated for template-matched reads.

### Step 5: Change `registerResourceTemplate` signature

In `include/mcp/server/server.hpp`:

```cpp
auto registerResourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> void;
```

This is a **breaking change** — existing callers pass only a definition. There are currently 7 call sites (all in test/fixture code). This is Option A from the discussion (the cleaner API).

### Step 6: Update `registerResourceTemplate` / `unregisterResourceTemplate` impl

In `src/server/server.cpp`:

- `registerResourceTemplate` now validates handler is non-null, stores `RegisteredResourceTemplate{definition, handler}`.
- `unregisterResourceTemplate` adapts comparison to search `resourceTemplates_` (by `.definition.uriTemplate`).

### Step 7: Update `handleResourcesReadRequest` for template fallback

In `src/server/server.cpp`, modify the lookup logic:

1. Try exact-URI match against `resources_` (unchanged).
2. On miss, iterate `resourceTemplates_` and call `detail::matchUriTemplate` for each.
3. First match wins. If found, populate `ResourceReadContext::templateVariables` with captures and invoke the handler.
4. If no template matches, return `detail::makeResourceNotFoundResponse`.

### Step 8: Update `handleResourcesSubscribeRequest` for template URI support

In `src/server/server.cpp`, modify the existence check at `handleResourcesSubscribeRequest` (line 1267):

1. Try exact-URI match against `resources_` (unchanged).
2. On miss, iterate `resourceTemplates_` and call `detail::matchUriTemplate` for each, same as the read handler.
3. If a template matches, the URI is valid — proceed with subscription.
4. If no template matches, return `detail::makeResourceNotFoundResponse`.

`handleResourcesUnsubscribeRequest` needs no changes — it only searches `resourceSubscriptions_` by URI string and doesn't validate existence.

### Step 9: Update `handleResourceTemplatesListRequest`

Iterate `resourceTemplates_` extracting `.definition` for the response — same data flow, just accessing through `RegisteredResourceTemplate`.

### Step 10: Add `resourceTemplate` to `SimpleServer`

In `include/mcp/server/simple_server.hpp`:

```cpp
auto resourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> SimpleServer &;
```

In `src/server/simple_server.cpp`:

- Add `struct ResourceTemplateRegistration { ResourceTemplateDefinition definition; ResourceReadHandler handler; };` to `Impl`.
- Add `std::vector<ResourceTemplateRegistration> resourceTemplateRegistrations` to `Impl`.
- Wire `resourceTemplate(...)` to push to the vector.
- In `build()`, iterate and call `server->registerResourceTemplate(...)`.

### Step 11: Update existing tests

In `tests/server_test.cpp:1067`, update the `registerResourceTemplate` call to pass a handler.

### Step 12: Add new tests

In `tests/server_test.cpp`, add test cases:

- **Template read success:** Register templated resource with handler, read matching URI → verify content returned.
- **Template variable extraction:** Read URI with multiple captures, verify `templateVariables` in handler contains expected map.
- **Multiple templates, match second:** Register two templates, read URI matching the second → success with second handler's content.
- **No match:** Read URI matching no template → resource not found error.
- **Exact match priority:** Register both an exact URI resource and a template covering the same URI → exact resource handler invoked.
- **Unregister template:** `unregisterResourceTemplate` removes it from read routing.
- **Subscribe template URI:** Subscribe to a URI matching only a template → success.
- **Subscribe template URI after unregister:** Subscribe succeeds before template is unregistered, then fails after.

### Step 13: Build verification

```bash
cmake --build build/vcpkg-unix-release
ctest --test-dir build/vcpkg-unix-release -R server
```

### Call sites affected

| File | Line | Change |
|------|------|--------|
| `tests/server_test.cpp` | 1067 | Add handler param to `registerResourceTemplate` |
| `tests/client_test.cpp` | 2323 | Add handler param to `registerResourceTemplate` |
| `tests/client_test.cpp` | 2485 | Add handler param to `registerResourceTemplate` |
| `tests/integration/cpp_server_resources_advanced_fixture.cpp` | 249 | Add handler param to `registerResourceTemplate` |
| `tests/integration/cpp_stdio_server_resources_advanced_fixture.cpp` | 274 | Add handler param to `registerResourceTemplate` |
| `tests/integration/cpp_stdio_server_resources_advanced_fixture.cpp` | 283 | Add handler param to `registerResourceTemplate` |

No changes needed in `examples/` or `src/client/`.

All 7 call sites are in test/fixture code — no production callers are affected.

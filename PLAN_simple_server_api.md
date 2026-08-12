# Implementation Plan: `SimpleServer` High-Level API + Onboarding Fixes

## 1. Motivation

### Problem 1: The README quick-start does not compile

`README.md` (lines 71-117) shows an aspirational API that does not exist:

| README shows | Reality |
|---|---|
| `mcp::Server::create()` | `mcp::server::Server::create(ServerConfiguration)` |
| `CallToolResult::success(...)` | `CallToolResult` is a plain aggregate (`include/mcp/server/call_tool_result.hpp:10`) with no factories |
| `ctx.arguments["message"].asString()` | jsoncons API is `.as<std::string>()` |
| `"..."_json` literal | Not provided by the SDK |
| `server->start()` blocks on stdio | A `StdioServerRunner` is required |

A new user copy-pasting the example hits compile errors immediately.

### Problem 2: Real boilerplate is heavy

`examples/stdio_server/main.cpp` needs **184 lines** for an echo server:

- ~15 lines hand-assembling capability structs (`ServerCapabilities` tuple constructor)
- ~10 lines of `JsonValue::object()` chaining **per tool** for the input schema
- Every user must re-implement `makeTextContent` (`main.cpp:40`)
- 3-4 lines to build each `CallToolResult` / `PromptMessage` by hand
- No convenience helpers exist anywhere in `include/` (verified by search)

### Precedent

The official TypeScript SDK ships a high-level `McpServer` (`registerTool(name, config, handler)`),
and the Python SDK ships FastMCP decorators. C++ cannot do decorators, but a wrapper class +
fluent builders achieves the same ergonomics.

### Decision (confirmed with user)

- **New high-level wrapper class** (`SimpleServer`), server-side only
- **Fix the README** quick-start with real, compiling code
- Purely additive: no breaking changes to `mcp::server::Server`

---

## 2. Target End-State

What a new user writes after this work (also the new README example):

```cpp
#include <string>

#include <mcp/schema/schema_builder.hpp>
#include <mcp/server/simple_server.hpp>

auto main() -> int
{
  auto server = mcp::server::SimpleServer::create("example", "1.0.0");

  server
    .tool("echo",
          "Echo text",
          mcp::schema::object().requiredString("text").build(),
          [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
          {
            return mcp::server::CallToolResult::text("echo: " + context.arguments["text"].as<std::string>());
          })
    .staticResource("resource://about", "about", "Server metadata", "Example simple server");

  return server.runStdio();
}
```

~20 lines instead of 184. Capabilities are inferred from registrations.

---

## 3. Design

### 3.1 Schema builder — `include/mcp/schema/schema_builder.hpp` (new, header-only)

Fluent builder producing `jsonrpc::JsonValue` JSON Schemas. No `bool` parameters
(style guide: prefer enum/distinct functions over binary bools — clang-tidy enforced).

```cpp
namespace mcp::schema
{

// Leaf schema factories: produce {"type":"..."} objects
[[nodiscard]] auto string() -> jsonrpc::JsonValue;
[[nodiscard]] auto integer() -> jsonrpc::JsonValue;
[[nodiscard]] auto number() -> jsonrpc::JsonValue;
[[nodiscard]] auto boolean() -> jsonrpc::JsonValue;
[[nodiscard]] auto array(jsonrpc::JsonValue items) -> jsonrpc::JsonValue;

class ObjectSchemaBuilder
{
public:
  // Property is optional by default; required* variants add it to "required".
  auto property(std::string name, jsonrpc::JsonValue schema) -> ObjectSchemaBuilder &;
  auto requiredProperty(std::string name, jsonrpc::JsonValue schema) -> ObjectSchemaBuilder &;

  auto string(std::string name) -> ObjectSchemaBuilder &;
  auto requiredString(std::string name) -> ObjectSchemaBuilder &;
  auto integer(std::string name) -> ObjectSchemaBuilder &;
  auto requiredInteger(std::string name) -> ObjectSchemaBuilder &;
  auto number(std::string name) -> ObjectSchemaBuilder &;
  auto requiredNumber(std::string name) -> ObjectSchemaBuilder &;
  auto boolean(std::string name) -> ObjectSchemaBuilder &;
  auto requiredBoolean(std::string name) -> ObjectSchemaBuilder &;

  auto description(std::string text) -> ObjectSchemaBuilder &;

  [[nodiscard]] auto build() const -> jsonrpc::JsonValue;

private:
  jsonrpc::JsonValue schema_ = jsonrpc::JsonValue::object();   // {"type":"object","properties":{...}}
  jsonrpc::JsonValue required_ = jsonrpc::JsonValue::array();  // appended to schema_ on build()
};

[[nodiscard]] auto object() -> ObjectSchemaBuilder;

}  // namespace mcp::schema
```

Notes:
- Header-only `inline` implementations; no `MCP_SDK_EXPORT` needed.
- `build()` omits the `"required"` key when empty.
- Member functions named `string`/`integer`/... coexist with the free factories (free ones are only used as values: `mcp::schema::string()`); if this proves confusing in review, rename members to `addString` etc.

### 3.2 Result/content factories

**`include/mcp/server/call_tool_result.hpp` (edit)** — add static factories (aggregates may have static member functions):

```cpp
[[nodiscard]] static auto text(std::string text) -> CallToolResult;        // content = [textContent(text)]
[[nodiscard]] static auto errorText(std::string message) -> CallToolResult; // same, isError = true
```

**`include/mcp/server/content_factories.hpp` (new, header-only)**:

```cpp
namespace mcp::server
{
[[nodiscard]] auto textContent(std::string_view text) -> jsonrpc::JsonValue;
// {"type":"text","text":...} — for multi-item results and prompt messages
}
```

**`include/mcp/server/prompt_message.hpp` (edit)** — add static factories:

```cpp
[[nodiscard]] static auto userText(std::string text) -> PromptMessage;
[[nodiscard]] static auto assistantText(std::string text) -> PromptMessage;
```

### 3.3 `SimpleServer` wrapper

**`include/mcp/server/simple_server.hpp` (new)** + **`src/server/simple_server.cpp` (new)**

```cpp
namespace mcp::server
{

class MCP_SDK_EXPORT SimpleServer final
{
public:
  [[nodiscard]] static auto create(std::string name, std::string version, std::optional<std::string> instructions = std::nullopt)
    -> SimpleServer;

  SimpleServer(SimpleServer &&) noexcept;
  auto operator=(SimpleServer &&) noexcept -> SimpleServer &;
  SimpleServer(const SimpleServer &) = delete;
  auto operator=(const SimpleServer &) -> SimpleServer & = delete;
  ~SimpleServer();

  // Registration (chainable). Handlers have the same signatures as Server::register*.
  auto tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolHandler handler) -> SimpleServer &;
  auto resource(ResourceDefinition definition, ResourceReadHandler handler) -> SimpleServer &;
  auto staticResource(std::string uri, std::string name, std::string description, std::string text,
                      std::string mimeType = "text/plain") -> SimpleServer &;
  auto prompt(std::string name, std::string description, std::vector<PromptArgumentDefinition> arguments, PromptHandler handler)
    -> SimpleServer &;

  // Opt-ins
  auto enableTasks() -> SimpleServer &;

  // Materialize the underlying Server (fresh instance per call; registrations applied).
  [[nodiscard]] auto build() -> std::shared_ptr<Server>;

  // Blocking stdio serving with sane defaults + exception handling. Returns process exit code.
  auto runStdio() -> int;
  auto runStdio(StdioServerRunnerOptions options) -> int;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::server
```

#### Key behaviors

- **Lazy construction**: `Impl` stores the `ServerConfiguration` seed (name/version/instructions) and a
  list of pending registrations. `build()` constructs `Server::create(configuration)` and applies them.
- **Auto-capabilities** in `build()`:
  - any tool registered → `ToolsCapability` (listChanged = true)
  - any resource → `ResourcesCapability` (listChanged = true)
  - any prompt → `PromptsCapability` (listChanged = true)
  - `enableTasks()` → `TasksCapability` (toolsCall/list/cancel = true)
  - Safe because capabilities are only read at handshake time
    (`Server::configureSessionInitialization`, `src/server/server.cpp:748`), after `build()`.
- **`runStdio()`**: constructs `StdioServerRunner` with factory `[this] { return build(); }`,
  calls `run()`, catches `std::exception` → message to stderr, returns 1; returns 0 on clean EOF.
  The lambda captures `this` by reference; safe because `run()` blocks while the caller's
  `SimpleServer` is alive.
- **PImpl + move-only**: ABI stability for shared-lib builds; copy deleted (unique handlers/state).
- **Escape hatch**: `build()` returns the real `std::shared_ptr<Server>` for advanced use
  (HTTP runner, custom transports, manual configuration).

---

## 4. File-by-File Changes

### New files

| File | Contents |
|---|---|
| `include/mcp/schema/schema_builder.hpp` | Header-only fluent JSON Schema builder (§3.1) |
| `include/mcp/server/content_factories.hpp` | Header-only `textContent(...)` (§3.2) |
| `include/mcp/server/simple_server.hpp` | `SimpleServer` class declaration (§3.3) |
| `src/server/simple_server.cpp` | `SimpleServer::Impl` + method definitions |
| `tests/schema_builder_test.cpp` | Catch2 tests `[schema][builder]` |
| `tests/server_simple_server_test.cpp` | Catch2 tests `[server][simple]` |
| `examples/simple_stdio_server/main.cpp` | §2 end-state code, slightly expanded (echo tool + about resource + one prompt) |
| `examples/simple_stdio_server/CMakeLists.txt` | `mcp_sdk_example_simple_stdio_server` target (copy `stdio_server/CMakeLists.txt` pattern) |
| `examples/simple_stdio_server/README.md` | Build/run/smoke-test instructions |

### Edited files

| File | Change |
|---|---|
| `include/mcp/server/call_tool_result.hpp` | Add `text` / `errorText` static factories (inline) |
| `include/mcp/server/prompt_message.hpp` | Add `userText` / `assistantText` static factories (inline) |
| `include/mcp/schema/all.hpp` | Add `#include <mcp/schema/schema_builder.hpp>` |
| `include/mcp/server/all.hpp` | Add includes for `content_factories.hpp`, `simple_server.hpp` |
| `CMakeLists.txt` (root) | Add `src/server/simple_server.cpp` to `MCP_SDK_SOURCES` (explicit list, ~line 71) |
| `tests/CMakeLists.txt` | `mcp_add_test(mcp_sdk_test_schema_builder schema_builder_test.cpp)` and `mcp_add_test(mcp_sdk_test_server_simple_server server_simple_server_test.cpp)` (match existing naming pattern) |
| `examples/CMakeLists.txt` | `add_subdirectory(simple_stdio_server)` |
| `README.md` | Replace server quick-start block with §2 code; verify/correct client example field access during docs phase |
| `docs/quickstart_server.md` | Add "Simplest path" section at top pointing to `examples/simple_stdio_server/`; keep runner-based sections as the full-API track |

Existing `examples/stdio_server/` stays untouched: quickstart docs reference it as the full-API example.

---

## 5. Implementation Phases

**✅ Phase 1 — Schema builder**
1. Write `include/mcp/schema/schema_builder.hpp`
2. Wire into `include/mcp/schema/all.hpp`
3. Write `tests/schema_builder_test.cpp`: leaf factories, optional vs required properties, nested `property(name, object().build())`, `description()`, `build()` omits empty `required`
4. Register test in `tests/CMakeLists.txt`; build + run

**✅ Phase 2 — Result/content/prompt factories**
1. Edit `call_tool_result.hpp`, new `content_factories.hpp`, edit `prompt_message.hpp`
2. Wire into `include/mcp/server/all.hpp`
3. Tests (fold into `tests/server_simple_server_test.cpp` or a small `tests/server_factories_test.cpp`): `text()` sets one text content item and `isError == false`; `errorText()` sets `isError == true`; `userText()` sets role `"user"` and text content

**✅ Phase 3 — `SimpleServer`**
1. Write header + `src/server/simple_server.cpp`
2. Add source to root `CMakeLists.txt`
3. Tests `tests/server_simple_server_test.cpp`:
   - auto-capabilities: tool-only server reports tools capability, no resources/prompts capability
   - `enableTasks()` adds tasks capability
   - round-trip: build server, drive initialize → tools/list → tools/call through `handleRequest` (mirror patterns from `tests/server_test.cpp`)
   - `build()` twice → two independent `Server` instances

**✅ Phase 4 — Example**
1. `examples/simple_stdio_server/` (main.cpp + CMakeLists + README)
2. `add_subdirectory` in `examples/CMakeLists.txt`
3. Build target `mcp_sdk_example_simple_stdio_server`

**✅ Phase 5 — Docs**
1. Replace `README.md` server quick-start with §2 code; sanity-check the client example against `include/mcp/client/client.hpp` and fix field/method names if broken
2. Add "Simplest path" section to `docs/quickstart_server.md`

**✅ Phase 6 — Verification** (see §7)

---

## 6. Style & Convention Checklist

- Trailing return types everywhere (`auto name() -> Type`)
- Allman braces, 2-space indent, 180 col limit, one parameter per line in wrapped declarations
- Include order: C++ stdlib → third-party → `<mcp/...>` public → `"mcp/..."` private; `.cpp` includes its own `.hpp` first in quoted form
- `[[nodiscard]]` on factories/builders; `noexcept` on trivial accessors; no `bool` toggle parameters
- `MCP_SDK_EXPORT` on `SimpleServer`; header-only helpers need no export macro
- Catch all exceptions in destructors; no raw `new`/`delete`
- Catch2 v3: `TEST_CASE("description", "[tag]")`

---

## 7. Verification

```bash
# Incremental build (20 min timeout)
cmake --build build/vcpkg-unix-release

# New tests
ctest --test-dir build/vcpkg-unix-release -R "schema_builder|simple_server" -V

# Full suite (regression check)
ctest --test-dir build/vcpkg-unix-release

# Format + lint (clang-tidy runs during build; warnings are errors)
cmake --build build/vcpkg-unix-release --target clang-format-check

# Codebase enforcement checks
python3 tools/checks/run_checks.py

# Smoke-test the example end-to-end
printf '%s\n' \
'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"manual-client","version":"0.1.0"}}}' \
'{"jsonrpc":"2.0","method":"notifications/initialized"}' \
'{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}' \
'{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}}' \
| ./build/vcpkg-unix-release/examples/simple_stdio_server/mcp_sdk_example_simple_stdio_server
```

Expected: initialize result advertises tools + resources capabilities; tools/list contains `echo`;
tools/call returns `echo: hi`.

---

## 8. Risks & Mitigations

| Risk | Mitigation |
|---|---|
| clang-tidy strictness (bool params, missing `[[nodiscard]]`) | Design avoids bool toggles; checklist in §6; treat warnings as errors, fix before commit |
| Member functions named `string` shadow-free but potentially confusing next to `std::string` | Parameters are `std::string`-qualified; fallback rename to `addString` etc. if review objects |
| Auto-capability inference diverges from explicit-config behavior | Only presence/absence is inferred; flag values copy the existing example defaults; `build()` escape hatch for full control |
| `StdioServerRunner` factory lifetime | Lambda captures `this`; `runStdio()` blocks, so `*this` outlives the runner |
| Shared-lib symbol visibility | `MCP_SDK_EXPORT` on the class; header-only helpers are `inline` |
| jsoncons API drift | All JSON manipulation patterns copied from verified working code in `examples/stdio_server/main.cpp` |

---

## 9. Out of Scope (future work)

- Client-side convenience helpers
- `SimpleServer::runHttp(...)` / OAuth presets (HTTP runner has per-session semantics that need a factory-based design)
- Output-schema/structured-content typed builders
- Code generation from MCP schema

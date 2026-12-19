# MCP Schema Pinning

This SDK validates MCP messages and tool schemas against revision-pinned MCP JSON Schemas embedded into the binary.

## Pinned Artifacts

| Revision | Local file | SHA-256 |
|---|---|---|
| `2026-07-28` | `.docs/requirements/mcp-spec-2026-07-28/schema/schema.json` | `2e3a8972df2154523045cd33e388f8856b3505cbcd7d38d048f3cd3cf6c5d937` |
| `2025-11-25` | `.docs/requirements/mcp-spec-2025-11-25/schema/schema.json` | `268a5f82ba70fd7e4b6dc4aa1e64f116f74b4d0edcb69dc046829c79dd4e97e7` |
| `ext-tasks/2026-07-28` | `.docs/requirements/ext-specs/ext-tasks/schema/2026-07-28/schema.json` | `bf30afb7ac251e3e22c037b7a685f60ef6603031b5484c0d08b1fa0bbe86d460` |

## Upstream Sources

Each URL names the upstream commit whose file is the local copy (same SHA-256):

- `https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/d1671b88867e0a533e684deadcda3d3db8a41bfa/schema/2026-07-28/schema.json`
- `https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/c4c367f9f58296a7053f5c78a52fd02bfbb56a49/schema/2025-11-25/schema.json`
- `https://raw.githubusercontent.com/modelcontextprotocol/ext-tasks/cc9aaac1047a9440b07486e38f37060bbebeef4c/schema/2026-07-28/schema.json`

## Runtime Usage

- `mcp::schema::Validator::loadPinnedMcpSchemaForRevision()` selects the modern document for `2026-07-28` and later, and the legacy document for earlier revisions.
- `loadPinnedMcpSchema()` remains the legacy loader for source compatibility.
- `mcp::schema::Validator::loadTasksExtensionSchema()` loads the embedded `io.modelcontextprotocol/tasks` (`ext-tasks/2026-07-28`) extension schema used to validate task messages and results.
- Runtime schema validation does not depend on external schema files being present on disk.
- Method-specific MCP validation uses definitions from the selected pinned schema.
- Tool `inputSchema` and `outputSchema` use JSON Schema draft 2020-12 when `$schema` is omitted; revision-specific shape rules remain enforced.
- When a pinned schema is loaded, its generated `JSONValue`, `JSONObject` and `JSONArray` definitions are replaced by their meaning in the specification's `schema.ts` (any JSON value, an object, an array), so `null` and fractional numbers in JSON-typed fields validate.

## Validation limits

The validator analyses every schema before it compiles it and refuses, with a diagnostic, schemas it cannot evaluate within bounded recursion and reference forms whose resolution it does not reproduce (see `include/mcp/schema/validator.hpp`). Instances nested deeper than 1024 levels are refused before evaluation. A schema compile that starts while the process exits is refused with "Schema compilation is unavailable while the process exits."; validation against schemas compiled before keeps working. The bounds are listed in [Concurrency and Lifetime](concurrency.md#known-limits) and the security view in [security.md](security.md#schema-validation-bounds).

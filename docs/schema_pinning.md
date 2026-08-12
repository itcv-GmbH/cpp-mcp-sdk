# MCP Schema Pinning

This SDK validates MCP messages and tool schemas against revision-pinned MCP JSON Schemas embedded into the binary.

## Pinned Artifacts

| Revision | Local file | SHA-256 |
|---|---|---|
| `2026-07-28` | `.docs/requirements/mcp-spec-2026-07-28/schema/schema.json` | `ef70b61f99b6d2e5e3b46863822eab08dff6a45bedc7a08914e0e5b133f40203` |
| `2025-11-25` | `.docs/requirements/mcp-spec-2025-11-25/schema/schema.json` | `1ffe4c5577974012f5fa02af14ea88df4b7146679df1abaaad497c8d9230ca8a` |

## Upstream Sources

- `https://raw.githubusercontent.com/modelcontextprotocol/specification/main/schema/2026-07-28/schema.json`
- `https://raw.githubusercontent.com/modelcontextprotocol/specification/main/schema/2025-11-25/schema.json`

## Runtime Usage

- `mcp::schema::Validator::loadPinnedMcpSchemaForRevision()` selects the modern document for `2026-07-28` and the legacy document for earlier revisions.
- `loadPinnedMcpSchema()` remains the legacy loader for source compatibility.
- Runtime schema validation does not depend on external schema files being present on disk.
- Method-specific MCP validation uses definitions from the selected pinned schema.
- Tool `inputSchema` and `outputSchema` use JSON Schema draft 2020-12 when `$schema` is omitted; revision-specific shape rules remain enforced.

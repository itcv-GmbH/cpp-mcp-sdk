# MCP Specification Mirror (2026-07-28)

This directory contains a pinned, local mirror of the MCP specification revision
`2026-07-28`, plus the corresponding upstream schemas.

This mirror exists so other requirements documents (e.g.
`PLAN_mcp_2026-07-28_migration.md`) can reference a stable, reviewable snapshot.

Sources (canonical):

- Spec pages: https://modelcontextprotocol.io/specification/2026-07-28/
- Schema (TypeScript, source of truth): https://github.com/modelcontextprotocol/modelcontextprotocol/blob/main/schema/2026-07-28/schema.ts
- Schema (JSON, generated): https://github.com/modelcontextprotocol/modelcontextprotocol/blob/main/schema/2026-07-28/schema.json
  (pinned commit and digests in `MANIFEST.md`)
- Extensions (included for the Tasks and extension-framework references): https://modelcontextprotocol.io/extensions/

Mirror contents:

- `MANIFEST.md` lists mirrored pages and their upstream URLs.
- `llms.txt` is a copy of https://modelcontextprotocol.io/llms.txt used as an index.
- `schema/schema.ts` and `schema/schema.json` are local copies of the upstream schemas.
- `extensions/` contains the extensions overview and Tasks extension pages,
  which are outside the core specification but referenced by it.
- `legacy/` holds the `2025-03-26` and `2025-06-18` changelogs used to build
  the compatibility matrix in `PLAN_mcp_2026-07-28_migration.md`. The full
  `2025-11-25` mirror lives at `.docs/requirements/mcp-spec-2025-11-25/`.

Completeness:

- This mirror is considered complete when every file listed in `MANIFEST.md` exists in this directory.

Notes:

- These files may include non-ASCII characters because they are direct mirrors of upstream spec content.
- If a conflict exists between a downstream plan and these mirrored sources, the upstream sources are authoritative.

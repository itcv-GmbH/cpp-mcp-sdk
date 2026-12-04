# Manifest: MCP Spec Mirror 2026-07-28

This manifest lists the files mirrored into `.docs/requirements/mcp-spec-2026-07-28/`.

## Specification pages

- `spec/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/index.md
- `spec/changelog.md` <- https://modelcontextprotocol.io/specification/2026-07-28/changelog.md
- `spec/deprecated.md` <- https://modelcontextprotocol.io/specification/2026-07-28/deprecated.md
- `spec/architecture/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/architecture/index.md

- `spec/basic/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/index.md
- `spec/basic/versioning.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/versioning.md

- `spec/basic/patterns/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/index.md
- `spec/basic/patterns/mrtr.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/mrtr.md
- `spec/basic/patterns/subscriptions.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/subscriptions.md
- `spec/basic/patterns/cancellation.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/cancellation.md
- `spec/basic/patterns/progress.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/progress.md

- `spec/basic/transports/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/index.md
- `spec/basic/transports/stdio.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/stdio.md
- `spec/basic/transports/streamable-http.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/streamable-http.md

- `spec/basic/authorization/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization/index.md
- `spec/basic/authorization/authorization-server-discovery.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization/authorization-server-discovery.md
- `spec/basic/authorization/client-registration.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization/client-registration.md
- `spec/basic/authorization/security-considerations.md` <- https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization/security-considerations.md

- `spec/client/roots.md` <- https://modelcontextprotocol.io/specification/2026-07-28/client/roots.md
- `spec/client/sampling.md` <- https://modelcontextprotocol.io/specification/2026-07-28/client/sampling.md
- `spec/client/elicitation.md` <- https://modelcontextprotocol.io/specification/2026-07-28/client/elicitation.md

- `spec/server/index.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/index.md
- `spec/server/discover.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/discover.md
- `spec/server/prompts.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/prompts.md
- `spec/server/resources.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/resources.md
- `spec/server/tools.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/tools.md

- `spec/server/utilities/caching.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/utilities/caching.md
- `spec/server/utilities/completion.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/utilities/completion.md
- `spec/server/utilities/logging.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/utilities/logging.md
- `spec/server/utilities/pagination.md` <- https://modelcontextprotocol.io/specification/2026-07-28/server/utilities/pagination.md

- `spec/schema.md` <- https://modelcontextprotocol.io/specification/2026-07-28/schema.md

## Extensions (referenced by the specification)

- `extensions/overview.md` <- https://modelcontextprotocol.io/extensions/overview.md
- `extensions/tasks.md` <- https://modelcontextprotocol.io/extensions/tasks/overview.md

## Legacy revision changelogs (compatibility matrix reference)

- `legacy/changelog-2025-03-26.md` <- https://modelcontextprotocol.io/specification/2025-03-26/changelog.md
- `legacy/changelog-2025-06-18.md` <- https://modelcontextprotocol.io/specification/2025-06-18/changelog.md

## Schemas

Refreshed on 2026-12-02 from `modelcontextprotocol/modelcontextprotocol` (formerly `modelcontextprotocol/specification`)
at `main` = `d1671b88867e0a533e684deadcda3d3db8a41bfa`. The last commit touching `schema/2026-07-28/` at that point is
`2bbace557bbf2cb5d03d6f9b48905415cd7607b0` (#3586); the refresh therefore contains #3185, #3516, #3556 and #3586.
PR #3469 changed only `schema/draft/` and is not part of the 2026-07-28 schema. Against the previous copy (fetched
2026-08-15, after `271ecc9a`), `schema.json` differs only in three `description` strings (`InvalidParamsError`,
`PrimitiveSchemaDefinition`, `Tool.inputSchema`); no validation keyword changed. `schema.ts` differs only in doc comments
and `@example` references.

- `schema/schema.ts` <- https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/d1671b88867e0a533e684deadcda3d3db8a41bfa/schema/2026-07-28/schema.ts (sha256 `862681b71ee6323250ee47741796e6c7503c1649bfdaa303748fb39323028464`)
- `schema/schema.json` <- https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/d1671b88867e0a533e684deadcda3d3db8a41bfa/schema/2026-07-28/schema.json (sha256 `2e3a8972df2154523045cd33e388f8856b3505cbcd7d38d048f3cd3cf6c5d937`)

The spec pages above were not refreshed with the schema; they are the earlier website mirror.

## Index

- `llms.txt` <- https://modelcontextprotocol.io/llms.txt

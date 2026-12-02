# Manifest: pinned extension specifications, schemas and RFCs

Normative inputs of plan section 2 (`.mydocs/plans/plan-mcp-extensions.md`), vendored by package T0.
Retrieval date for every file: 2026-12-02. GitHub files were fetched with
`gh api repos/<repo>/contents/<path>?ref=<commit>` (raw media type) at the full commit SHA given per source,
so each file is byte-identical to that commit. Every pinned commit of plan section 2 was fetchable; no substitute commit was used.
Digests are SHA-256 of the vendored bytes. Files are stored under `<source>/<upstream path>`
(Apps uses one sub-directory per commit because both commits carry a `schema.json`).

Where a local plan or SDK record disagrees with these files, these files win (plan section 2).

## Extensions framework (SEP-2133, SEP-3392, extensions overview)

- Source repository: https://github.com/modelcontextprotocol/modelcontextprotocol
- Commit: `d1671b88867e0a533e684deadcda3d3db8a41bfa` (2026-12-02T00:29:45Z, "docs: add Eve, Hermes Agent and OpenClaw to the client matrix with webhook Events support (#3613)")
- Pin: Plan section 2 pins "page as of 2026-12-02"; fetched at core `main` of the retrieval date.
- Licence: Transitional MCP licence (`framework/LICENSE`): new code and specification contributions Apache-2.0, documentation CC-BY-4.0, un-relicensed earlier contributions MIT.

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `framework/seps/2133-extensions.md` | `seps/2133-extensions.md` | `8f93fbc50b21551fd32744b0afb963955484b94e85e1561858448f30a8fad5f7` |
| `framework/seps/3392-extension-lifecycle.md` | `seps/3392-extension-lifecycle.md` | `9027d2270317df8303396d677cbe49d777e8c75590a9808f1f3c620d00b2f4fc` |
| `framework/docs/extensions/overview.mdx` | `docs/extensions/overview.mdx` | `fcdd01b41e79f5f8da36006fe59424e622e295f96e160276996c9a02efd549f0` |
| `framework/LICENSE` | `LICENSE` | `0382b0057770ca05e9c350a50aa3b1c1fea84da0bc81d723bf00b9aa841be58a` |

## Tasks (`io.modelcontextprotocol/tasks`)

- Source repository: https://github.com/modelcontextprotocol/ext-tasks
- Commit: `cc9aaac1047a9440b07486e38f37060bbebeef4c` (2026-11-04T22:09:51Z, "v0.2.3")
- Pin: Plan pin is "`main` at research date"; `main` on 2026-12-02 is `cc9aaac1` (tag v0.2.3, 2026-11-04).
- Licence: Apache-2.0 (`ext-tasks/LICENSE`).

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-tasks/specification/2026-07-28/tasks.md` | `specification/2026-07-28/tasks.md` | `5fc22b9b5ff248703927c69855f751a061c2d6170f4dc3923204452f859f91a5` |
| `ext-tasks/schema/2026-07-28/schema.json` | `schema/2026-07-28/schema.json` | `bf30afb7ac251e3e22c037b7a685f60ef6603031b5484c0d08b1fa0bbe86d460` |
| `ext-tasks/schema/2026-07-28/schema.ts` | `schema/2026-07-28/schema.ts` | `35a4ae593e60410716196773b5b63e8cb4677ddb49edc1afb8bbb43753dda4e7` |
| `ext-tasks/seps/2663-tasks-extension.md` | `seps/2663-tasks-extension.md` | `74d132a52fd6651cb57be3a3d33d656299b5e4dada41bdd476170cbb44be445e` |
| `ext-tasks/LICENSE` | `LICENSE` | `70559d215777f20bb14de53b336db2bb41fc58712f1d6f43e6a7dd2c82b1d6df` |

## MCP Apps, stable 2026-01-26 (`io.modelcontextprotocol/ui`)

- Source repository: https://github.com/modelcontextprotocol/ext-apps
- Commit: `298e884ec3f02daba085acdb02042d73bd00b355` (2026-01-26T17:31:33Z, "chore: stable spec release 2026-01-26 and SDK v1.0.0 (#362)")
- Pin: Exact plan pin `298e884e`. The generated JSON schema is `src/generated/schema.json` at the same commit.
- Licence: Transitional MCP licence (`ext-apps/*/LICENSE`): Apache-2.0 for code and specification, CC-BY-4.0 for other documentation, MIT for un-relicensed earlier contributions.

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-apps/stable-298e884e/specification/2026-01-26/apps.mdx` | `specification/2026-01-26/apps.mdx` | `ee452a7d1b9b7fb900acfeb4d6932d3963375b0f3f37d196a4b93eb80312af0e` |
| `ext-apps/stable-298e884e/src/generated/schema.json` | `src/generated/schema.json` | `4cde6b7f2f4da6149031f218fb45765dcec0105d42298ad84fdc0a075ee42518` |
| `ext-apps/stable-298e884e/LICENSE` | `LICENSE` | `0382b0057770ca05e9c350a50aa3b1c1fea84da0bc81d723bf00b9aa841be58a` |

## MCP Apps, draft

- Source repository: https://github.com/modelcontextprotocol/ext-apps
- Commit: `87bcdc8cb626d214917f7485595169d1540db61d` (2026-11-25T21:29:26Z, "fix: allow tree shaking unused Zod locales in browser bundles (#843)")
- Pin: Exact plan pin `87bcdc8`. The generated JSON schema is `src/generated/schema.json` at the same commit.
- Licence: Same transitional MCP licence; identical `LICENSE` bytes at both commits.

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-apps/draft-87bcdc8/specification/draft/apps.mdx` | `specification/draft/apps.mdx` | `9a38887ea6aaae24c97200ca41620cf5b0404aa69ed55c5bd95e48b32a84dfa1` |
| `ext-apps/draft-87bcdc8/src/generated/schema.json` | `src/generated/schema.json` | `3823abdec2ab00069420812520c20f561428e1bf328c8f61189094f5160e33d9` |
| `ext-apps/draft-87bcdc8/LICENSE` | `LICENSE` | `0382b0057770ca05e9c350a50aa3b1c1fea84da0bc81d723bf00b9aa841be58a` |

## OAuth Client Credentials and Enterprise-Managed Authorization

- Source repository: https://github.com/modelcontextprotocol/ext-auth
- Commit: `2050149c748894fa3abf2131c9a937fcd387af96` (2026-12-01T09:34:41Z, "Merge pull request #38 from modelcontextprotocol/paulc/sep3392-dpop-experimental")
- Pin: Exact plan pin `2050149c`; both stable `2026-07-28` specifications.
- Licence: MIT (`ext-auth/LICENSE`, "Copyright (c) 2025 Model Context Protocol").

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-auth/specification/stable/enterprise-managed-authorization/2026-07-28/enterprise-managed-authorization.mdx` | `specification/stable/enterprise-managed-authorization/2026-07-28/enterprise-managed-authorization.mdx` | `4e603853161fa8bf0e49c07497437fc36c5078a2c40c9c87cb7ff244d09349ce` |
| `ext-auth/specification/stable/oauth-client-credentials/2026-07-28/oauth-client-credentials.mdx` | `specification/stable/oauth-client-credentials/2026-07-28/oauth-client-credentials.mdx` | `5690dfd64fe3fc8bfedb1e0aa86bbfb56a893b90b0386a3df1f4f2f6a541d277` |
| `ext-auth/LICENSE` | `LICENSE` | `c86791c862db3e6a00c1d554f1d5ed72acaa5d56bf41e884eb864a2767d7d33a` |

## Skills (`io.modelcontextprotocol/skills`, beta)

- Source repository: https://github.com/modelcontextprotocol/ext-skills
- Commit: `c040fe23ec084fbb540390f994a50c8c75e72f7b` (2026-11-29T16:09:28Z, "Add criteria for listing implementations (#180)")
- Pin: Exact plan pin `c040fe2`.
- Licence: Apache-2.0 (`ext-skills/LICENSE`); `schema/beta/spec.LICENSE` is the transitional MCP licence that covers the core types the schema is generated from.

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-skills/specification/beta/skills.mdx` | `specification/beta/skills.mdx` | `6e33a33762783a02dc4c13c889dda5b8d7c525649012cf77da12d80c04ce6851` |
| `ext-skills/schema/beta/schema.json` | `schema/beta/schema.json` | `75895cdbf0044e8286212326122b0daf731b99904b99972e449836777b7dbc57` |
| `ext-skills/schema/beta/schema.ts` | `schema/beta/schema.ts` | `5cb23dc73080189618b00d1a744c765c0a284c8c6e8ca825e26a396e7b21f268` |
| `ext-skills/schema/beta/spec.LICENSE` | `schema/beta/spec.LICENSE` | `0382b0057770ca05e9c350a50aa3b1c1fea84da0bc81d723bf00b9aa841be58a` |
| `ext-skills/LICENSE` | `LICENSE` | `176304dd6eca2f20bba3dab7fb69def6e332ee280675a423db2c6abc141bec54` |

## Server Cards (`io.modelcontextprotocol/server-card`, beta)

- Source repository: https://github.com/modelcontextprotocol/ext-server-card
- Commit: `28db12c9b4a379489d46e49bf1bd4a991f05c9b7` (2026-11-19T00:11:33Z, "feat(schema): add Remote.extensionsInfo for server-level extension information (#55)")
- Pin: Exact plan pin `28db12c`; all nine `examples/ServerCard/**` fixtures.
- Licence: Apache-2.0 (`ext-server-card/LICENSE`).

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `ext-server-card/schema.ts` | `schema.ts` | `398d8ee5dba9fddb0ec81fb6777116dbca1345c804ecf8ee1a4549385b1f541b` |
| `ext-server-card/schema.json` | `schema.json` | `8d17e2236f975a55d06ec2e6ff38f888fe656d51550e0ee4714ead8c3f610128` |
| `ext-server-card/docs/discovery.md` | `docs/discovery.md` | `e402dc9cf1247766fbc6988418ba5fdd558dbda9c84e9e007277cbb78b159f18` |
| `ext-server-card/examples/ServerCard/invalid/bad-name-pattern.json` | `examples/ServerCard/invalid/bad-name-pattern.json` | `3596f81818bbbeece689364d7abde0024ab3056c028c739081948aaed9aed958` |
| `ext-server-card/examples/ServerCard/invalid/date-versioned-schema.json` | `examples/ServerCard/invalid/date-versioned-schema.json` | `96815bebf20c4b7b6ea31de82f2d6c23bdb4642d7343958d740dc7ce0a1d0f88` |
| `ext-server-card/examples/ServerCard/invalid/missing-name.json` | `examples/ServerCard/invalid/missing-name.json` | `da9bd30b635b3f58ae9e1ccfa22198792716a6c0cbf1a5d3adf3ad5aed5a8053` |
| `ext-server-card/examples/ServerCard/invalid/missing-schema.json` | `examples/ServerCard/invalid/missing-schema.json` | `6aa69827464545c01930344524920e10186619f294149d27952a9dc6e3afa1da` |
| `ext-server-card/examples/ServerCard/invalid/non-object-extension-info.json` | `examples/ServerCard/invalid/non-object-extension-info.json` | `7a2126014de102d577441a770421e915d90d75015f4f47e740dfbe31b00b0cd7` |
| `ext-server-card/examples/ServerCard/invalid/wrong-schema-name.json` | `examples/ServerCard/invalid/wrong-schema-name.json` | `2e71031d84e9b2f3663fc9d2762ba84acecd2f4f282d24d3f1e62a552152c1bd` |
| `ext-server-card/examples/ServerCard/valid/minimal.json` | `examples/ServerCard/valid/minimal.json` | `cbfaa438626204593dc4eae0b7d0c125cf0e925fba9ad1ee659dfd8aaf71373a` |
| `ext-server-card/examples/ServerCard/valid/remote-extensions-info.json` | `examples/ServerCard/valid/remote-extensions-info.json` | `3cae14cf158569f2dbfac2556212859e28f5344f0d1d252d45023978d00ad771` |
| `ext-server-card/examples/ServerCard/valid/templated-remote.json` | `examples/ServerCard/valid/templated-remote.json` | `eb5c67aa82a816f0f8f408ac4f8e865bd2b2362adec801d20b20a7dc83465e42` |
| `ext-server-card/LICENSE` | `LICENSE` | `c71d239df91726fc519c6eb72d318ec65820627232b2f796219e87dcf35d0ab4` |

## Conformance suite (`@modelcontextprotocol/conformance`)

- Source repository: https://github.com/modelcontextprotocol/conformance
- Commit: `96a6f9478b7f2e125cf0360a213383cf57533893` (2026-11-10T17:49:31Z, "chore(sep-2640): repoint the requirements at the Skills beta page (#511)")
- Pin: Exact plan pin `96a6f94`. Only the frozen requirement list and the scenario registry (`src/scenarios/index.ts`, which imports and lists every scenario) are vendored, not the scenario code. Note: `96a6f94` is an unreleased `main` commit whose `package.json` says `0.2.0-alpha.12`; the npm release `0.2.0-alpha.12` was built from `f44482ba` (see `open-facts.md`).
- Licence: Transitional MCP licence (`conformance/LICENSE`).

| Local file | Upstream path | SHA-256 |
|---|---|---|
| `conformance/requirements/2026-07-28.yaml` | `requirements/2026-07-28.yaml` | `ae2f4f6210fd729e2e318edd5bbfa31a43cee0bc608e48052fa26dbf1d939b57` |
| `conformance/src/scenarios/index.ts` | `src/scenarios/index.ts` | `0c37e0a3bfbe11d594f71814ae31fa0b7d460709a37d7c67252a9e8d429761ff` |
| `conformance/LICENSE` | `LICENSE` | `0382b0057770ca05e9c350a50aa3b1c1fea84da0bc81d723bf00b9aa841be58a` |

## JWT and OAuth RFCs

- Source: RFC Editor plain-text canonical copies, `https://www.rfc-editor.org/rfc/rfc<N>.txt`, retrieved 2026-12-02.
- Licence: each RFC is "Copyright (c) IETF Trust and the persons identified as the document authors" and subject to BCP 78 and the IETF Trust Legal Provisions (https://trustee.ietf.org/license-info); the documents are reproduced unmodified. Code Components extracted from them must carry the Revised BSD License text (TLP section 4.e).
- Not vendored: OpenID Connect Core 1.0 section 10.1.1 (referenced by plan section 2 for the JWKS refetch convention; OpenID Foundation copyright, read online at https://openid.net/specs/openid-connect-core-1_0.html#RotateSigKeys).

| Local file | RFC | Title | SHA-256 |
|---|---|---|---|
| `rfc/rfc7515.txt` | [RFC 7515](https://www.rfc-editor.org/rfc/rfc7515.txt) | JSON Web Signature (JWS) | `ecbf84674118e62526511c1237e1deaa86aada86d25b247623a2a7e04ae62e40` |
| `rfc/rfc7517.txt` | [RFC 7517](https://www.rfc-editor.org/rfc/rfc7517.txt) | JSON Web Key (JWK) | `681c19b92a85068716b7e89c5815aa821bd3f11c755ff1c641b40ae9851bb33c` |
| `rfc/rfc7518.txt` | [RFC 7518](https://www.rfc-editor.org/rfc/rfc7518.txt) | JSON Web Algorithms (JWA) | `9a9ae524b09ea700ad3f189bac115df95ba69af84b26ffdbe3cdfb8d2152b1fc` |
| `rfc/rfc7519.txt` | [RFC 7519](https://www.rfc-editor.org/rfc/rfc7519.txt) | JSON Web Token (JWT) | `fecd930e9ccf2276b95c0017c6c4ff5d09352e4bc3c7629946447894e0f97248` |
| `rfc/rfc7523.txt` | [RFC 7523](https://www.rfc-editor.org/rfc/rfc7523.txt) | JWT Profile for OAuth 2.0 Client Authentication and Authorization Grants | `ae24f77a8fc4338903c805c6ace38def1f23d40194aea87b123b13c5b3d2d915` |
| `rfc/rfc8707.txt` | [RFC 8707](https://www.rfc-editor.org/rfc/rfc8707.txt) | Resource Indicators for OAuth 2.0 | `3b89844a938b9219571931b664ed4a7b380555a4dda1df4e9445a2f72188e76b` |
| `rfc/rfc8725.txt` | [RFC 8725](https://www.rfc-editor.org/rfc/rfc8725.txt) | JSON Web Token Best Current Practices | `737b7013a2495dcfd5481cf4c57c87e2455d537c4cec1140c9096a71fcef0812` |
| `rfc/rfc9068.txt` | [RFC 9068](https://www.rfc-editor.org/rfc/rfc9068.txt) | JWT Profile for OAuth 2.0 Access Tokens | `68d3ff3910c0f2340fd7b93b430e00053da845b6eebe095ebef0c8bfda5e14c5` |
| `rfc/rfc10070.txt` | [RFC 10070](https://www.rfc-editor.org/rfc/rfc10070.txt) | Updates to OAuth 2.0 JWT Client Authentication and Assertion-Based Authorization Grants | `bca193c44b10f864396706e29192a091256d9c15a66c1549b01e75866165e163` |

## Related snapshot

The core 2026-07-28 schema used by the SDK build lives in `.docs/requirements/mcp-spec-2026-07-28/`; its pin is recorded in that directory's `MANIFEST.md`.

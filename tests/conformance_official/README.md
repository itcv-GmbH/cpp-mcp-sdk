# L5: official MCP conformance suite

Runs `@modelcontextprotocol/conformance` against C++ fixtures, one CTest test per
scenario (and, for client scenarios, per wire):

- server mode against `cpp_conformance_server_fixture.cpp` (the core 2026-07-28
  scenarios) and `cpp_conformance_skills_server_fixture.cpp` (the Skills
  extension scenarios);
- client mode with `cpp_conformance_client_fixture.cpp`, which the suite starts
  against its own mock authorization server, IdP and MCP server (the OAuth client
  credentials, enterprise-managed authorization and Skills host scenarios).

The fixtures implement the suite's contract (the tool, resource and prompt names
each scenario description asks for, or the client script each client scenario
expects) through the SDK's public API only.

## Pins

| What | Pin | Notes |
|---|---|---|
| Suite | `@modelcontextprotocol/conformance` `0.2.0-alpha.12`, exact, with `package-lock.json` | npm dist-tag `alpha` (`latest` is still 0.1.16). The tarball is built from `f44482ba` (2026-09-14, "chore: bump version to 0.2.0-alpha.12"). |
| Plan pin | `96a6f94` (2026-11-10) | Not published. Same `package.json` version, but it diverges from the tarball: 3 commits only on `96a6f94` (`0e953504` DPoP authorization-server scenario, `c37eec88` version bump, `96a6f947` Skills requirement re-extraction), 1 only in the tarball (`f44482ba`). None touches a core server scenario or the CLI, and the README is identical. In the `sep-2640-*` Skills scenarios the two differ only in the spec URL each check cites (SEP-2640 at the tarball, the Skills beta page at `96a6f94`) and in the traceability file `src/seps/sep-2640.yaml`; the check logic is the same. |
| Node.js | 24 LTS (CI: 24.23.0, checksum-pinned) | See "Node.js version" below. |

`npm ci --ignore-scripts` installs the lockfile into the build tree
(`<build>/tests/conformance_official/node`), never into the source tree.

## Running

```
cmake -S . -B build/ci ... -DMCP_SDK_CONFORMANCE_TESTS=ON
cmake --build build/ci
ctest --test-dir build/ci -L conformance_official --output-on-failure   # gating
ctest --test-dir build/ci -L conformance_gap --output-on-failure        # known gaps, non-gating
```

Needs `node` and `npm` on `PATH` (CMake fails at configure time otherwise) and
Python 3 for the runner.

| Label | Tests |
|---|---|
| `conformance_official` | `mcp_sdk_conformance_official_setup_npm` (the `npm ci` fixture setup), `mcp_sdk_conformance_official_server_<scenario>` for the 33 core scenarios that pass and the 3 Skills server scenarios, and `mcp_sdk_conformance_official_client_<scenario>[_2026-07-28]` for the 7 client scenarios on both wires (see "Extension scenarios") |
| `conformance_gap` | the 4 core scenarios that fail today, and `mcp_sdk_conformance_official_server_requirements_2026-07-28` (the whole requirement set against one long-lived fixture). See `KNOWN_GAPS.md`. |

The client fixture and the auth scenarios need `MCP_SDK_ENABLE_AUTH`; the Skills
fixture and scenarios need `MCP_SDK_ENABLE_SKILLS`. Without them those tests are
not registered.

When a gap closes, move the scenario from `MCP_SDK_CONFORMANCE_SERVER_KNOWN_GAPS`
to `MCP_SDK_CONFORMANCE_SERVER_SCENARIOS` in `CMakeLists.txt` and delete its
`KNOWN_GAPS.md` entry.

## Runner

`scripts/run_conformance_scenario.py` runs one suite invocation under a hard
timeout. In server mode (default) it starts the fixture server with `--port 0`
(the fixture binds an ephemeral port and prints its URL) and stops it on every
exit path (stdin EOF, then SIGTERM, then SIGKILL). In client mode
(`--mode client`) the suite starts the fixture client itself. The suite runs in
its own process group, which the runner kills (SIGTERM, then SIGKILL) on every
exit path, so no fixture client outlives a run; SIGTERM/SIGINT to the runner run
the same cleanup. The client fixture also exits on its own after 150 s. The suite
invocations, as documented in the suite's README and `--help` at the pin:

```
node <suite>/dist/index.js server --url <url> --scenario <name> --spec-version 2026-07-28 --output-dir <dir>
node <suite>/dist/index.js server --url <url> --requirements 2026-07-28 --output-dir <dir>
node <suite>/dist/index.js server --url <url> --scenario <extension scenario> --output-dir <dir>
node <suite>/dist/index.js client --command <client fixture> --scenario <name> [--spec-version 2026-07-28 --force] --timeout 60000 --output-dir <dir>
```

Client contract at the pin (`src/runner/client.ts`): the suite splits the
command on spaces, runs it through a shell, appends the mock MCP server URL as the
last argument, and sets `MCP_CONFORMANCE_SCENARIO`,
`MCP_CONFORMANCE_PROTOCOL_VERSION` (the wire the scenario runs at) and, when the
scenario has credentials, `MCP_CONFORMANCE_CONTEXT` (a JSON object that also
carries `name`). The client fixture uses the initialize handshake for revisions
up to 2025-11-25 and `server/discover` for 2026-07-28, as the suite README asks.

The suite writes `checks.json` per scenario (`server-<scenario>-<timestamp>/` in
server mode, `<scenario>-<timestamp>/` in client mode, next to the client's
`stdout.txt` and `stderr.txt`). The runner folds them into one JSON result per
test in `<build>/tests/conformance_official/results/`
(`server-<scenario>.json`, `client-<scenario>[-at-<revision>].json`, with `/` in
a scenario name written as `__`):

```json
{
  "lane": "L5-conformance-official",
  "commit": "<CI_COMMIT_SHA or git HEAD>",
  "mode": "server | client",
  "selection": {"scenario": "tools-list", "spec_version": "2026-07-28", "force": false, "requirements": null},
  "peer_versions": {"@modelcontextprotocol/conformance": "0.2.0-alpha.12", "node": "v24.23.0"},
  "result": "pass | fail | error",
  "exit_code": 0,
  "suite_exit_code": 0,
  "scenarios": [{"scenario": "tools-list", "result": "pass", "failed_checks": [], "checks": ["..."]}],
  "started_at": "...", "finished_at": "...", "duration_ms": 0
}
```

A single scenario passes when the suite exits 0 and reports no `FAILURE` and no
`SKIPPED` check. The suite skips a check (and still exits 0) when the
implementation never reached the behaviour under test, for example a Skills
client that never calls `skills/list`, so a skip fails the test here. In client
mode the suite's exit code also fails a run with a `WARNING` check, a client
timeout, or a non-zero client exit, except in scenarios that expect the client to
abort (the Skills verification ones). Those accept any abort, so their tests pass
`--expect-client-output`: the client's output must name the SDK's verification
refusal of the expected kind (`skill verification failed (digest)`, `(size)`,
`(frontmatter)`). Logs of the fixture (`.fixture.log`), the suite (`.suite.log`)
and the client (`.client.log`) sit next to the result.

## Node.js version

Node 24 LTS. The lockfiles of this lane and of `tests/interop_ts` set the floor:
the strictest `engines` entry is `node >=22` (`content-type` 3.1.1 under
`@octokit/request`, a dependency of the suite), then `undici` 7.30.2
(`>=20.18.1`) and the TypeScript SDK 2.4.0 packages (`>=20`). Node 20 reached end
of life on 2026-04-30 and Node 22 ends on 2027-04-30. Node 24 is supported until
2028-04-30 and is the version both upstreams build with: the suite's CI at the
pin and the TypeScript SDK's release workflow use `node-version: 24` (the SDK
also tests 20 and 22). GitLab CI installs the official `linux-x64` tarball and
verifies its SHA-256 before use.

## Extension scenarios

Extension scenarios are off the spec timeline and not scored by any requirement
set, so they never appear in `KNOWN_GAPS.md`. The pinned CLI selects them by name
(`--scenario`); `--suite extensions` would run all of them, Tasks, DPoP and WIF
included, in one process. Without `--spec-version` the suite picks the wire:
2026-07-28 for server scenarios and 2025-11-25 (initialize handshake) for client
scenarios. Each client scenario therefore runs twice: on that default wire and,
with `--spec-version 2026-07-28 --force`, on the stateless wire the SDK targets.
Scenario ids are in `tests/extensions/registry/occ_l5.json`, `ema_l5.json` and
`skl_l5.json`.

### Wired (label `conformance_official`)

| Scenario | Mode | Package | CTest test(s) | Fixture behaviour | Checks at the pin |
|---|---|---|---|---|---|
| `auth/client-credentials-jwt` | client | OCC | `mcp_sdk_conformance_official_client_auth_client-credentials-jwt[_2026-07-28]` | `OAuthClientCredentialsProvider` with a `PemJwsSigner` over `private_key_pem` (`signing_algorithm` must name the key's algorithm, ES256), then `tools/list` and `tools/call test-tool` | `prm-pathbased-requested`, `authorization-server-metadata`, `token-request`, `client-credentials-jwt-verified`, `valid-bearer-token` (each request) |
| `auth/client-credentials-basic` | client | OCC | `mcp_sdk_conformance_official_client_auth_client-credentials-basic[_2026-07-28]` | same provider with `client_secret` (the server advertises `client_secret_basic`) | as above, with `client-credentials-basic-auth` |
| `auth/enterprise-managed-authorization` | client | EMA | `mcp_sdk_conformance_official_client_auth_enterprise-managed-authorization[_2026-07-28]` | `EnterpriseManagedAuthorizationProvider`: IdP from `idp_issuer` / `idp_token_endpoint` (public client `idp_client_id`), `idp_id_token` from the identity-assertion callback, `client_id` / `client_secret` at the authorization server; then `tools/list` and `tools/call` | `complete-flow-token-exchange`, `complete-flow-jwt-bearer`, plus the discovery and bearer-token checks |
| `sep-2640-skills-enumeration` | server | SKL | `mcp_sdk_conformance_official_server_sep-2640-skills-enumeration` | `cpp_conformance_skills_server_fixture`: skills `acme/billing/refunds` (nested path, `license`, nested `metadata`, subdirectories), `pdf-processing`, dynamic `reports/daily-report`; `directoryRead: true`; page size 1 | 31 `sep-2640-*` checks plus `wire-schema-valid`, none skipped |
| `sep-2640-skills-manifest` | server | SKL | `mcp_sdk_conformance_official_server_sep-2640-skills-manifest` | same | 5 `sep-2640-*` checks plus `wire-schema-valid` |
| `sep-2640-skills-directory` | server | SKL | `mcp_sdk_conformance_official_server_sep-2640-skills-directory` | same | 6 `sep-2640-*` checks plus `wire-schema-valid` |
| `sep-2640-client-no-prefetch` | client | SKL | `mcp_sdk_conformance_official_client_sep-2640-client-no-prefetch[_2026-07-28]` | `SkillsClient`: list all skills, read nothing | `sep-2640-host-no-prefetch` |
| `sep-2640-client-verify-digest` | client | SKL | `mcp_sdk_conformance_official_client_sep-2640-client-verify-digest[_2026-07-28]` | `SkillsClient`: list, load the first skill (`readSkillFile` of `SKILL.md`), then read every other listed file; a `SkillVerificationError` ends the run with exit 1 and names its kind, which the runner requires to be `digest` | `sep-2640-host-verify-digest` |
| `sep-2640-client-verify-size` | client | SKL | `mcp_sdk_conformance_official_client_sep-2640-client-verify-size[_2026-07-28]` | same; required kind `size` | `sep-2640-host-size-mismatch-failure` |
| `sep-2640-client-verify-frontmatter` | client | SKL | `mcp_sdk_conformance_official_client_sep-2640-client-verify-frontmatter[_2026-07-28]` | same; required kind `frontmatter` | `sep-2640-host-frontmatter-comparison` |

All 17 tests pass. The mock servers of the client scenarios exchange no
instrumented traffic (suite issue #418), so client runs carry no
`wire-schema-valid` check.

### Not wired yet

| Scenario | Mode | Package | Fixture it needs |
|---|---|---|---|
| `tasks-lifecycle` | server | TSK | `cpp_conformance_server_fixture` with the tasks extension (`io.modelcontextprotocol/tasks`) enabled and task-capable tools; the scenario descriptions name the tools |
| `tasks-capability-negotiation` | server | TSK | same |
| `tasks-wire-fields` | server | TSK | same |
| `tasks-request-state-removal` | server | TSK | same |
| `tasks-mrtr-input` | server | TSK | same, plus a task tool that requests input (`tasks/update`) |
| `tasks-request-headers` | server | TSK | same |
| `tasks-dispatch-and-envelope` | server | TSK | same |
| `tasks-status-notifications` | server | TSK | same |
| `tasks-required-task-error` | server | TSK | same, plus a tool whose task support is `required` |
| `tasks-mrtr-composition` | server | TSK | same |

### Skills checks that differ from the vendored Skills spec

Measured against `.docs/requirements/ext-specs/ext-skills/specification/beta/skills.mdx`.
None of them changes an outcome for the fixtures here.

- Wire: the spec defines the extension against base revision 2026-07-28 only
  (capabilities from `server/discover`, `_meta` on every request). The suite runs
  the client scenarios at 2025-11-25 by default, declaring the extension in the
  `initialize` result, and sends 2026-07-28 result fields (`resultType`, `ttlMs`,
  `cacheScope`) on that legacy wire too.
- `sep-2640-directory-read-subdir-mimetype` fails (untestable) when the first
  listed skill's root has no subdirectory. When no `SKILL.md` is discoverable from
  `skills/list` or `resources/list`, the directory scenario fails all five
  remaining checks and the manifest scenario fails
  `sep-2640-final-segment-equals-name`. The spec allows flat skills, an empty
  listing, and `SKILL.md` resources absent from `resources/list`.
- `sep-2640-skillmd-metadata-name` / `-description` warn when the `SKILL.md` is
  not in `resources/list`; the spec does not require it to be listed.
- `sep-2640-metadata-reserved-prefix` warns when a server publishes frontmatter
  `metadata` keys under `io.modelcontextprotocol/`; the spec only reserves the
  prefix and tells implementations to ignore unknown keys.
- Not checked although the spec says MUST: `resultType: "complete"` on
  `skills/list`, `skills/get` and `resources/directory/read`, and the host's
  refusal of an unlisted file (the `unlisted` client variant was retired on
  2026-09-10). `sep-2640-client-verify-size` serves a body whose digest differs
  too, so a client that checks only the digest also passes it.

The pin has 10 `tasks-*` scenarios; the plan (section 7) counted 9. Also in the
pin and outside this plan's scope: `auth/dpop`, `auth/dpop-nonce`,
`auth/wif-jwt-bearer` (client extension scenarios) and the pending server
scenarios `json-schema-2020-12`, `http-header-validation`,
`http-custom-header-server-validation`.

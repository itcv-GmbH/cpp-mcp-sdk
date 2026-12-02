# L5: official MCP conformance suite

Runs `@modelcontextprotocol/conformance` in server mode against
`cpp_conformance_server_fixture.cpp`, one CTest test per scenario. The fixture
implements the suite's server contract (the tool, resource and prompt names each
scenario description asks for) through the SDK's public API only.

## Pins

| What | Pin | Notes |
|---|---|---|
| Suite | `@modelcontextprotocol/conformance` `0.2.0-alpha.12`, exact, with `package-lock.json` | npm dist-tag `alpha` (`latest` is still 0.1.16). The tarball is built from `f44482ba` (2026-09-14, "chore: bump version to 0.2.0-alpha.12"). |
| Plan pin | `96a6f94` (2026-11-10) | Not published. Same `package.json` version, but it diverges from the tarball: 3 commits only on `96a6f94` (`0e953504` DPoP authorization-server scenario, `c37eec88` version bump, `96a6f947` Skills requirement re-extraction), 1 only in the tarball (`f44482ba`). None touches a core server scenario or the CLI, and the README is identical; the Skills scenarios (`sep-2640-*`) do differ, which matters for the SKL package. |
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
| `conformance_official` | `mcp_sdk_conformance_official_setup_npm` (the `npm ci` fixture setup) and `mcp_sdk_conformance_official_server_<scenario>` for the 33 core scenarios that pass |
| `conformance_gap` | the 4 core scenarios that fail today, and `mcp_sdk_conformance_official_server_requirements_2026-07-28` (the whole requirement set against one long-lived fixture). See `KNOWN_GAPS.md`. |

When a gap closes, move the scenario from `MCP_SDK_CONFORMANCE_SERVER_KNOWN_GAPS`
to `MCP_SDK_CONFORMANCE_SERVER_SCENARIOS` in `CMakeLists.txt` and delete its
`KNOWN_GAPS.md` entry.

## Runner

`scripts/run_conformance_scenario.py` starts the fixture with `--port 0` (the
fixture binds an ephemeral port and prints its URL), runs the suite under a hard
timeout, and stops the fixture on every exit path (stdin EOF, then SIGTERM, then
SIGKILL; SIGTERM/SIGINT to the runner run the same cleanup). The suite
invocations, as documented in the suite's README and `--help` at the pin:

```
node <suite>/dist/index.js server --url <url> --scenario <name> --spec-version 2026-07-28 --output-dir <dir>
node <suite>/dist/index.js server --url <url> --requirements 2026-07-28 --output-dir <dir>
```

The suite writes `checks.json` per scenario (`server-<scenario>-<timestamp>/`).
The runner folds them into one JSON result per test in
`<build>/tests/conformance_official/results/`:

```json
{
  "lane": "L5-conformance-official",
  "commit": "<CI_COMMIT_SHA or git HEAD>",
  "mode": "server",
  "selection": {"scenario": "tools-list", "spec_version": "2026-07-28", "requirements": null},
  "peer_versions": {"@modelcontextprotocol/conformance": "0.2.0-alpha.12", "node": "v24.23.0"},
  "result": "pass | fail | error",
  "exit_code": 0,
  "suite_exit_code": 0,
  "scenarios": [{"scenario": "tools-list", "result": "pass", "failed_checks": [], "checks": ["..."]}],
  "started_at": "...", "finished_at": "...", "duration_ms": 0
}
```

A single scenario passes when the suite exits 0 and reports no `FAILURE` check.
Logs of the fixture and the suite sit next to the result. The runner drives server
mode only; client scenarios need a C++ conformance client fixture, which the suite
starts itself (`conformance client --command "<cmd>" --scenario <name>`: it
appends the server URL as the last argument and passes
`MCP_CONFORMANCE_SCENARIO` and `MCP_CONFORMANCE_CONTEXT` in the environment).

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

## Extension scenarios (to be added by later packages)

> **Not wired yet.** These scenarios are extension scenarios of the pinned suite
> (`conformance list`). They are not scored by the 2026-07-28 requirement set, so
> they do not appear in `KNOWN_GAPS.md`. Each package adds its fixture and wires
> its scenarios as gating tests in this directory.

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
| `auth/client-credentials-jwt` | client | OCC | C++ conformance client fixture run by `conformance client --command`; reads `client_id`, `private_key_pem`, `signing_algorithm` (ES256) from `MCP_CONFORMANCE_CONTEXT` and authenticates with `private_key_jwt` |
| `auth/client-credentials-basic` | client | OCC | same fixture; reads `client_id`, `client_secret` and uses `client_secret_basic` |
| `auth/enterprise-managed-authorization` | client | EMA | same fixture; reads `client_id`, `client_secret`, `idp_client_id`, `idp_id_token`, `idp_issuer`, `idp_token_endpoint`; token exchange for an ID-JAG, then the JWT bearer grant |
| `sep-2640-skills-directory` | server | SKL | server fixture with the Skills extension (`io.modelcontextprotocol/skills`): `skills/list`, `skills/get`, `SKILL.md` resources |
| `sep-2640-skills-enumeration` | server | SKL | same |
| `sep-2640-skills-manifest` | server | SKL | same |
| `sep-2640-client-no-prefetch` | client | SKL | C++ conformance client fixture with Skills support |
| `sep-2640-client-verify-digest` | client | SKL | same |
| `sep-2640-client-verify-size` | client | SKL | same |
| `sep-2640-client-verify-frontmatter` | client | SKL | same |

The pin has 10 `tasks-*` scenarios; the plan (section 7) counted 9. Also in the
pin and outside this plan's scope: `auth/dpop`, `auth/dpop-nonce`,
`auth/wif-jwt-bearer` (client extension scenarios) and the pending server
scenarios `json-schema-2020-12`, `http-header-validation`,
`http-custom-header-server-validation`.

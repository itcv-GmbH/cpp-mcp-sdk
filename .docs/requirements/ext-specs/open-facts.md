# Open facts (plan section 6.1, item 5)

Researched on 2026-12-02. Every verdict cites a primary source pinned to a commit or tag.
`[INFERENCE]` marks a conclusion drawn from the sources rather than stated by them;
`UNVERIFIED` marks what could not be confirmed. Short names used below:

- `core@d1671b8`: modelcontextprotocol/modelcontextprotocol at `d1671b88867e0a533e684deadcda3d3db8a41bfa`
- `ts@951fe56`: modelcontextprotocol/typescript-sdk at `951fe5603a7ec0b2dcb6a0b95d92cd86f93ad9e5`, which the
  annotated tag `@modelcontextprotocol/server@2.4.0` points to (tag object `f485b5d5`).
  The npm `gitHead` field for this package is empty.
- `conf@96a6f94`: modelcontextprotocol/conformance at `96a6f9478b7f2e125cf0360a213383cf57533893`

## 1. Which Apps revision governs core 2026-07-28

**Verdict.**

- Neither Apps file says which core revision it targets.
- The stable `2026-01-26` revision (ext-apps `298e884e`) is the only published, immutable revision. By SEP-3392 it is the one that applies to 2026-07-28 peers [INFERENCE].
- The `draft` revision (ext-apps `87bcdc8`) takes effect only with a later core revision [INFERENCE].
- The way a 2026-07-28 client declares support (per-request `_meta`, `server/discover`) comes from the core spec, not from either Apps file.
- **Risk carried:** the negotiation text in both Apps files covers only `initialize`.

**Sources.**

- `ext-apps/stable-298e884e/specification/2026-01-26/apps.mdx` L1494-1560 and `ext-apps/draft-87bcdc8/specification/draft/apps.mdx` L2240-2306.
  - The negotiation text is identical in both and covers `initialize` only.
  - Neither file contains `2026-07`, `server/discover` or `io.modelcontextprotocol/clientCapabilities`.
- `framework/seps/3392-extension-lifecycle.md` L190 says an extension "MUST state which protocol revisions each of its revisions applies to"; Apps does not meet this. L209 says published specs keep their content.
- `framework/docs/extensions/overview.mdx` L183: "A published revision is immutable … take effect only with a new core protocol revision".
- `core@d1671b8:docs/extensions/client-matrix.mdx` L77 covers the 2026-07-28 declaration mechanics.
- `core@d1671b8:docs/extensions/apps/overview.mdx` L164 links `2026-01-26`. Two other core pages link `draft`: `seps/1865-…md` L65 and `docs/extensions/apps/build.mdx` L553.
- ext-apps issue #742 ("does not match 2026-07-28") has been open since 2026-08-12. Its fix PR #752 was closed unmerged on 2026-09-08.
- **UNVERIFIED:** no maintainer statement of the target core revision exists. Searched: both specs, the README, RELEASES.md, release notes and issues.
- The only server-visible change from stable to draft is where `_meta.ui` is placed (draft L263-273). APP should accept both placements on input [INFERENCE].

## 2. Whether `tools/list` may vary by client capability

**Verdict.**

- Neither spec expressly allows or forbids it.
- Core 2026-07-28 forbids variance per connection and names authorization as the allowed axis.
- The Apps wording ("SHOULD check client capabilities before registering UI-enabled tools", "MAY register different tool variants") dates from `initialize`-time registration.
- The plan's choice for APP-06 is the safe reading: a constant `tools/list`, with branching inside `tools/call`.
  - A list that varies by declared capability would need `ttlMs: 0` or `private` cache scope [INFERENCE].
  - Cost of the constant list: clients without Apps also see app-only tools [INFERENCE].

**Sources.**

- `core@d1671b8:docs/specification/2026-07-28/server/tools.mdx` L62-69: "**MUST** respond … with the set of tools currently available to the requesting client … **MUST NOT** vary per-connection or as a side effect of other requests on the connection. The set **MAY** vary by the authorization presented on the request".
- Apps stable L1531-1560 (draft L2277-2306), identical in both:
  - "Servers SHOULD check client capabilities before registering UI-enabled tools"
  - "Tools MUST return meaningful content array even when UI is available"
  - "Servers MAY register different tool variants based on host capabilities"
- Core 2026-07-28 caching (`server/utilities/caching.mdx` L27-32, L105-108):
  - the cache key covers "parameters that affect the result";
  - `public` is for lists that are identical for all users.
- python-sdk `docs/advanced/apps.md` L134-135 at `77001c96`: "Don't filter server-side".

## 3. Which AI Catalog `specVersion` consumers accept

**Verdict.**

- Emit `"0.9"`. It is the only published AI Catalog version: Agent-Card/ai-catalog tag `v0.9.0`, a release candidate, released 2026-11-22.
- The `"1.0"` in ext-server-card `docs/discovery.md` predates the spec's switch to 0.9 and is not an alias for it.
- Consumers SHOULD (not MUST) accept the same major version and reject a higher major version. They MUST NOT reject a document for unrecognized members.
- For CRD-06: emit `"0.9"`. When reading, accept major `0`, and accept `"1.0"` from older producers [INFERENCE].

**Sources.**

- `ext-server-card/docs/discovery.md` L64 and L81 use `"specVersion": "1.0"` and give no version rule.
- Agent-Card/ai-catalog `specification/ai-catalog.md` at `19208af2f8adbc0a6457e3ff36ce691a304fbd97` (tag `v0.9.0`):
  - L1603-1605: "Catalogs implementing this v0.9 release candidate use `"0.9"` … v0.9 is not an alias for v1.0"
  - L1624-1633: Consumers SHOULD "Accept documents whose major version matches … Reject documents whose major version is higher"
  - L1637: "Producers MUST set `specVersion` to the version of this specification they implement"
  - L1502: unrecognized members MUST NOT cause rejection
- Version history: `"1.0"` through `7c6b95f8` (2026-11-18), `"0.9"` from `033e6f44` (2026-11-19).
- **UNVERIFIED:** the final v1.0 text is not published.

## 4. Whether Skills clients must declare the capability

**Verdict.** No, on both counts:

- Skills defines only a server declaration, and clients gate their calls on it.
- Nothing requires a client declaration, or a server to refuse an undeclared client.
- The conformance server scenarios send no client extension declaration, and they fail a server whose `skills/list` errors.
- So SKL must not refuse undeclared clients.

**Sources.**

- `ext-skills/specification/beta/skills.mdx`:
  - L37: "Servers declare support for this extension in the `extensions` field of their capabilities in `server/discover`".
  - L67: "Clients issue `skills/list` and `skills/get` only after observing the server's declaration".
  - The examples send `"clientCapabilities": {}` (L273, L388, L548).
  - Error handling (L872-881) has no undeclared-client case.
- `ext-skills/schema/beta/schema.json` L489-509 requires `_meta.clientCapabilities`, with any value.
- `conf@96a6f94`:
  - `src/connection/stateless.ts` L40-44 sends only `{sampling, elicitation, roots}`.
  - `src/scenarios/server/skills/helpers.ts` L155-165 gates on the server's `server/discover`.
  - `src/scenarios/server/skills/enumeration.ts` L255-270 fails a server whose `skills/list` errors.
- `ts@951fe56:test/integration/test/skills/skillsWire.test.ts` L116-120 serves a client with no capabilities.

## 5. Result shape of TypeScript SDK 2.4.0 Skills on pre-2026-07-28 sessions

**Verdict.**

- For any negotiated version before 2026-07-28, results are bare:
  - `skills/list` → `{skills, nextCursor?}`
  - `skills/get` → `{skill}`
  - `resources/directory/read` → `{resources, nextCursor?}`
- None of them carries `ttlMs`, `cacheScope`, `resultType` or `_meta`, even when a cache hint is configured. This confirms SKL-08.
- On legacy sessions the extension is advertised in the `initialize` result as `capabilities.extensions["io.modelcontextprotocol/skills"]`. The value is `{"directoryRead": true}` when directory read is enabled, else `{}`.

**Sources.** All references are `ts@951fe56`.

- `packages/server/src/ext/skills/extension.ts`:
  - L155-157: `return isModernProtocolVersion(server.getNegotiatedProtocolVersion() ?? '') ? { ...this.#cache } : {};`
  - This result is spread into `#list`, `#get` and `#readDirectory`.
  - L149 is `registerCapabilities({ extensions: { [SKILLS_EXTENSION_ID]: directoryRead ? { directoryRead: true } : {} } })`.
- `packages/core-internal/src/shared/protocolEras.ts` L36-38: modern means `version >= '2026-07-28'`.
- `packages/core-internal/src/wire/rev2025-11-25/codec.ts` L9-10: the legacy codec "NEVER WRITES 2026 vocabulary (`resultType`, `ttlMs`, `cacheScope`, the `_meta` envelope keys)".
- `packages/server/test/ext/skills/extension.test.ts` L49-55: `expect(legacy).not.toHaveProperty('ttlMs')`.
- Observed by the researcher (not by T0): the npm 2.4.0 package was run with `mcp-protocol-version: 2025-11-25`, `pageSize: 1` and `cacheHint {ttlMs: 60000, cacheScope: 'public'}`. It returned this legacy `skills/list` result:
  `{"skills":[{"uri":"skill://git-workflow/SKILL.md","frontmatter":{"name":"git-workflow","description":"Branching and review conventions."},"resources":[{"uri":"skill://git-workflow/SKILL.md","digest":"sha256:791b…a838","size":89},{"uri":"skill://git-workflow/references/REVIEW.md","digest":"sha256:6039…528a","size":9}]}],"nextCursor":"YWZ0ZXI6c2tpbGw6Ly9naXQtd29ya2Zsb3cvU0tJTEwubWQ"}`
  - On 2026-07-28 the same call added `"ttlMs":60000,"cacheScope":"public","resultType":"complete"` and `_meta` with `io.modelcontextprotocol/serverInfo`.
- Caveat: the attach API is `@experimental`.

## 6. Whether python-sdk #3800 and #3776 affect `mcp==2.2.0`

**Verdict.**

- **#3776 affects 2.2.0, and 2.3.0 too.** #3776 is a merged PR (it closes issue #3773), not an issue.
  - On a legacy `initialize`, 2.2.0 drops `capabilities.extensions` from the server's result. Client-to-server `extensions` survive on stateful legacy sessions.
  - The fix (merge `d7845c07`, 2026-10-27) is on `main` only. Neither v2.2.0 (`9972c21`) nor v2.3.0 (the latest release, 2026-10-02) contains it.
  - Impact on APP-07 and APP-08: a 2.2.0 client that uses a legacy `initialize` cannot see the C++ server's Apps advertisement.
- **#3800 does not affect the modern path of 2.2.0.** #3800 is an open issue.
  - The per-request `_meta` envelope does reach handlers on 2026-07-28 requests.
  - The reported symptom appears only for a legacy-handshake client against `stateless_http=True`. There the 2025-11-25 stateless POSTs never see `initialize`, so capabilities are `None`. The same applies to 2.3.0 and `main`.
  - Run the Python Apps interop against the C++ server either with `Client(mode="auto")` (modern) or statefully.
- DEV-2 is needed for the legacy direction only.

**Sources.**

- PR #3776: state MERGED 2026-10-27T11:15:09Z, merge commit `d7845c073a2b9ba5ab2817ecf93d3e45ef24cd14`.
  - GitHub compare `d7845c0...v2.2.0`: status `behind`, behind_by 48.
  - GitHub compare `d7845c0...v2.3.0`: status `behind`, behind_by 17.
  - Both comparisons were re-checked by T0.
- At tag v2.2.0:
  - In `src/mcp-types/mcp_types/_v2025_11_25/__init__.py` L193-221 and L1099-1138, `ClientCapabilities` and `ServerCapabilities` have `extra="ignore"` and no `extensions` field.
  - `tests/server/test_apps.py` L86-91 pins the gap: "a `mode='legacy'` handshake cannot carry the Apps capability".
- Issue #3800: state OPEN, created 2026-11-02, reported against 2.3.0, no linked PR (re-checked by T0).
  - `server/streamable_http_manager.py` L239-243 builds `Connection.from_envelope(pv, None, None)` per legacy stateless POST.
  - `_streamable_http_modern.py` L443-447 passes `verdict.client_capabilities` on the modern path.
- Behaviour above was reproduced by the researcher on 2.2.0 and 2.3.0, not by T0.

## 7. yaml-cpp 0.9.0: licence and Skills frontmatter

**Verdict.**

- **Licence and packaging:** MIT. Tag `yaml-cpp-0.9.0` is commit `56e3bb550c91fd7005566f19c079cb7a503223cf`. The package is on ConanCenter as `yaml-cpp/0.9.0`.
- **Parsing:** it parses the frontmatter that Skills allows, but SKL needs caller-side code for scalar typing and strictness. No other library is needed, so no new owner decision.
- **Caller-side code SKL must write** (assessment, not verified as a complete list):
  - YAML 1.2 core-schema typing of plain scalars; quoted and block scalars stay strings.
  - Rejection of anchors, aliases, tags, duplicate keys and non-string keys.
  - UTF-8, NUL and size checks before parsing.

**Sources.**

- `jbeder/yaml-cpp@56e3bb5:LICENSE` L1-3: "Copyright (c) 2008-2015 Jesse Beder. Permission is hereby granted, free of charge …" (re-checked by T0).
- conan-center-index `recipes/yaml-cpp/config.yml` lists `"0.9.0"`, and the recipe declares `license = "MIT"`.
- What Skills requires:
  - `ext-skills/specification/beta/skills.mdx` L75, L208-212 and L496 delegate the file format to agentskills.io. Frontmatter is "rendered verbatim as a JSON object" and is compared field by field.
  - The spec says nothing on YAML version, typing, anchors or duplicates.
  - The Agent Skills spec (`agentskills@83021e2:docs/specification.mdx` L21-32) defines string fields and a `metadata` map of string to string.
- What the other implementations do:
  - `ts@951fe56:packages/core-internal/src/ext/skills/frontmatter.ts` L1-10 and L318-338 use YAML 1.2 core-schema typing and reject anchors, aliases, tags and duplicates.
  - `conf@96a6f94:src/scenarios/server/skills/enumeration.ts` L992 deep-compares against a core-schema parse by `yaml` 2.8.3. So an unquoted `1.0` becomes the number 1, and `"1.0"` stays a string.
- yaml-cpp API facts:
  - It has no bool or int node types (`include/yaml-cpp/node/type.h` L12).
  - `Tag()` is `?` for plain scalars and `!` for quoted or block scalars (`src/singledocparser.cpp` L94).
  - `as<bool>` accepts YAML 1.1 words such as y/n/yes/no/on/off (`src/convert.cpp` L51-54), so core-schema typing must not use it.
- Known gaps in 0.9.0, reported by the researcher, who ran the tag on the TS SDK frontmatter corpus:
  - duplicate keys are accepted (the check exists only on master);
  - aliases are shared nodes;
  - nesting depth is capped at 500;
  - there is no UTF-8 or NUL validation;
  - an unterminated `"abc` at end of line is accepted;
  - 28 of 29 valid documents parsed (`[-a, ?b, :c]` failed), and 32 of 33 invalid documents were rejected.
  - **UNVERIFIED by T0.**

## 8. Node.js version for the conformance suite, TypeScript SDK 2.4.0 and ext-tasks

**Verdict.**

- **Minimum:** Node 20.19 satisfies all three packages.
- **Recommended for the L4 and L5 lanes:** Node 24 LTS. Node 20 reached end of life on 2026-04-30, and Node 24 is supported until 2028-04-30. Upstream CI for the conformance suite and ext-tasks runs Node 24.
- **Conformance pin (risk carried):** `96a6f94` is an unreleased `main` commit. Its `package.json` says `0.2.0-alpha.12`, but npm `@modelcontextprotocol/conformance@0.2.0-alpha.12` was built from `f44482ba`, a commit not on `main` (`main` has diverged from it: 3 ahead, 1 behind). The L5 lane must therefore either build the suite from source at `96a6f94` or use the npm release and record that commit instead. Changing the pin needs the owner (plan section 12).

**Sources.**

- `conf@96a6f94`:
  - `package.json` has no `engines` field. Its build script targets `node20` (`tsdown … --target node20`).
  - In `package-lock.json`, undici 7.25.0 needs `>=20.18.1` and commander needs `>=20`; the build tool tsdown needs `>=20.19.0`.
  - The `action.yml` default is `'22'`, and `.github/workflows/ci.yml` uses Node 24.
- `npm view @modelcontextprotocol/conformance@0.2.0-alpha.12 gitHead` returns `f44482ba17df816d3176962a11cdf36aec9bda00`, published 2026-10-01. T0 checked this and the divergence with the GitHub compare API.
- `ts@951fe56:packages/{server,client,core}/package.json` set `engines.node` to `">=20"`. Their CI matrix is 20/22/24.
- `@modelcontextprotocol/ext-tasks@0.2.3` (gitHead `cc9aaac`, checked by T0):
  - no `engines` field;
  - peer dependency `@modelcontextprotocol/client ^2.2.0`, whose versions require `>=20`.
- `nodejs/Release@c3e8696:schedule.json`: v20 end of life 2026-04-30, v22 end of life 2027-04-30, v24 end of life 2028-04-30.

## 9. JWT test corpora worth porting (PyJWT, panva/jose, jwt-cpp)

All three libraries are MIT-licensed. A ported file must keep the copyright line and the MIT permission notice of its source. The test names and line numbers below were read at the given tags; T0 executed none of them.

**PyJWT 2.15.1** (tag commit `7d5ef55e42ce42221f58dc49943e92ccad1fa66a`; LICENSE: "The MIT License (MIT) Copyright (c) 2015-2022 José Padilla"):

- `tests/test_api_jws.py`:
  - `test_decode_with_algo_none_should_fail` (L728)
  - the "alg not in allowed algorithms" case (L111)
  - missing segments (L131)
  - invalid header, payload and crypto padding (L608-660)
  - `rejects_non_canonical_crypto_segment` (L673). PyJWT accepts padding, so invert this expectation.
  - unknown, empty and non-list `crit` (L1212-1264)
  - header `alg` outside the JWK `alg` (L401)
- `tests/test_api_jwt.py`:
  - `exp`/`nbf` with leeway (L467-545)
  - non-integer claims (L314-370)
  - `aud`/`iss` incl. `partial_issuer_match` (L229-248, L584-636)
  - required claims (L711-749)
- `tests/test_algorithms.py`:
  - `test_hmac_should_throw_exception` (PEM key as HMAC secret, L90)
  - invalid RSA verification (L394)
  - wrong-length EC signature (L878)
  - wrong curve for ES256 (L1468)
- `tests/test_jwks_client.py` (L244, L571)
- `tests/test_api_jwk.py` (L359)

**jose v6.2.19** (tag commit `575793c39156f4048ba8279006c6349f083a83cd`; LICENSE.md: "Copyright (c) 2018 Filip Skokan"):

- `test/jwt/verify.test.ts`:
  - 'exp must be in the future' (L368; `exp == now` fails)
  - 'nbf must be at least now' (L377)
  - clock tolerance (L349)
  - issuer and audience arrays (L241, L281)
  - required claims (L482)
  - payload must be an object (L67)
  - invalid UTF-8 in the claims set (L666)
  - algorithms option (L110)
- `test/jws/restrictions.test.ts`:
  - ES256 with a DER-encoded signature (L140)
  - RS256 requires 2048 bits (L117)
- `test/jwks/local.test.ts`:
  - a non-string `kid` must not bypass key selection (L100)
  - JWK `alg` must be a string (L78)
  - multiple matches (L183)
- `test/jws/crit.test.ts` (L109)
- `test/util/base64url.test.ts` (L9)

**jwt-cpp v0.7.3** (tag commit `f573f993c9a85cd919a430a5a7a2b7bbb9036a93`; LICENSE: "MIT License … Copyright (c) 2018 Dominik Thalhammer"):

- `tests/TokenTest.cpp`:
  - `MissingDot` (L37)
  - `InvalidChar` (L46)
  - `InvalidJSON` (L51)
  - `VerifyTokenWrongAlgorithm` (L380)
  - `VerifyTokenNoneFail` (L394)
  - `VerifyTokenRS256Fail` (L523)
  - `VerifyTokenES256Fail` (L753)
  - `VerifyFail` (L629)
  - `ThrowInvalidKeyLength` (P-384 key for ES256, L1038)
- `tests/JwksTest.cpp` (L9, L37)
- `tests/BaseTest.cpp` L79-89: `%3d` padding is accepted. Port this as documentation of the class only.
- Its `exp`/`nbf` tests (L921-983) have no boundary case, and `jwt.h` L3661 accepts `exp == now`. Do not port them.

**Gaps.** None of the three suites tests duplicate JSON member names, and jwt-cpp has no `crit` tests. JWV writes these cases itself.

**RFC worked examples** (vendored in `rfc/`):

- RFC 7515 A.2 (RS256, `rfc7515.txt` L2211) is a known-answer vector: same input and key, same signature.
- RFC 7515 A.3 (ES256, L2431) is a verification vector only. ECDSA uses a random nonce, so re-signing gives different bytes.
- RFC 7517 A.1 (public keys, `rfc7517.txt` L1377) is a positive key-import vector.
- RFC 7517 A.3 (L1489) is *symmetric* keys, not a key set. For JWV it is a negative vector: `kty: oct` is refused.

## Other facts established in T0

- **The embedded schema digest is stale.**
  - The refreshed `mcp-spec-2026-07-28/schema/schema.json` has sha256 `2e3a8972df2154523045cd33e388f8856b3505cbcd7d38d048f3cd3cf6c5d937`.
  - `src/schema/validator.cpp` L42 (`kPinnedModernSchemaSha256`) and `tests/schema_validation_test.cpp` L616 still name the old digest `ef70b61f…`.
  - Tests stay green because both name the same old value. The validator's reported metadata no longer matches the bytes it embeds, so the C++ owner must update both.
  - The refresh changes only `description` strings, so validation behaviour is unchanged.
- **Conformance treats 2026-07-28 as the draft revision.** At `conf@96a6f94`, `DRAFT_PROTOCOL_VERSION` is `'2026-07-28'`, and the dated revisions end at `2025-11-25` (`src/types.ts`). The frozen `requirements/2026-07-28.yaml` lists Tasks, the auth extensions and DPoP under `not_scored` with reason `extension`. Skills scenarios are not listed there at all.

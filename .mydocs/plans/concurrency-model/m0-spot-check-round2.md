# Gate M0: independent spot-check, round 2 (2026-12-06)

The report of a second reviewer agent, unedited. It had not seen the implementation session. It ran on commit `748933e`, after the corrections that followed round 1 and the grounding sweep, and sampled rows that round 1 had not. What was done about its findings is recorded in the plan, Appendix D.8 and D.10, not here.

---

# M0 spot-check, round 2 (branch `feat/concurrency-model`, commit `748933e`)

## 1. Verdict

**MISMATCH.** I sampled ten gap rows plus one HTTP client matrix cell. These findings fail the brief's test:

1. **G-57 (GAP-N-953) fails for a reason D.2 does not accept.** The only failing assertion is `CHECK(*secondClient == stored->clientId)` at `gap_auth_flow_test.cpp:1032` ("gap-client-2" == "gap-client-1", 3 of 3 runs).
   - The test cites `client_credentials_store.hpp:22-23` as the contract ("the store keeps one client per issuer"). Those two lines are bare `load`/`save` declarations with no comment.
   - `resolveClientRegistration` (`resolve_client_registration_request.hpp:40`) has no comment either. Nothing documents that a caller must end up with the client the store holds.
   - No spec text, no rule of section 6, no invariant, no safety issue and no hang is involved. The only plan text is section 8.11 AUX ("one registration per issuer at a time"), and that is the implementer's proposal, which the owner approves only when AUX starts.
   - By D.2 this case needs an owner decision: G-57 should be "open" with a D.9 question. D.4 says "confirmed".
   - The other reading: the store is keyed by issuer, so it implies one identity per issuer. That is an inference from the shape of the interface, not a documented contract. The round-1 sweep asked for "reword to the visible effect … **or cite a contract**". The case was reworded, but nothing grounds the visible effect.
2. **D.3, per-row table: the CM-08 counts do not match the cell tables.** D.3 gives "CM-08 … 61 cells, 59 failed, 2 never failed". `cells_client.json` has 74 prefix cells whose reason starts with CM-08, and 116 cells that name CM-08 at all, counting the `G-77 (CM-08)` and `G-75 (CM-08)` cells. 4 of the 74 say "0 of N runs failed" (one "0 of 291", three "0 of 71"), not 2. D.8 says the D.3 counts "are now computed from the tables". For every gap row they are, and they match. For CM-08 they are not.
3. **Found outside the sample: D.4 calls G-03 plainly "confirmed", but its own active scenarios GAP-P-206 and GAP-P-211 refute one clause.**
   - G-03's text includes "the stop DELETE waits too". P-206 and P-211 both pass, 3 of 3 runs each.
   - They show the DELETE reaching the peer while the peer still holds a POST, or the GET, with the held exchange never released by the test (`CHECK_FALSE(releaseVictim.isOpen())`, `CHECK(deleteArrived.isOpen())`).
   - The reason is that the transport's `stop()` calls `closeStreams()` before `terminateSession()` (`streamable_http_client_transport.cpp:101`, `:127`), which cancels the held exchange and releases `requestExecutorMutex`.
   - By D.4's own definition G-03 is "confirmed in part" with this clause refuted, but its "correction or limit" cell is empty. I found this while sampling G-12 (P-206 is tagged GAP-03 and GAP-12); I did not sample G-03's other scenarios.

Everything else in the sample matches. The tooling fixes of `fb9d80f` each work on the case they target, but both checks still miss planted violations, and the CI raise check is inactive on this branch (section 4).

## 2. Sampled rows

All registry runs were `timeout 120 build/<dir>/tests/mcp_sdk_test_concurrency_<suite> "[<id>]"`, three times each, through `tmp/spotcheck2/run3.sh`. Logs are in `tmp/spotcheck2/logs/`.

Each variation is a scratch copy of the suite with one `TEST_CASE` appended (`tmp/spotcheck2/var/*_var.cpp`). I built them with the suite's flags from `build/cm/compile_commands.json` and the link line from `build/cm/build.ninja`, against `build/cm/libmcp_sdk.a`, and ran each 3 times.

| Row (why sampled) | D.4 claim | What I ran (result ×N) | Grounding of each failing assertion | Variation and result | Verdict |
|---|---|---|---|---|---|
| **G-13** (reworded P-312; also "confirmed in part") | confirmed in part; P-309..P-312 | P-312: exit 134 ×2 (SIGABRT in 0.05 s), exit 86 ×1 ("stop() called on an I/O thread did not return…", 10 s). L1 record: exit 86 | Safety (`std::terminate`) and plan 6.5 / invariant 5 ("stop() is legal on every thread"). Mechanism read: `stop()` joins `serverThread_` and then every worker, including the caller's own thread (`http_server_runtime.cpp:1503-1515`) | Different stop origin: the runtime is destroyed inside its own request handler, 2 workers. "thread::join failed: Resource deadlock avoided", exit 134 ×2; hang, exit 86 ×1 | MATCH. Note: terminate or hang is decided by timing, so the record's fail/crash split depends on the run |
| **G-52** (reworded P-954, P-955) | confirmed | P-954: exit 42 ×3 (`:825 REQUIRE(stoppedInTime)`, 4.0 s, "waiter attached: 1"). P-955: exit 42 ×3 (`:876`, "DELETE was challenged before it waited: 1") | Plan 6.8 (the session DELETE is bounded by `sessionTerminationTimeout`) and the 6.5 duration rule (SDK waits are cancellable). The leader now runs outside the transport under test, so 6.5's "a running user callback is waited for" does not apply. Grounded | Stop origin changed to a drop: the last transport handle is released on another thread. Not returned after 4 s, ×3; returned 0–1 ms after the test opened the gate, ×3; the DELETE then carried `Bearer gap-token`. So the stop waits exactly on the single-flight wait | MATCH |
| **G-57** (reworded N-953) | confirmed | N-953: exit 42 ×3 at `:1032` ("gap-client-2" == "gap-client-1"; 2 registration requests) | **Ungrounded under D.2**; see verdict item 1. Mechanism read: two loads miss and both save; the last save wins (`client_registration.cpp:619-646`) | Both registrations held and released in call order: the store holds gap-client-2 and the first caller has gap-client-1 (CHECK fails, ×2). Run 2 failed earlier at `REQUIRE(first->waitFor)`. That was a race in my scratch test: call numbers follow arrival order, not thread. It says nothing about the product | **MISMATCH** |
| **G-56** (reworded N-902, N-903; extra) | confirmed; N-902, N-903, P-906 | N-902: exit 42 ×3 (`gap_auth_jwks_test.cpp:1120`, source-text check; info line "retrieval ran on the handleRequest thread: 1"). N-903: exit 42 ×3 (`:1168 REQUIRE(workerFreeDuringRetrieval)`, 3.1 s; 2 retrievals while held) | N-902: documented contract (the S-row check of `jwks_cache.hpp:20-23`). Weak: any occurrence of the token `handleRequest` anywhere in the header passes; D.6 says so. N-903: documented contract, `access_token_verifier.hpp:33-35` ("a request whose token needs a retrieval holds no I/O worker"). Grounded | Not done. N-902 reads the header through a compile-time source root, so rewording a header copy would need a rebuild against a copied tree; I did not have time | MATCH (weakness as in D.6) |
| **G-20** ("open") | open (Q2); N-104 | N-104: exit 42 ×3 (`gap_router_test.cpp:637 REQUIRE_FALSE(onOwnWorker)`) | **Ungrounded, and it breaks a documented precondition.** The case resets `options.timeoutPool` and `pool` (`:596`, `:605`), which `router_options.hpp:26,30` forbids ("The caller owns the lifetime of the pool; it must outlive all Routers using it") | Same case with the precondition kept (the caller holds the pool and releases it last): the router is destroyed on the pool's worker, the pending request is ready, the pool is not destroyed on its own worker. Pass ×3 | "Open" is the plan's own rule (D.2: only an owner decision could ground it) and is defensible. But D.8 deletes cases that contradict a documented contract, and this one does unless the owner changes `router_options.hpp`. Q2 already recommends deletion. [INFERENCE] One path where SDK code, not the user, would break the precondition, not tested: the runner hands its own pools to every session `Server` (`streamable_http_runner.cpp:175`, `:185`, `:660`), and a user can keep a `Server` alive after the runner is gone |
| **G-23** ("open") | open (Q9); P-409 | P-409: exit 42 ×3 (`gap_server_stdio_test.cpp:1574`; refused with "Client can only send 'ping' requests while waiting for initialize response") | Ungrounded, as D.4 says: nothing promises that a second initialize works (`session.cpp:514`, and the spec forbids cancelling initialize) | What Q9's recommendation would require, after a timed-out initialize: `tools/list` throws at once (0 ms), ping is still sent, `stop()` returns in 0–1 ms. Pass ×3 | "Open" is right, and the row is not understated. The opposite risk: the case Q9 proposes ("later requests fail at once with that error, stop() returns") **already passes today**, apart from the misleading "waiting for initialize response" text. D.9 does not say that adopting Q9 would turn G-23 into a wording issue, close to refuted |
| **G-35** (server, confirmed) | confirmed; P-801 | P-801: exit 42 ×3 (`gap_server_subscriptions_test.cpp:458`, handler never called, 2.0 s) | General API contract of `registerNotificationHandler` plus spec cancellation (receivers stop processing, and here the router's inbound cancel mark is never set). Mechanism read: early return at `server.cpp:606-610`. Note: `server.hpp:82`, cited in the sweep, has no comment, so "no reserved methods" is grounded by absence. Indirect but acceptable. D.4's "mark not observable from outside" checks out: its only consumer is progress suppression (`router.cpp:1254`), and `Server` does not expose it | Control with another method, plus a cancel carrying `reason`: the `notifications/roots/list_changed` handler is called once, the cancelled handler 0 times. ×3 | MATCH |
| **G-65** (stdio, confirmed) | confirmed; P-009 | P-009: exit 42 ×3 (`gap_stdio_transport_test.cpp:979 REQUIRE(ended)`, 5.0 s) | No hang (the request has no timeout) and invariant 4 (exactly one completion) | Same 8 KiB reply, request timeout 500 ms: it ends after 502–503 ms with "Request timed out" and never reports the oversize line. ×3 | MATCH |
| **G-12** (confirmed in part) | confirmed in part; P-210; P-206, P-211 (a) | P-210: exit 42 ×3 (`gap_http_client_test.cpp:185`, `stop()` not back within 4 s). P-206: exit 0 ×3. P-211: exit 0 ×3 | P-210: plan 6.8 (`sessionTerminationTimeout`, 2 s) and invariant 5. Grounded. P-206 and P-211 refute G-03's DELETE clause (verdict item 3) | `HttpClientOptions::requestTimeout = 500 ms` with the DELETE held: `stop()` returns in 502–520 ms. Pass ×3. So the documented per-exchange deadline already bounds it. P-210 fails only with the default 0, which `http_client_options.hpp:43-50` documents as "waits as long as the server takes". D.4 does not mention this limit | MATCH for G-12 (scope note); MISMATCH for G-03 (item 3) |
| **G-79** (matrix only) | confirmed (matrix), 14 cells | `run_cells.py --build-dir build/cm --cell runner-stateless/deferred-token-verification-pending/external-thread/stop --status all`: fail ×3 ("(c) … 1 -> 2 … late callbacks: token verifier"). `…/runner-stateful/…/token-provider-or-verifier/drop`: fail ×3 (7 -> 8) | Plan 6.5 guarantee and invariant 5: no callback of the object starts after `stop()` returns | One step earlier, at runtime plus transport level, not the runner: the verifier is already running on the user's executor when `HttpServerRuntime::stop()` is called. `stop()` returns in 0–1 ms with the verifier still running; the request handler never starts after `stop()`; the client gets no HTTP response (status 0). ×3. Inconclusive for the runner's guarantee, because neither object here owns the verifier | MATCH. Also: corrected N-304 no longer asserts verifier calls (`:1135`) |
| **HTTP cell** (became pass after D.8) | `pass` | `client-http-legacy/request-in-flight-with-timeout/response-callback/stop`: plain pass ×5 (520–552 ms), ASan pass ×3, TSan pass ×3; "(a) 1/1 after the frame; (c) counter 7 -> 7 -> 7" | n/a (passes) | — | MATCH. D9 makes this legitimate: `streamable_http_client.hpp:25-29` documents that `serializeExecutorCalls = true` (the default) serializes every executor call, and D9 keeps that only for user executors, so the old prefix reason "G-03" blamed a documented behaviour. Limit: no matrix cell now covers the default `true` for a user executor (`matrix_client.cpp:16-20` says so) |

## 3. D.3 number checks (records from `ed1d518`, tables from `748933e`)

1. **L1 macOS record:** 156 scenarios; 25 active pass; 131 prefix: 116 fail, 15 crash. **Matches.** Linux record: 114 fail, 13 crash, 1 timeout, 3 pass. **Matches.** The registry at HEAD has 131 prefix and 25 active on L1.
2. **Cell tables:** 1386 cells: 109 pass, 447 prefix (88 intermittent, 15 sanitizer), 830 na. All seven per-object rows match (router 29/11/158 … runner-stateless 4/68/126). The matrix records also match: plain 168/225/100/63, ASan 173/207/101/75, TSan 192/202/105/57, Linux 183/218/102/53, 556 cells each.
3. **Per-row cell counts:** G-79 14, G-81 11 (6 "0 of N"), G-82 37 (16 "0 of N"), G-78 4 (3), G-13 110, G-77 38 all **match**. **CM-08 does not match** (verdict item 2). CM-06 is named by 9 cells and has no line in the table.

## 4. Tooling checks (scratch copy `tmp/spotcheck2/tree`, since deleted)

Baseline on the unmodified copy: policy check exit 0 ("303 enforced matches agree with 119 allow-list entries"), gate script exit 0.

**Policy check** (`python3 tools/checks/check_concurrency_policy.py --root .`, each plant appended to `src/jsonrpc/router.cpp`):

| Plant | Exit |
|---|---|
| `std::jthread` | 1 ("thread: 3 matches, allowed 2") |
| `boost::thread` | 1 |
| `std::async(std::launch::async, …)` | 1 |
| `pthread_create` | 1 |
| **Mine:** `boost::thread_group` + `create_thread` | **0, missed**: `j?thread\b` does not match `thread_group` |
| **Mine:** `using namespace std;` then `async(launch::async, …)` | **0, missed** |
| **Mine:** `_beginthreadex` / `CreateThread` (Windows is a supported platform) | **0, missed** |
| Mine: same-file alias `using Worker = std::thread;` with 3 threads, each detached | 1, but only through the detach count; the three threads count as one |

**Lint step** (`.gitlab-ci.yml:79-84`):
- It fetches the default branch and, only if that branch has `concurrency_allowlist.json`, runs `--against` it.
- `git cat-file -e origin/main:tools/checks/concurrency_allowlist.json` fails ("exists on disk, but not in 'origin/main'"). **Until the first merge to main (M2 under D3), every pipeline of this branch skips the raise check.** D.8's "the lint job now compares the allow-list with the default branch" is true of the code, but the check does nothing during T0 through RTR.
- Simulated with `--against` a copy of the original allow-list, router.cpp `thread` raised 2→3 plus a matching `std::thread`:
  - without `approved_by`: exit 1 (the D.8 fix works);
  - **with a self-written `"approved_by": "owner (2026-12-06)"`: exit 0.** `compare_against` only requires a non-empty string that differs from the old one, so nothing ties it to the owner.
- `run_checks.py`, the gating run, still passes `raise + code` with exit 0 (as before).

**Gate script** (`python3 tools/checks/check_extension_scenarios.py --root .`, L6 scenario GAP-P-302):

| Plant | Exit |
|---|---|
| Wrong case title on L6 | 1 (the D.8 fix works) |
| **Mine:** `[cm-prefix][GAP-P-302]` removed from its case; the L6 scenario is bound to no test | **0, missed**: an empty tag list on a non-L1/L2 lane is skipped (`:441-451`) |
| **Mine:** L6 CTest name typo | **0, missed**: the CTest check is never reached for L6 |
| **Mine:** `case` key deleted from the L6 scenario | **0, missed** |
| **Mine:** L6 tag put on a second test case | **0, missed** (only `len(tagged) == 1` is examined) |
| Removing only `[GAP-P-302]` | 1, caught only by accident: the "[cm-prefix] without a scenario id" rule |

## 5. Forbidden outcomes (section 13)

- **Allow-list raised to pass:** not done. The allow-list is unchanged since `69bf20e`, and `src/` and `include/` are unchanged since `6910516` (`git diff --stat`, empty). The guard against it is weak, though (section 4: skipped in CI, self-written approval passes).
- **Sleep presented as an interleaving:** none. The sleeps are bounded polling loops (`eventually`, task-record and child-process waits, `Exchange` cancel-retry destructors), P-502's idle wait, N-708's `3 × timeout`, and the matrix's `quiesceUntil`.
- **Self-graded acceptance:** none. Appendix D leaves M0 to the owner, and D.10 says "Not run yet".
- **Debug code:** none. The only output is the structured `CM-*` lines.
- **Filtered run reported as a lane:** borderline only. D.3 says "Registry scenarios, lane L1" for a run limited to the GAP/CM packages, but the record is labelled `L1-cm-isolated-macos`.
- **Refusal test closing a row, package closed on its interface, temporary thread-identity check, ordering comment in `stop()`, "teardown is safe" claim:** none (no row closed, no source change).

## 6. What I ran and what I only read

**Ran:**
- 13 registry scenarios ×3 in `build/cm`: P-312, P-954, P-955, N-953, N-902, N-903, N-104, P-409, P-801, P-009, P-210, P-206, P-211.
- 3 matrix cells: the HTTP cell 5 plain + 3 ASan + 3 TSan; two G-79 cells ×3 each.
- 10 scratch variations ×3 (VAR-12, 13, 20, 23, 35, 52, 57, 65, 79).
- All the tooling plants above.
- D.3 counts computed from the record JSON and the cell tables.
- Read-only git: `rev-parse`, `log`, `diff --stat`, `show`, `cat-file`.

**Only read:**
- The product code behind each mechanism: runtime `stop()` joins; transport `stop()` ordering; registration save; `Server::handleNotification`; the router's cancel mark; the runner's pool injection.
- The header contracts cited above, the `.gitlab-ci.yml` lint job, and the round-1 report and grounding sweep.

**Could not verify:**
- G-56's variation (rebuild against a reworded header).
- G-79 at the runner level with a verifier already running (needs the matrix sources).
- The runner-pool path for G-20.
- G-62 and every row outside the sample.
- Linux, Windows and CI lanes.
- Whether the CI raise check behaves after the first merge to main (only simulated locally).

`git status` matches its state at the start. Kept in `tmp/spotcheck2/`: the scripts, logs and variation sources. Deleted: the 2.3 GB tree copy, object files and scratch binaries.
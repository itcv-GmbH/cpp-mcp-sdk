# Gate M0: independent spot-check, round 1 (2026-12-06)

The report of the reviewer agent, unedited. The reviewer had not seen the implementation session; its brief asked for at least eight gap rows of its own choosing, one unlisted variation per row, planted violations for both tooling checks, a vacuity check of active scenarios and a search for the forbidden outcomes of plan section 13. It ran on the working tree on top of `d3119df` (the Appendix D text and four cell marks in `cells_server.json` were uncommitted at that time). What was done about its findings is recorded in the plan, Appendix D.8, not here.

---

# M0 spot-check report (package T0, branch `feat/concurrency-model`)

**Verdict: MISMATCH.** Three of the twelve sampled rows have a problem:

1. **G-82: Appendix D understates the defect.** D.4 records it as "observed, intermittent": one cell that crashes in 14 of 33 ASan runs, plus 8 cells that never failed. The committed `cells_client.json` lists 19 G-82 cells. 9 of them are not marked intermittent, and 6 of those are marked `sanitizer: address`. I ran two of the 9 and both failed every time:
   - `client-http-stateless/legacy-handler-future-pending/external-thread/drop` crashed 3 of 3 runs under ASan (heap-use-after-free).
   - `client-http-legacy/legacy-handler-future-pending/notification-handler/drop` failed 3 of 3 runs in the plain build and crashed 1 of 1 under ASan.
   
   The same kind of count mismatch exists for G-81, which I only read: D.4 says 4 cells, the table has 8.
2. **G-10: prefix scenario GAP-P-217 tests behaviour nobody has promised.** It requires a listen GET after `stop()`/`start()` even though the previous run's GET got a 405. D.4 and D.7 #3 both call this an open owner decision, and MCP treats a 405 on GET as "this server offers no SSE stream here". The scenario fails only because the code remembers the 405 (`enableGetListen_` is set to false at `streamable_http_client_transport.cpp:254` and nothing resets it). That is a design choice, not the defect the row describes, yet D.4 counts P-217 as evidence for G-10. P-215 and P-216 are valid.
3. **G-34: active scenario GAP-N-304 asserts the G-79 defect as correct.** N-304 checks `verifier->calls() == 1U` and `lastToken() == "kept-token"` after the runner's `stop()` and destruction. That is exactly what G-79 records as a defect (14 prefix matrix cells). N-304 is a gating scenario, so the HSV fix for G-79 will turn it red: the G-34 refutation depends on G-79 staying broken. The G-34 refutation itself held in every run.

Everything else in the sample matches. The tooling acceptance as worded in M0 holds, but both checks miss violations; see section 3.

## 2. Sampled rows

All prefix and active scenarios were run as `timeout 120 build/cm/tests/mcp_sdk_test_concurrency_<suite> "[<id>]"`, three times each, through `tmp/spotcheck/runall.sh`. Variations are scratch copies of each suite with one appended `TEST_CASE`. They live in `tmp/spotcheck/*_var.cpp`, were built with the flags from `build/cm/compile_commands.json` and the linker line from `build.ninja` against `build/cm/libmcp_sdk.a`, and were each run 3 times.

| Row | Appendix D claim | What I ran (result ×N) | Fails for the stated reason? | Variation and result | Verdict |
|---|---|---|---|---|---|
| G-33 router | confirmed, P-103 | P-103: exit 42 ×3, fails at `gap_router_test.cpp:411` `REQUIRE(answeredByStop)` | Yes. `Server::stop` (`server.cpp:350-398`) only calls `stopOutboundRequests`; inbound promises are completed only in `~Router` (`router.cpp:426-435`) | `stop()` called from a second thread, then the server destroyed: not ready 1 s after the stop, ready after destruction with "Router shutdown before request handler completed." Pass ×3, which shows the stated mechanism | MATCH |
| G-10 HTTP client (confirmed in part) | P-215, P-216, P-217; P-218 (a) | P-215 exit 42 ×3 (`:1107`, no 2nd GET within 5 s); P-216 exit 42 ×3 (`:1126`); P-217 exit 42 ×3 (`:1142`); P-218 exit 0 ×3 | P-215 and P-216 yes: the loop returns or breaks (`:252-262`, `:295-305`), and `listenLoopStarted_`/`inboundLoop_` block any restart (`:161`, `:225`). P-217 no: see verdict item 2. D.4's "one-shot after a 405 within one run" has no test, and that behaviour follows the spec | The row's `closeStreams()` clause, which no scenario covers: GET held in the executor, `closeStreams()` (it returned promptly), then no second GET within 5 s. Exit 42 ×3, so that clause also holds | **MISMATCH** (P-217 only) |
| G-06 HTTP runner (confirmed in part) | P-502, P-503; N-501, P-504 (a) | P-502 exit 42 ×3: during the held request, HTTP 200 with error "Session not initialized"; afterwards 404 "Session is not active". P-503 exit 42 ×3: 404 "Session is not active". N-501 and P-504 exit 0 ×3 | Yes. Expiry uses a `lastActivity` set when the request starts (`streamable_http_runner.cpp:563-576`); a new session triggers LRU eviction (`:868-870`). P-502's `sleep_until` waits out a time-defined idle timeout and says so in a comment; it is not used to force an interleaving | Busy session evicted by *another* session's `initialize`: the held request is still answered, but the busy session's next ping fails. Exit 42 ×3 | MATCH |
| G-28 server/stdio | confirmed, P-404, P-405 | P-404 exit 42 ×3 (`:1082`); P-405 exit 42 ×3 (`:1135`; the HTTP half did stop, `:1134` passed), 2.0–4.0 s | Yes. The loop is `while (!stopRequested && getline)` (`stdio_runner.cpp:300`); `stop()` only sets the flag | One step later: after `stop()` the rest of the line is written. `run()` has not returned at 500 ms and returns once the line is complete. Pass ×3, so `stop()` takes effect only at the next line | MATCH |
| G-41 client/subscriptions (confirmed in part) | N-703, N-704; N-705 (a) | N-703 exit 42 ×3 (`:872`); N-704 exit 42 ×3 (`:891`); N-705 exit 0 ×3 | Yes. `runningWhenReturned` is deterministic: the handler stays blocked until it is released, and the call returned in about 0.02 s | A different ending call, `Client::stop()`, while the handler runs on another thread: it returns while the handler is still running. Exit 42 ×3 | MATCH |
| G-60 client/stdio | confirmed, P-710 | Exit 86 (CM-ABANDON) ×3, 5.0 s | Yes. `transport->stop()`, which joins the reader, runs at `client.cpp:492`, before `abortAllInFlightRequests` at `:498` | Same parked reader, but its ping carries an 800 ms timeout: `stop()` returns after ≥300 ms (about 0.8 s) and the handler ends with an error. Pass ×3: only the router future completing frees the join | MATCH |
| G-51 auth (JWKS) | confirmed, P-909, P-910 | P-909 exit 42 ×3 (`401 == 200` at `:1062`, about 1.05 s, equal to `fetchTimeout`); P-910 exit 42 ×3 (`:1090`) | Yes. The lookup waits for a retrieval queued on its own executor (`jwt_jwks_cache.cpp:515-526`) | The same pairing on a 2-thread shared pool: admitted with 200. Pass ×3 (0.05–0.4 s), so the cause is the self-wait, not the fixture | MATCH |
| G-74 HTTP runtime stop | confirmed, P-313, P-314; P-315 (a) | P-313 exit 42 ×3 (2001–2005 ms against a 500 ms bound); P-314 exit 42 ×3 (2004–2005 ms); P-315 exit 0 ×3 | Yes. The 2 s `waitForLoopHandler` in `stop()` (`http_server_runtime.cpp:141-146`, `:1486-1496`). The margin over the bound is 4×, so the failure does not depend on machine speed | 1 and 8 workers, 3 idle cycles each, run ×3: 17 of 18 stops took 2001–2005 ms, 1 was fast (exit 42 ×3) | MATCH |
| G-34 (refuted) | refuted as written, N-303 (a), N-304 (a) | Exit 0 ×3 each in `build/cm`, `build/cm-asan` and `build/cm-tsan` | Not a prefix row. The resume function holds the `io_context` (`http_server_runtime.cpp:717`), and N-303 drops its last reference on a foreign thread, so the path is exercised | Resume function kept across `stop()` **and a restart** of the same runtime, then called on a foreign thread: nothing ran. Pass ×3 | Refutation MATCH; N-304 defect (verdict item 3) |
| G-80 (matrix only) | confirmed (matrix), 26 token-provider cells | `run_cells.py --build-dir build/cm --cell client-http-stateless/idle/token-provider-or-verifier/stop --status all`: fail ×3, "(c) … late callbacks: token provider authorizationContext". `client-http-legacy/request-in-flight/token-provider-or-verifier/drop`: fail ×3 | Yes (`client.cpp:107-108`). Read only: it applies only to providers that do not override `accessTokenWithContext`. The SDK's own providers override it (`access_token_provider.hpp:50` plus three overrides); D.4 does not say so | Control cell with a different origin, `client-http-stateless/idle/external-thread/stop`: pass ×3, so the defect is specific to the token-provider origin | MATCH (scope note) |
| G-82 (matrix only) | observed, intermittent | ASan `client-http-stateless/legacy-handler-future-pending/external-thread/drop`: crash ×3 (heap-use-after-free in `reportError` ← `Client::connectHttp` lambda). Plain `client-http-legacy/legacy-handler-future-pending/notification-handler/drop`: fail ×3 (late "peer executor DELETE"); ASan ×1: crash (use-after-free). D.4's own cell `…/discover-probe-pending/external-thread/drop` under ASan: 1 crash, 2 pass (intermittent, as claimed) | Yes, by the ASan stack | — (the runs above already contradict the claim) | **MISMATCH** (verdict item 1) |

## 3. Tooling checks

All planted on a scratch copy (`rsync` of the repo to `tmp/spotcheck/tree`, since deleted). Both checks exited 0 on the unmodified copy ("303 enforced matches agree with 119 allow-list entries"; "registry is consistent").

**Policy check** (`python3 tools/checks/check_concurrency_policy.py --root .`):

| Planted violation | Exit |
|---|---|
| `std::thread` added in `Router::~Router` | 1 ("thread: 3 matches, allowed 2") |
| `router.cpp` thread entry raised 2→3, no code change | 1 ("lower the entry to 2") |
| Same raise **plus** a matching `std::thread` | **0** in default mode; 1 with `--against` the original allow-list |
| Alias in the same file (`using SpotThread = std::thread;` and two threads) | 1, but only because the alias line itself counts; two threads count as one |
| `.detach()` split across three lines | 1 |
| New `src/` file with a thread and a detach | 1 |
| **Missed:** `p->detach()` | 0 |
| **Missed:** `std::jthread` | 0 |
| **Missed:** `boost::thread` | 0 |
| **Missed:** `std::async(std::launch::async, …)` | 0 |
| **Missed:** `pthread_create` | 0 |
| **Missed:** alias declared in `include/mcp/sdk/version.hpp`, thread created in `src/` | 0 |

Two of these matter beyond the planted case:
- **`->detach()`:** the script's docstring (line 12) says it matches ".detach() / ->detach()". The regex (line 96) only matches `.`, and the unit test (`test_check_concurrency_policy.py:121`) lists `relay->detach();` as a non-match. The docstring is wrong, or this is a gap.
- **Raise plus code:** `run_checks.py` runs the policy check with no arguments, and nothing in CI passes `--against`. So "an allow-list entry raised to pass" (a section 13 forbidden outcome) gets through the gating run whenever the matching code comes in the same change.

Allow-list baseline: running the T0 script on the `8218cb1` source (via `git archive`) gives the same pattern totals as the current tree, 303 enforced in both and equal per pattern. Nothing was raised by the split.

**Gate script** (`python3 tools/checks/check_extension_scenarios.py --root .`):

Caught (exit 1):
- In `gap_router.json`: unknown state `prefx`; case title changed; broken JSON syntax; unknown row `GAP-99`; prefix state removed while the tag stays; polarity contradicting the id; duplicate id.
- In `cm_matrix.json`: an active scenario marked prefix; package renamed `cm`; CTest name typo.

Missed (exit 0):
- **Prefix promoted to active:** `state` removed **and** `[cm-prefix]` dropped from a case that still fails. Only `--evidence` would catch this, and `run_checks.py` does not pass it.
- **Wrong executable:** `test` re-pointed to another declared executable (`gap_client`). This produces no false evidence: the real executable exits 2 with "No test cases matched", and `run_isolated_scenarios.py` records that as `not-run` (I read `classify()`).
- **Row re-pointed:** `rows` changed from GAP-33 to GAP-34. A static check cannot detect this.
- **L6 scenarios:** with `lane` set to L6, a wrong case title passes. Titles and CTest names are only checked for L1/L2, and five gap scenarios are L6.

## 4. Vacuity (active scenarios)

- **GAP-P-218 (G-10):** its check for a second GET can fail; its prefix twin P-217 does fail. Not vacuous.
- **GAP-N-705 (G-41):** it first requires the timeout path ("not acknowledged"), then checks that no acknowledgment or stream notification reaches the handler. Not vacuous.
- **GAP-N-304 (G-34):** `CHECK_FALSE(handlerRan)` and the reply-status check can fail, so it is not vacuous. But it also pins the G-79 defect (verdict item 3).
- **GAP-N-501 (G-06 refutation):** its counts can fail. It never asserts that the late notification was actually sent, so the path that would re-create state is exercised only by assumption. From reading only: the protection is the per-session outbound gate (`streamable_http_runner.cpp:99-121`).

## 5. Forbidden outcomes (section 13)

- **Sleep presented as an interleaving:** none found. The sleeps in `tests/concurrency/` are:
  - P-502's idle-timeout wait (a time condition, commented);
  - N-708's `3 × timeout` ("the round's deadline is a clock");
  - bounded polling loops in the `Exchange` destructors, `eventually()` and the child-process wait;
  - the matrix's `quiesceUntil`, which its README describes as a time window.
- **Refusal test closing a positive row:** none found. No GAP row is `required`.
- **Self-graded acceptance:** none. Appendix D leaves M0 to the owner, and `m0-spot-check.md` does not exist yet. Note that the Appendix D text and four cell edits in `cells_server.json` are uncommitted on top of `d3119df`, whose records D.3 describes as taken on a clean tree.
- **Debug code left in:** none found. The only output is the structured `CM-*` lines and `CM-ABANDON`. `git diff --stat 8218cb1..HEAD -- src include` shows only the runtime split.
- **Allow-list raised to pass:** not done (totals equal, section 3). The check can't catch it, though (section 3).

## 6. What I ran and what I only read

**Ran:**
- All the scenario runs, scratch variations, matrix cells and sanitizer runs in the table.
- All the tooling plants in section 3.
- Read-only `git` commands: `diff`, `diff --stat`, `log`, `archive`.
- `check_concurrency_policy.py --json` on the real tree, written into `tmp/spotcheck/`.
- The real `gap_client` executable with tag `[GAP-P-103]`: exit 2, "No test cases matched".

**Only read:**
- Product code: the mechanism reasoning per row, the G-80 provider-override scope, and N-501's outbound gate.
- Cell counts for G-79 and G-81.
- `run_isolated_scenarios.py` classification and the `run_checks.py` wiring.

**Not verified:**
- The other 70 rows.
- The full matrix: I ran 7 cells, a few runs each.
- Linux/GCC records, Windows, any CI lane (nothing is pushed).
- The benchmark baseline.
- That item 7's split gives identical test results: I saw only the diff stat.
- The TSan-only rows G-15 and G-46.
- For G-80 I wrote no new code: the variation is the control-cell run (external-thread origin on the same state).

`git status` matches its state at the start. Variation sources, logs and scripts are kept in `tmp/spotcheck/`; the scratch binaries, object files and tree copies have been deleted.
# T0.9 lane check against GitLab CI (2026-12-06)

Plan section 9.1 lanes L1..L9 checked against `.gitlab-ci.yml` and the pipelines of this project on
the GitLab CI host. Read-only: GET requests only (`glab api`).
Snapshot taken 2026-12-05T19:17:46Z (2026-12-06 02:17:46 +07:00).

Line numbers refer to `.gitlab-ci.yml` at f9ef667, which is byte-identical to ecd9423 (`git diff --stat ecd9423 f9ef667 -- .gitlab-ci.yml` is empty),
so both pipelines ran the same file. The working tree now carries an uncommitted coordinator edit (comment at line 45, plus two lint-job
lines after 74 and 76). For working-tree line numbers, add 2 to every line from 77 on.

## Pipelines

| Pipeline | Commit / ref | Status |
|---|---|---|
| 31902 | f9ef667 / `refactor/split-large-sources` (push) | **running** at snapshot time (created 2026-12-05T17:16:30Z) |
| 31870 | ecd9423 / `main` (push) | success, 4218 s |
| 31878 | ecd9423 / tag `v0.3.0` (since withdrawn) | success after retries (macOS 158149 timed out at 5400 s, retried as 158274; evidence:collect 158153 failed, retried as 158316) |

31902 is the only pipeline for f9ef667. It had not finished at snapshot time, so 31870 (main at ecd9423) is the last complete one.

### Jobs of 31902 (f9ef667)

| Job id | Stage | Job | Status | Duration |
|---|---|---|---|---|
| 158481 | lint | lint:codebase-checks | success | 58 s |
| 158482 | build | build:linux:gcc-14 | success | 993 s |
| 158483 | build | build:linux:gcc-14:debug | success | 772 s |
| 158484 | build | build:linux:auth-off | success | 802 s |
| 158485 | build | coverage:linux:gcc | success | 3420 s |
| 158486 | build | sanitize:linux:address | success | 1235 s |
| 158487 | build | sanitize:linux:thread | success | 791 s |
| 158488 | build | interop:linux:python-reference | success | 741 s |
| 158489 | build | interop:linux:typescript | success | 686 s |
| 158490 | build | conformance:linux:official | success | 699 s |
| 158491 | build | build:macos | success | 919 s |
| 158492 | build | build:windows:msvc | **running at the time of the check** (started 2026-12-05T18:22:22Z, 3325 s elapsed; it took 1499 s at ecd9423; job timeout 90 min) | — |
| 158493 | build | e2e:linux:keycloak | success | 489 s |
| 158494 | evidence | evidence:collect | **created** (not started: it `needs` build:windows:msvc) | — |

### Jobs of 31870 (ecd9423, main)

| Job id | Stage | Job | Status | Duration |
|---|---|---|---|---|
| 157880 | lint | lint:codebase-checks | success | 63 s |
| 157881 | build | build:linux:gcc-14 | success | 1106 s |
| 157882 | build | build:linux:gcc-14:debug | success | 815 s |
| 157883 | build | build:linux:auth-off | success | 711 s |
| 157884 | build | coverage:linux:gcc | success | 3350 s |
| 157885 | build | sanitize:linux:address | success | 1220 s |
| 157886 | build | sanitize:linux:thread | success | 935 s |
| 157887 | build | interop:linux:python-reference | success | 752 s |
| 157888 | build | interop:linux:typescript | success | 661 s |
| 157889 | build | conformance:linux:official | success | 675 s |
| 157890 | build | build:macos | success | 901 s |
| 157891 | build | build:windows:msvc | success | 1499 s |
| 157892 | build | e2e:linux:keycloak | success | 463 s |
| 157893 | evidence | evidence:collect | success | 51 s |

Runners used in 31870: Linux build, sanitizer, interop, conformance and e2e jobs ran on the 8 GB autoscaled Linux runner. Lint and evidence ran on
the 4 GB one. macOS and Windows each ran on their one fixed runner. All of them are instance-wide shared runners.

### Evidence artifacts

- 31870 job 157893 (`evidence:collect`, artifacts expire 2027-06-03). GitLab's REST API cannot list the files inside an artifact archive, so this
  listing comes from the job log. The collector printed `OK: 10 evidence record(s) written and verified for commit ecd9423…`, and the upload step
  reported `evidence/: found 11 matching artifact files and directories` (10 files plus the directory). Files:
  `evidence/L1-unit-linux-<sha>.json`, `evidence/L1-unit-linux-debug-<sha>.json`, `evidence/L1-unit-macos-<sha>.json`,
  `evidence/L1-unit-windows-<sha>.json`, `evidence/L2-auth-off-<sha>.json`, `evidence/L3-interop-python-<sha>.json`,
  `evidence/L4-interop-typescript-<sha>.json`, `evidence/L5-conformance-official-<sha>.json`, `evidence/L6-sanitize-address-<sha>.json`,
  `evidence/L6-sanitize-thread-<sha>.json`, with `<sha>` = `ecd94232bbffaedd755f9f01cfd5d6cfc5819e2e`.
- One record fetched through the single-file artifact endpoint: `L6-sanitize-thread-<sha>.json` (337 bytes). Contents: `exit_code: 0`,
  compiler `GNU 14.2.0`, OS `Ubuntu 24.04.5 LTS`, `scenarios: []` (the registry has no L6 scenario yet).
- 31878 job 158316 holds the same ten records for ecd9423 (tag pipeline). Its archive was not listed.
- 31902 (f9ef667): **no evidence records yet.** `evidence:collect` 158494 had not started at snapshot time.

## Lane table

| Lane | Plan 9.1 | CI job(s) (`.gitlab-ci.yml` line) | 31902 · f9ef667 | 31870 · ecd9423 | Evidence record | State |
|---|---|---|---|---|---|---|
| L1 Linux gcc | unit, Release + Debug | `build:linux:gcc-14` (114, ctest 137); `build:linux:gcc-14:debug` (168, ctest 188) | 158482 success 993 s; 158483 success 772 s | 157881 success; 157882 success | ecd9423: `L1-unit-linux`, `L1-unit-linux-debug`. f9ef667: not yet | exists; passing record at ecd9423; f9ef667 record not yet |
| L1 macOS | unit | `build:macos` (556, ctest 579) | 158491 success 919 s | 157890 success | ecd9423: `L1-unit-macos`. f9ef667: not yet | exists; passing at ecd9423 |
| L1 Windows MSVC | unit | `build:windows:msvc` (604, ctest 652) | 158492 running at the time of the check (2026-12-05T19:17:46Z) | 157891 success | ecd9423: `L1-unit-windows`. f9ef667: not yet | exists; passing at ecd9423; f9ef667 not yet |
| L2 | auth-off | `build:linux:auth-off` (213; ctest 233 `-R …_disabled`, 237-238 `-E "authorization\|mcp_sdk_test_auth_oauth_client"`) | 158484 success 802 s | 157883 success | ecd9423: `L2-auth-off`. f9ef667: not yet | exists; passing at ecd9423 |
| L3 | Python interop | `interop:linux:python-reference` (371; `-L integration` 402; `-L reference_gap` 405, non-gating) | 158488 success 741 s | 157887 success | ecd9423: `L3-interop-python`. f9ef667: not yet | exists; passing at ecd9423 |
| L4 | TypeScript interop | `interop:linux:typescript` (453; `-L interop_ts` 472) | 158489 success 686 s | 157888 success | ecd9423: `L4-interop-typescript`. f9ef667: not yet | exists; passing at ecd9423 |
| L5 | official conformance | `conformance:linux:official` (504; `-L conformance_gap` 521, non-gating; `-L conformance_official` 527) | 158490 success 699 s | 157889 success | ecd9423: `L5-conformance-official`. f9ef667: not yet | exists; passing at ecd9423 |
| L6 address | ASan + UBSan, full suite | `sanitize:linux:address` (347, extends `.linux-sanitize` 304, ctest 325) | 158486 success 1235 s | 157885 success | ecd9423: `L6-sanitize-address`. f9ef667: not yet | exists; passing at ecd9423 |
| L6 thread | TSan, full suite | `sanitize:linux:thread` (353; `TEST_WRAPPER: "setarch x86_64 -R"` 357) | 158487 success 791 s | 157886 success | ecd9423: `L6-sanitize-thread` (fetched: exit 0, `scenarios: []`). f9ef667: not yet | exists; passing at ecd9423 |
| L7 coverage gate | per-mode line coverage | `coverage:linux:gcc` (271) | 158485 success 3420 s: legacy 88.26 % (24836/28139), stateless 89.65 % (25227/28139), gate PASS | 157884 success: legacy 88.28 %, stateless 89.69 %, gate PASS | **none**: the job writes no evidence-meta and is not in `evidence:collect` needs (760-780); `coverage-report/` expires after 1 week (291) | runs and gates; no evidence record |
| L7 run_checks | lint scripts | `lint:codebase-checks` (64; `run_checks.py` 73; tool self-tests 74-76) | 158481 success 58 s: 6/6 checks PASS; self-tests 39 + 26 + 7 OK | 157880 success: 6/6 PASS | **none** (no evidence-meta, not in needs) | runs and gates; no evidence record |
| L7 clang-tidy | static analysis | **no job**. CMake-side only (`CMakeLists.txt:47-64`); effective only on the macOS runner; non-fatal (`.clang-tidy:33 WarningsAsErrors: ''`) | macOS 158491: 69 tidy warning lines, job success. Linux and Windows: "clang-tidy not found" | macOS 157890: 58 warning lines (26 distinct), success. Linux/Windows: not found | none | **not enforced** |
| L7 clang-format | format check | **no job**. Target `clang-format-check` (`CMakeLists.txt:449-454`, `--dry-run --Werror`) is never built in CI | not run | not run | none | **not enforced** |
| L8 | soak: `ctest -L concurrency --repeat until-fail:200` under TSan | **no job** | — | — | none | **missing** |
| L9 | benchmark `mcp_sdk_bench_roundtrip`, fixed runner | **no job**. No such target at f9ef667 | — | — | none | **missing** |

Not a plan lane: `e2e:linux:keycloak` (701, `-L idp_e2e` 734) succeeded in both pipelines (158493, 157892). It writes no evidence-meta and
`evidence:collect` does not need it.

## How clang-tidy and clang-format are (not) enforced

- clang-tidy:
  - `cmake/Options.cmake:25`: `MCP_SDK_ENABLE_CLANG_TIDY` defaults to ON.
  - `CMakeLists.txt:47-64`: if `clang-tidy` is on PATH, CMake sets `CMAKE_CXX_CLANG_TIDY`. Otherwise it prints the CMake warning
    `clang-tidy not found - static analysis disabled`.
  - `conanfile.py:209-214`: the option is forced OFF only for package builds (`with_tests=False`). Every CI build uses `with_tests=True`, so tidy
    runs whenever the host has it.
  - `.clang-tidy:33` sets `WarningsAsErrors: ''`, so a tidy finding never fails a build.
  - The Linux images do not install clang-tidy: the apt lines are 71, 92, 104, 277, 379, 443 and 715, and none of them installs it.
  - Observed in the job logs of 31870:
    - "clang-tidy not found - static analysis disabled" in 157881, 157882, 157883, 157886 (Linux) and 157891 (Windows).
    - macOS 157890: "clang-tidy found: /usr/local/bin/clang-tidy". This binary is installed on the runner host; its version is not pinned and the
      log does not print it. The job printed 58 warning lines (26 distinct): `bugprone-optional-value-conversion` 33, `modernize-use-ranges` 20,
      `cppcoreguidelines-avoid-const-or-ref-data-members` 3, `modernize-use-starts-ends-with` 2. The job succeeded.
  - Result: tidy runs on one shared macOS host, with an unpinned binary, and is advisory only.
- clang-format:
  - `CMakeLists.txt:428-455` defines the targets `clang-format` (rewrites files in place) and `clang-format-check` (`--dry-run --Werror`), both only
    when `clang-format` is found.
  - No GitLab job builds either target. `tools/checks/run_checks.py` has no format check. `.github/workflows/` mentions neither clang-format nor
    clang-tidy (grep, no match).
  - Result: not enforced anywhere.

## Blockers

1. **L8 has no job.** A soak job needs all of the following:
   - a TSan build (the `.linux-sanitize` recipe, 304-345);
   - the address-space wrapper `setarch x86_64 -R`. Line 357 and the comment at 297-301 explain why: the Linux runner VMs run with
     `vm.mmap_rnd_bits=32`, and TSan failed 36 of 40 starts there without it;
   - `ctest -L concurrency --repeat until-fail:200`;
   - an evidence-meta writer (lane name `L8-…`), plus entries in `evidence:collect` needs (760-780) and `--expected-lane` (788-797);
   - a trigger for "at milestone gates". The file has no `workflow:` rules and no manual jobs. The only `rules:` is the tag rule of `publish:conan`.

   At f9ef667 no test carries the label `concurrency`, so `ctest -L concurrency --no-tests=error` would fail. The label exists only in the
   uncommitted `tests/concurrency/cm_tests.cmake:44,64-73`.
2. **L9 has no job, no target at f9ef667, and no fixed runner.**
   - `mcp_sdk_bench_roundtrip` exists only in the uncommitted `tests/concurrency/cm_tests.cmake:96-107`, behind `MCP_SDK_BENCHMARKS`
     (uncommitted `cmake/Options.cmake:40`, default OFF). No CI job sets that option.
   - Every runner visible to the project is an instance-wide shared runner. The Linux jobs land on autoscaled, ephemeral VMs.
   - The only fixed hosts are the macOS runner (arm64, shared with other projects' jobs) and one Linux host used for deployment jobs.
   - Choosing a benchmark runner is an owner decision.
3. **L7 produces no evidence record.**
   - `lint:codebase-checks` and `coverage:linux:gcc` write no evidence-meta. They are not in the `evidence:collect` needs (760-780) or its
     `--expected-lane` list (788-797).
   - The gate requires a pass for every active registry scenario: `check_extension_scenarios.py:510-512` at f9ef667, `:579-580` in the working
     tree. Any active scenario on lane L7, L8 or L9 therefore turns `evidence:collect` red until those lanes publish records.
   - The coverage artifacts expire after 1 week (291). The evidence artifacts are kept for 6 months.
4. **clang-tidy and clang-format are not enforced** (previous section). L7 as the plan defines it ("clang-tidy, clang-format" gating) does not exist
   in CI.
5. **No passing record for f9ef667 yet.** At snapshot time `build:windows:msvc` 158492 was still running and `evidence:collect` 158494 had not
   started (status `created`). All other f9ef667 jobs succeeded. Complete record sets exist only for ecd9423 (31870 job 157893; 31878 job 158316).
6. **Hard-coded lists that stop new lanes, labels or scripts from running:**
   - `evidence:collect`: the needs list (760-780) and `--expected-lane` (788-797) name the ten current lanes. A new lane appears only after
     editing both and adding a `write-meta` step to its job.
   - `lint:codebase-checks` lists each tool self-test explicitly (74-76). A new `test_*.py` runs only once it is listed. The working tree already
     adds `test_check_concurrency_policy.py` and `test_run_isolated_scenarios.py` (uncommitted).
   - `tools/checks/run_checks.py:16-23` has a hard-coded `CHECK_SCRIPTS` list (the working tree adds `check_concurrency_policy.py` at `:23`,
     uncommitted) and a per-check timeout of 60 s (`:40`). The lint image is `python:3.12-slim` with only `git` installed (66-71). A new check
     must therefore be stdlib-only Python and finish within 60 s on the 4 GB runner.
   - The L2 exclusion regex `-E "authorization|mcp_sdk_test_auth_oauth_client"` (238) silently drops every test whose name contains
     `authorization`. The cm tests are included unconditionally (`tests/CMakeLists.txt:397`, outside `if(MCP_SDK_ENABLE_AUTH)` 206-247), so they
     must compile and pass with `with_auth=False`.
   - Opt-in CTest options run only in jobs that pass their `-D`: `MCP_SDK_INTEGRATION_TESTS` 393, `MCP_SDK_TS_INTEROP_TESTS` 467,
     `MCP_SDK_CONFORMANCE_TESTS` 518, `MCP_SDK_IDP_E2E_TESTS` 725. No job sets `MCP_SDK_CM_PREFIX_TESTS` or `MCP_SDK_BENCHMARKS` (uncommitted
     `cmake/Options.cmake:38,40`), so the `cm_prefix` CTest entries and the benchmark are never built in CI. No job invokes
     `tools/extensions/run_isolated_scenarios.py`.
   - Not a blocker: the full-suite jobs (L1 × 4 at 137/188/579/652, L2 at 237, L6 × 2 at 325) run ctest without `-L`, so new default-built tests
     run automatically. `[cm-prefix]` cases are filtered inside the test command itself (`cm_tests.cmake:41`, `"~[cm-prefix]"`).
   - Not a blocker: the coverage modes select tests by label (`tools/coverage/coverage_profiles.json:8,15`, `-L mode_legacy` / `-L mode_stateless`).
     A test that overwrites `LABELS` with `set_tests_properties` drops out of the gate. The cm tests keep both mode labels (`cm_tests.cmake:44`),
     and the existing suites get `concurrency` appended (`cm_tests.cmake:72`).
   - The L1 jobs do not set `MCP_SDK_PROTOCOL_MODE`. Per-mode runs exist only in `coverage:linux:gcc`. What the suites do when the variable is
     unset was not checked here.
7. **Gate scripts at f9ef667 reject the T0 conventions; uncommitted working-tree edits address part of this.**
   - At f9ef667:
     - `check_extension_scenarios.py:38` has `LANE_RE = ^L[1-7]$` and `make_evidence.py:38` has `LANE_RECORD_RE = ^L[1-7]…`, so L8/L9
       scenarios and records are rejected.
     - Neither script supports `state`, so a prefix or planned scenario would resolve to `not-run`.
     - `--verify-l1-catch2-lane` (798-799) then fails for every L1 scenario that does not pass under ASan or TSan.
   - Working tree (other owner, uncommitted, not re-audited here):
     - `LANE_RE ^L[1-9]$` (`:49`) and `STATES` (`:52`);
     - `LANE_RECORD_RE L[1-9]` (`make_evidence.py:41`);
     - the L1 verification skips scenarios that carry a state (`collect_ci_evidence.py:283`).
   - Blocker 3 still holds for active L7/L8/L9 scenarios.

## Verification and limits

- Commands (all GET, against the GitLab CI host):
  - `glab auth status` (logged in);
  - `projects/<project>/pipelines?sha=…`, `…/pipelines/<id>`, `…/pipelines/<id>/jobs?include_retried=true`;
  - `…/jobs/<id>` (artifact metadata), `…/jobs/<id>/trace` (logs of 157880, 157881, 157882, 157883, 157884, 157886, 157890, 157891, 157893,
    158481, 158485, 158491);
  - `…/jobs/157893/artifacts/evidence/L6-sanitize-thread-<sha>.json` (one file);
  - `projects/…/runners` and `runners/{72,76,84}`.
- Not verified:
  - the contents of the evidence archive itself (the file list comes from the job log);
  - every f9ef667 record: none exists yet;
  - the version of the macOS runner's clang-tidy;
  - the GitHub Actions lanes;
  - the uncommitted working-tree edits to the gate scripts, `run_checks.py`, `cm_tests.cmake` and `.gitlab-ci.yml`, beyond the lines cited.

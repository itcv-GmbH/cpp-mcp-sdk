# Extension scenario registry and evidence

This directory holds the evidence contract of the extensions plan
(`.mydocs/plans/plan-mcp-extensions.md`, section 4): which test proves which requirement row,
and how a lane run turns into an evidence record.

## Files

| File | Owner | Content |
|---|---|---|
| `rows.json` | T0; each package edits its own rows | every requirement row of plan section 6 |
| `registry/<pkg>.json` | the package `<pkg>` | the scenarios of that package |

`rows.json`:

```json
{"rows": [{"id": "TSK-03", "package": "TSK", "required": true, "polarity": "negative-only"}]}
```

- `required`: `false` until the package lands. The gate enforces row coverage only for
  required rows, so it passes while a package is still in progress. A package sets
  `required: true` on its rows when it delivers them.
- `polarity`: `both` (default) needs at least one positive and one negative scenario;
  `negative-only` is for a row that is purely a refusal rule and needs one negative scenario.

`registry/<pkg>.json`:

```json
{"package": "TSK", "scenarios": [
  {"id": "TSK-P-012", "polarity": "positive", "rows": ["TSK-09"], "lane": "L1",
   "test": "mcp_sdk_test_ext_tasks_server", "case": "tasks/get returns the status variant"}
]}
```

- `id`: `<PKG>-P-nnn` (positive) or `<PKG>-N-nnn` (negative), three digits, unique across all
  files; `<PKG>` must be the file's `package`, and `polarity` must agree with `P`/`N`.
- `rows`: requirement row ids from `rows.json`.
- `lane`: `L1` to `L9`: `L1` to `L7` as in the extensions plan, section 7; `L8` (soak) and `L9`
  (benchmark) come from the concurrency plan (`.mydocs/plans/plan-concurrency-model.md`,
  section 9.1).
- `test`: the CTest test name — including for L5 conformance scenarios (for example
  `mcp_sdk_conformance_official_server_tasks-lifecycle` or
  `mcp_sdk_conformance_official_client_auth_client-credentials-jwt`). `make_evidence.py`
  also accepts `conformance:<leg>:<scenario>` (with `<leg>` one of `server`, `client` or
  `authorization-server`) when resolving directly from conformance runner directories. The
  scenarios of the lanes whose results are not test cases name what proves them instead:
  `policy:<check>` (L7, a named check of `check_concurrency_policy.py --record`),
  `soak:<label>` (L8) and `bench:<check>` (L9); see "Lanes whose results are not test cases".
- `case`: the Catch2 test case title, exactly as Catch2 reports it (`SCENARIO("x")` is
  `Scenario: x`). Required on `L1` and `L2`; omitted for scenarios whose result is the whole
  CTest test or a conformance directory entry. A `policy:`, `soak:` or `bench:` scenario keeps
  its statement here; it is not looked up.
- `lane_kind` (`L8` and `L9` only, and required there unless planned): `"milestone"`. These lanes
  run at milestone gates, not per push (concurrency plan, section 9.1 and the amendment of
  section 17); the gate verifies such a scenario only when a record of its lane exists for the
  commit.
- `state` (optional): absent means active, the test exists and must pass. `"prefix"`: the test
  exists and asserts the behaviour a later fix delivers, and it does not pass on today's code
  (it fails, crashes or times out). `"planned"`: the id is reserved and there is no test yet;
  `test` and `case` are optional, and the scenario's tag must not appear in `tests/`.
- Every `L1`/`L2` scenario that is not planned has its id as a tag on exactly one Catch2 test
  case: `TEST_CASE("tasks/get returns the status variant", "[ext][ext_tasks][TSK-P-012]")`.
  The case of a prefix scenario also carries `[cm-prefix]`, and no other case does:
  `TEST_CASE("router: a request sent after stop writes nothing", "[concurrency][gap][cm-prefix][GAP-N-104]")`.
  The CTest entries of the concurrency tests (`tests/concurrency/cm_tests.cmake`) leave
  `[cm-prefix]` cases out, so lanes never run them; their results come from the isolated
  runner below.

The plan text names a single `scenario_registry.json` with `requirement_rows` and
`test_name`; the agreed contract is one file per package with `rows`, `test` and `case`, so
that packages do not edit a shared file.

## The gate

`tools/checks/check_extension_scenarios.py` runs inside `tools/checks/run_checks.py`. It exits 1
and prints one line per problem when:

- a registry file or entry is malformed, or an id is malformed or duplicated;
- `lane_kind` is not `"milestone"`, is set on a lane other than `L8` or `L9`, or an `L8`/`L9`
  scenario that is not planned lacks it;
- an `L1`/`L2` scenario that is not planned has its tag on no Catch2 test case (comments do
  not count), on more than one, the tagged case has a different title, or `test` is not
  declared in a `tests/**/CMakeLists.txt`;
- the test case bound to a prefix scenario lacks `[cm-prefix]`, the case bound to an active
  scenario carries it, or a case carries it without any scenario id tag;
- the tag of a planned scenario is in `tests/**/*.cpp` (remove `state: "planned"` once the
  test exists);
- a tag that looks like a scenario id is in `tests/**/*.cpp` but in no registry file;
- a required row lacks its active positive or active negative scenario: prefix and planned
  scenarios never close a row;
- with `--evidence <dir> --commit <40-hex sha>`:
  - an active scenario has no `pass` in the records of that commit, any record of that commit
    reports it as anything but `pass`, or the pass comes from a record of another lane;
  - a prefix scenario has a `pass` (the defect is gone: drop the state and the tag, or the
    test does not reach the defect); other results and no result are expected;
  - a planned scenario has any result;
  - a record names a scenario that is not in the registry;
  - with `--require-prefix-evidence` as well: a prefix scenario has no `fail`, `crash` or
    `timeout` result for that commit (`not-run` and `skipped` show nothing).

  A milestone scenario (`lane_kind`) whose lane has no record for the commit is not a problem:
  the gate prints `NOTICE: lane L8 runs at milestone gates and has no record for commit ...`
  (not run, neither a pass nor a failure). Once a record of its lane exists, the rules above
  apply to it unchanged.

```sh
python3 tools/checks/check_extension_scenarios.py
python3 tools/checks/check_extension_scenarios.py --evidence evidence/ --commit "$(git rev-parse HEAD)"
```

## How a lane produces an evidence record

One lane run writes one JSON record (plan section 4) with
`tools/extensions/make_evidence.py`. Records are CI artifacts keyed by commit, never tracked
files, and the writer refuses to overwrite an existing file. `make_evidence.py` copies nothing
from test output into a record, so tokens or secrets printed by a test cannot leak through it.
It never records a planned scenario, and records a prefix scenario only when its inputs hold a
result for it (lanes leave `[cm-prefix]` cases out; a result that does arrive is recorded as it
is).

### Catch2 lanes (L1, L2, L6)

`ctest --output-junit` reports one result per CTest test, and every Catch2 executable is one
CTest test. A scenario is one Catch2 test case, so its result has to come from the
executable's own JUnit reporter; the CTest file alone is not enough. A scenario whose case
has no per-case result is recorded as `not-run`, and a passing case whose executable failed
under CTest (crash, sanitizer report at exit) is recorded as `fail`.

Per-case JUnit without changing the test arguments: Catch2 3.x adds a JUnit reporter that
writes to `$XML_OUTPUT_FILE` when `$BAZEL_TEST` is set, next to the default console
reporter. There are two ways to wire it:

1. **Version-independent CMake option (used in CI on Linux, macOS and Windows; works on
   CMake 3.16+ and needs no Python on the test runner):** pass
   `-DMCP_SDK_CATCH2_JUNIT_DIR=<dir>` at configure time. `tests/CMakeLists.txt` creates the
   directory and sets `BAZEL_TEST=1` and `XML_OUTPUT_FILE=<dir>/<test>.xml` on every
   `mcp_add_test` CTest entry.
2. **Runtime launcher (CMake >= 3.29 only):** configure with
   `-DCMAKE_TEST_LAUNCHER=<python3>;<repo>/tools/extensions/catch2_junit_launcher.py` and
   pass `MCP_EXT_JUNIT_DIR=<dir>` when invoking `ctest`.

Child processes inherit both environment variables, so a Catch2 test must not spawn another
Catch2 executable (the helpers the tests spawn today, such as
`mcp_sdk_test_stdio_subprocess_server`, are not Catch2 programs).

```sh
cmake -S . -B build/ci ... -DMCP_SDK_CATCH2_JUNIT_DIR="$PWD/build/junit"
cmake --build build/ci --parallel 4
started=$(date -u +%FT%TZ)
ctest --test-dir build/ci --output-junit "$PWD/build/junit/ctest.xml"; rc=$?
python3 tools/extensions/make_evidence.py --lane L1-unit-linux --exit-code "$rc" \
  --started-at "$started" --finished-at "$(date -u +%FT%TZ)" --compiler "gcc 14.2" \
  --ctest-junit build/junit/ctest.xml --catch2-junit build/junit \
  --out "evidence/L1-unit-linux-$(git rev-parse HEAD).json"
```

Pass the lane's real exit code; `make_evidence.py` records it and does not judge the run.
The lane name starts with the registry lane (`L1-...` records satisfy `L1` scenarios). A
filtered run (`-R`, `-E`, a subset of labels) is not a full lane unless the lane is defined by
that filter. In CI, each lane job archives its JUnit XMLs and lane metadata, and a
final `evidence:collect` job runs `tools/extensions/collect_ci_evidence.py collect` to build
and verify every lane's evidence record.

### Integration lanes (L3, L4)

Scenarios without `case` take the CTest result of `test`: run the lane's CTest label with
`--output-junit` and pass that file as `--ctest-junit`. Record peer versions with
`--peer-version mcp=2.2.0` (repeatable).

### Conformance lane (L5)

Registered L5 scenarios bind their CTest test names (`mcp_sdk_conformance_official_...` in
`tests/extensions/registry/*_l5.json`) and resolve from the lane's `--ctest-junit` file.
`make_evidence.py` also supports scenarios whose `test` is `conformance:<leg>:<scenario>`:
pass the conformance runner's `-o <dir>` as `--conformance` (`fail` if any check is
`FAILURE`, `pass` if none failed and at least one is `SUCCESS`, `skipped` otherwise).

### Lanes whose results are not test cases (L7, L8, L9)

`make_evidence.py` and `collect_ci_evidence.py` resolve these scenarios from inputs that lane
metadata names next to `ctest_junit` (`write-meta` flags in brackets):

| Lane | Scenario `test` | Input | Passes when |
|---|---|---|---|
| L7 | `policy:record-equals-target` | the record of `check_concurrency_policy.py --record` (`--policy`) | every count of the record equals its allow-list entry, every match has one, and every entry is labelled `keep` |
| L7 | `policy:this-capture-listed` | same | the same for `this_capture` alone |
| L7 | `policy:no-unapproved-entry` | same, written with `--against <allow-list at T0>` | no entry is new or raised against T0 without `approved_by`, except a move (`moved_from`) |
| L8 | `soak:<label>` | the soak's `ctest --output-junit` (`--ctest-junit`), its `--repeat` count, the build's `MCP_SDK_SANITIZER` (read from `--build-dir`) | every test of the run carries `<label>` and passed (`--repeat until-fail:N` reports a test as failed once any run failed), N is at least 200, the sanitizer is `thread` |
| L9 | `bench:no-failure` | records of `mcp_sdk_bench_roundtrip --out` (`--bench`) | every scenario of a full set ran and no background error was reported (the benchmark writes no record when a request failed) |
| L9 | `bench:within-threshold` | the same and a baseline record (`--bench-baseline`) | both are full runs with the same `os`, `hardware_concurrency` and `build_type`, and at 64 concurrent requests each transport and method has at least 90 % of the baseline's throughput and at most 110 % of its median latency (decision D12) |

`collect` prints why such a result failed, prefixed with the lane. The pipeline writes L7 in
`lint:codebase-checks` (against the allow-list of the T0 commit `69bf20e2`). L8 and L9 have no
job (plan section 17, amendment D29 d): at a milestone gate they run on the machine of the T0
benchmark baseline, and their records join the pipeline's records of the same commit:

```sh
sha=$(git rev-parse HEAD)   # the commit of the pipeline whose evidence/ artifact is in evidence-$sha/
# L8: the soak, a ThreadSanitizer build, scoped with -R to the concurrency binaries the milestone changed
started=$(date -u +%FT%TZ)
ctest --test-dir build/tsan -L concurrency -R '<binaries>' --repeat until-fail:200 --parallel 4 \
  --output-junit "$PWD/build/soak/junit.xml"; rc=$?
python3 tools/extensions/collect_ci_evidence.py write-meta --lane L8-soak-tsan-macos --out local-meta/L8.json \
  --exit-code "$rc" --started-at "$started" --finished-at "$(date -u +%FT%TZ)" --build-dir build/tsan \
  --repeat 200 --ctest-junit build/soak/junit.xml
# L9: the full benchmark of a Release build with MCP_SDK_BENCHMARKS=ON, compared with the T0 record
started=$(date -u +%FT%TZ)
build/bench/tests/mcp_sdk_bench_roundtrip --out "build/bench/bench-$sha.json" --commit "$sha"; rc=$?
python3 tools/extensions/collect_ci_evidence.py write-meta --lane L9-bench-macos --out local-meta/L9.json \
  --exit-code "$rc" --started-at "$started" --finished-at "$(date -u +%FT%TZ)" --build-dir build/bench \
  --bench "build/bench/bench-$sha.json" --bench-baseline <T0 baseline record>
# Both records are added to the pipeline's, and the gate runs over all of them.
python3 tools/extensions/collect_ci_evidence.py collect --meta-dir local-meta --out-dir "evidence-$sha" \
  --commit "$sha" --host local --expected-lane L8-soak-tsan-macos --expected-lane L9-bench-macos
```

### Pre-fix results: one process per case

`tools/extensions/run_isolated_scenarios.py` runs every selected scenario's Catch2 case in its
own process group, as `<executable> "[<scenario id>]"`, with a timeout, so a hang or a crash in
one case cannot hide the others. It records prefix scenarios before their fix, and can run
active ones the same way.

```sh
python3 tools/extensions/run_isolated_scenarios.py --build-dir build/cm --packages GAP,CM \
  --lane L1-cm-isolated-macos --out evidence/ --timeout 60 --jobs 4 --verify
```

- Selection: the scenarios of `--packages` on registry lane `--scenario-lane` (default `L1`),
  `--state all|active|prefix` (default `all`), optionally narrowed by `--only ID[,ID]`. Planned
  scenarios are never run. `--lane` names the record and starts with the registry lane.
- Executables come from `ctest --test-dir <build> --show-only=json-v1`, else
  `<build>/tests/<test>[.exe]`. A case runs in the working directory CTest gives the test, without
  `BAZEL_TEST` and `XML_OUTPUT_FILE`.
- Results: `pass` (exit 0, at least one case ran), `fail` (any other exit, including the exit
  code of `cm_support::failAndAbandon`), `timeout` (still running after `--timeout` seconds; the
  process group is killed), `crash` (ended by a signal, or a Windows exception status),
  `skipped` (every case that ran was skipped), `not-run` (no executable, or Catch2 reports
  "No tests ran").
- The record has the shape above plus `"runner": "isolated"`, `"timeout_s"` and `"dirty"`; each
  scenario adds `exit_code` or `signal` and `detail`, the last 20 lines of its output with
  bearer tokens, JWTs, `Authorization`/cookie header values and credential parameters
  replaced by `<redacted>`. It is written once as `<out>/<lane>-<commit>-<UTC timestamp>.json`,
  with `commit` = `HEAD`.
- It refuses to start when files under `src/`, `include/` or `tests/` (untracked ones included)
  differ from `HEAD`; `--allow-dirty` runs anyway and records `"dirty": true`.
- Exit 0 when the run completed, whatever the results. With `--verify`, exit 1 and one line
  per mismatch when an active scenario did not pass or a prefix scenario did not fail, crash
  or time out.

The gate reads these records like any other; with `--require-prefix-evidence` it demands such a
result for every prefix scenario of the commit.

### Acceptance

Acceptance uses only the records of the commit under review:

```sh
python3 tools/checks/check_extension_scenarios.py --evidence <all records of the commit> --commit <sha>
```

## Tests of the tooling

```sh
python3 tools/checks/test_check_extension_scenarios.py
python3 tools/extensions/test_make_evidence.py
python3 tools/extensions/test_collect_ci_evidence.py
python3 tools/extensions/test_run_isolated_scenarios.py
```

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
- `lane`: `L1` to `L7` (plan section 7).
- `test`: the CTest test name. For conformance scenarios it is
  `conformance:<leg>:<scenario>`, for example `conformance:server:tasks-lifecycle`
  (`<leg>` is `server`, `client` or `authorization-server`).
- `case`: the Catch2 test case title, exactly as Catch2 reports it (`SCENARIO("x")` is
  `Scenario: x`). Required on `L1` and `L2`; omitted for scenarios whose result is the whole
  CTest test or the conformance scenario.
- Every `L1`/`L2` scenario's id is a tag on exactly one Catch2 test case:
  `TEST_CASE("tasks/get returns the status variant", "[ext][ext_tasks][TSK-P-012]")`.

The plan text names a single `scenario_registry.json` with `requirement_rows` and
`test_name`; the agreed contract is one file per package with `rows`, `test` and `case`, so
that packages do not edit a shared file.

## The gate

`tools/checks/check_extension_scenarios.py` runs inside `tools/checks/run_checks.py`. It exits 1
and prints one line per problem when:

- a registry file or entry is malformed, or an id is malformed or duplicated;
- an `L1`/`L2` scenario's tag is on no Catch2 test case (comments do not count), is on more
  than one, the tagged case has a different title, or `test` is not declared in a
  `tests/**/CMakeLists.txt`;
- a tag that looks like a scenario id is in `tests/**/*.cpp` but in no registry file;
- a required row lacks its positive or negative scenario;
- with `--evidence <dir> --commit <40-hex sha>`: a registry scenario has no `pass` in the
  records of that commit, any record of that commit reports it as anything but `pass`, the
  pass comes from a record of another lane, or a record names a scenario that is not in the
  registry.

```sh
python3 tools/checks/check_extension_scenarios.py
python3 tools/checks/check_extension_scenarios.py --evidence evidence/ --commit "$(git rev-parse HEAD)"
```

## How a lane produces an evidence record

One lane run writes one JSON record (plan section 4) with
`tools/extensions/make_evidence.py`. Records are CI artifacts keyed by commit, never tracked
files, and the writer refuses to overwrite an existing file. Nothing from test output is
copied into a record, so tokens or secrets printed by a test cannot leak through it.

### Catch2 lanes (L1, L2, L6)

`ctest --output-junit` reports one result per CTest test, and every Catch2 executable is one
CTest test. A scenario is one Catch2 test case, so its result has to come from the
executable's own JUnit reporter; the CTest file alone is not enough. A scenario whose case
has no per-case result is recorded as `not-run`, and a passing case whose executable failed
under CTest (crash, sanitizer report at exit) is recorded as `fail`.

Per-case JUnit without changing the test commands: Catch2 3.x adds a JUnit reporter that
writes to `$XML_OUTPUT_FILE` when `$BAZEL_TEST` is set, next to the default console
reporter. `tools/extensions/catch2_junit_launcher.py` sets both per executable
(`<dir>/<executable>.xml`) when `MCP_EXT_JUNIT_DIR` is set. It is attached as the CTest test
launcher, which needs CMake 3.29 or newer (`CMAKE_TEST_LAUNCHER`); the `cmake` package of
Ubuntu 24.04 is 3.28, so a Linux lane needs a newer CMake (for example from `pip`) or runs the
executables directly with `--reporter console --reporter JUnit::out=<dir>/<test>.xml`.
The launcher sets these variables for every test it starts; executables without Catch2 ignore
them. Child processes inherit them, so a Catch2 test must not spawn another Catch2 executable
(the helpers the tests spawn today, such as `mcp_sdk_test_stdio_subprocess_server`, are not
Catch2 programs).

```sh
cmake -S . -B build/ci ... "-DCMAKE_TEST_LAUNCHER=$(command -v python3);$PWD/tools/extensions/catch2_junit_launcher.py"
cmake --build build/ci --parallel 4
started=$(date -u +%FT%TZ)
MCP_EXT_JUNIT_DIR=build/junit ctest --test-dir build/ci -L mode_stateless --output-junit "$PWD/build/junit/ctest.xml"; rc=$?
python3 tools/extensions/make_evidence.py --lane L1-unit-stateless --exit-code "$rc" \
  --started-at "$started" --finished-at "$(date -u +%FT%TZ)" --compiler "gcc 14.2" \
  --ctest-junit build/junit/ctest.xml --catch2-junit build/junit \
  --out "evidence/L1-unit-stateless-$(git rev-parse HEAD).json"
```

Pass the lane's real exit code; `make_evidence.py` records it and does not judge the run.
The lane name starts with the registry lane (`L1-...` records satisfy `L1` scenarios). A
filtered run (`-R`, `-E`, a subset of labels) is not a full lane unless the lane is defined by
that filter.

### Integration lanes (L3, L4)

Scenarios without `case` take the CTest result of `test`: run the lane's CTest label with
`--output-junit` and pass that file as `--ctest-junit`. Record peer versions with
`--peer-version mcp=2.2.0` (repeatable).

### Conformance lane (L5)

Run the conformance runner with `-o <dir>`; it writes one `checks.json` per scenario under
`<dir>/<leg prefix><scenario>-<timestamp>/`. Pass `<dir>` as `--conformance`. A scenario is
`fail` if any check is `FAILURE`, `pass` if none failed and at least one is `SUCCESS`, and
`skipped` otherwise.

### Acceptance

Acceptance uses only the records of the commit under review:

```sh
python3 tools/checks/check_extension_scenarios.py --evidence <all records of the commit> --commit <sha>
```

## Tests of the tooling

```sh
python3 tools/checks/test_check_extension_scenarios.py
python3 tools/extensions/test_make_evidence.py
```

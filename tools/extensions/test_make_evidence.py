#!/usr/bin/env python3
"""Unit tests for tools/extensions/make_evidence.py."""

import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from make_evidence import (  # noqa: E402
    EvidenceError,
    Result,
    build_record,
    case_result,
    derive_results,
    load_catch2_junit,
    load_conformance,
    load_ctest_junit,
    load_policy,
    main,
    resolve,
    write_once,
)
from check_extension_scenarios import Scenario, run as run_gate  # noqa: E402

COMMIT = "0123456789abcdef0123456789abcdef01234567"
SECRET = "eyJhbGciOiJSUzI1NiJ9.secret-token-payload.sig"

CTEST_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="3" failures="1" time="3" timestamp="2026-12-02T13:13:56">
  <testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="0.5" status="run">
    <system-out>All tests passed</system-out>
  </testcase>
  <testcase name="mcp_sdk_test_ext_apps" classname="mcp_sdk_test_ext_apps" time="0.25" status="fail">
    <failure message="Failed"/>
  </testcase>
  <testcase name="mcp_sdk_test_ext_skills" classname="mcp_sdk_test_ext_skills" time="0" status="notrun">
    <skipped message="Required files missing"/>
  </testcase>
</testsuite>
"""

CATCH2_TASKS_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuites>
  <testsuite name="mcp_sdk_test_ext_tasks" errors="0" failures="1" skipped="1" tests="6" time="0.01">
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="tasks/get returns status" time="0.002" status="run"/>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="cancel/terminal task/legacy" time="0.001" status="run"/>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="cancel/terminal task/modern" time="0.003" status="run">
      <failure message="ack == -32602" type="REQUIRE">at ext_tasks_test.cpp:42</failure>
    </testcase>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="cancel/second case" time="0.004" status="run"/>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="skipped case" time="0" status="run">
      <skipped message="SKIP"/>
    </testcase>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="token case" time="0.001" status="run"/>
    <system-out>Authorization: Bearer """ + SECRET + """</system-out>
  </testsuite>
</testsuites>
"""

CATCH2_APPS_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuites>
  <testsuite name="mcp_sdk_test_ext_apps.exe" tests="1">
    <testcase classname="mcp_sdk_test_ext_apps.exe.global" name="ui resource registered" time="0.001" status="run"/>
  </testsuite>
</testsuites>
"""


def scenario(scenario_id, test, case=None, lane="L1", state=None):
    polarity = "positive" if "-P-" in scenario_id else "negative"
    return Scenario(scenario_id, polarity, ("TSK-01",), lane, test, case, "registry", state)


class TempDir:
    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.path = Path(self._tmp.name)

    def write(self, rel, text):
        path = self.path / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def close(self):
        self._tmp.cleanup()


class EvidenceTestBase(unittest.TestCase):
    def setUp(self):
        self.tmp = TempDir()
        self.addCleanup(self.tmp.close)


class JunitInputTests(EvidenceTestBase):
    def test_ctest_results_per_executable(self):
        results = load_ctest_junit([self.tmp.write("ctest.xml", CTEST_XML)])
        self.assertEqual(
            results,
            {
                "mcp_sdk_test_ext_tasks": Result("pass", 500),
                "mcp_sdk_test_ext_apps": Result("fail", 250),
                "mcp_sdk_test_ext_skills": Result("skipped", 0),
            },
        )

    def test_repeated_ctest_runs_keep_the_worst_result(self):
        first = self.tmp.write("a.xml", CTEST_XML)
        second = self.tmp.write("b.xml", CTEST_XML.replace('status="fail"', 'status="run"').replace('<failure message="Failed"/>', ""))
        self.assertEqual(load_ctest_junit([second, first])["mcp_sdk_test_ext_apps"].result, "fail")

    def test_catch2_directory_input_keys_by_executable_without_exe_suffix(self):
        self.tmp.write("junit/tasks.xml", CATCH2_TASKS_XML)
        self.tmp.write("junit/apps.xml", CATCH2_APPS_XML)
        results = load_catch2_junit([self.tmp.path / "junit"])
        self.assertEqual(sorted(results), ["mcp_sdk_test_ext_apps", "mcp_sdk_test_ext_tasks"])
        self.assertEqual(results["mcp_sdk_test_ext_apps"], [("ui resource registered", Result("pass", 1))])

    def test_unparseable_junit_is_an_error(self):
        with self.assertRaises(EvidenceError):
            load_ctest_junit([self.tmp.write("broken.xml", "<testsuite><testcase")])

    def test_missing_catch2_path_is_an_error(self):
        with self.assertRaises(EvidenceError):
            load_catch2_junit([self.tmp.path / "absent"])


class CaseMappingTests(EvidenceTestBase):
    def setUp(self):
        super().setUp()
        self.entries = load_catch2_junit([self.tmp.write("tasks.xml", CATCH2_TASKS_XML)])["mcp_sdk_test_ext_tasks"]
        self.titles = ["tasks/get returns status", "cancel", "cancel/second case", "skipped case", "token case"]

    def test_title_containing_a_slash_matches_exactly(self):
        self.assertEqual(case_result("tasks/get returns status", self.entries, self.titles), Result("pass", 2))

    def test_one_failing_section_fails_the_case(self):
        self.assertEqual(case_result("cancel", self.entries, self.titles), Result("fail", 4))

    def test_longer_title_is_not_attributed_to_its_prefix(self):
        self.assertEqual(case_result("cancel/second case", self.entries, self.titles), Result("pass", 4))
        without_known_title = case_result("cancel", self.entries, ["cancel"])
        self.assertEqual(without_known_title, Result("fail", 8))

    def test_skipped_case_is_not_pass(self):
        self.assertEqual(case_result("skipped case", self.entries, self.titles).result, "skipped")

    def test_absent_case_is_none(self):
        self.assertIsNone(case_result("cancel/second", self.entries, self.titles))

    def test_case_scenario_without_per_case_results_is_not_run(self):
        ctest = {"mcp_sdk_test_ext_tasks": Result("pass", 500)}
        found = resolve(scenario("TSK-P-001", "mcp_sdk_test_ext_tasks", "token case"), ctest, {}, {}, self.titles)
        self.assertEqual(found, Result("not-run", 0))

    def test_passing_case_in_a_failed_executable_is_fail(self):
        catch2 = {"mcp_sdk_test_ext_tasks": self.entries}
        ctest = {"mcp_sdk_test_ext_tasks": Result("fail", 500)}
        found = resolve(scenario("TSK-P-001", "mcp_sdk_test_ext_tasks", "token case"), ctest, catch2, {}, self.titles)
        self.assertEqual(found.result, "fail")

    def test_scenario_without_case_uses_ctest(self):
        ctest = load_ctest_junit([self.tmp.write("ctest.xml", CTEST_XML)])
        self.assertEqual(resolve(scenario("APP-N-001", "mcp_sdk_test_ext_apps", lane="L3"), ctest, {}, {}, []).result, "fail")
        self.assertEqual(resolve(scenario("APP-P-001", "mcp_sdk_test_ext_absent", lane="L3"), ctest, {}, {}, []).result, "not-run")


class ConformanceInputTests(EvidenceTestBase):
    def checks(self, rel, statuses):
        payload = [{"id": f"c{i}", "name": "n", "description": "d", "status": s, "timestamp": "t"} for i, s in enumerate(statuses)]
        return self.tmp.write(rel, json.dumps(payload))

    def test_output_directory_maps_legs_and_nested_names(self):
        self.checks("out/server-tasks-lifecycle-2026-12-02T10-00-00-000Z/checks.json", ["SUCCESS", "INFO"])
        self.checks("out/auth/client-credentials-jwt-2026-12-02T10-00-01-000Z/checks.json", ["SUCCESS", "FAILURE"])
        self.checks("out/authorization-server-dpop-2026-12-02T10-00-02-000Z/checks.json", ["SKIPPED"])
        results = load_conformance([self.tmp.path / "out"])
        self.assertEqual(
            {name: result.result for name, result in results.items()},
            {
                "conformance:server:tasks-lifecycle": "pass",
                "conformance:client:auth/client-credentials-jwt": "fail",
                "conformance:authorization-server:dpop": "skipped",
            },
        )

    def test_single_checks_file(self):
        path = self.checks("server-sep-2640-skills-manifest-2026-12-02T10-00-00-000Z/checks.json", ["SUCCESS"])
        self.assertEqual(load_conformance([path]), {"conformance:server:sep-2640-skills-manifest": Result("pass", 0)})

    def test_rerun_with_a_failure_is_fail(self):
        self.checks("out/server-caching-2026-12-02T10-00-00-000Z/checks.json", ["SUCCESS"])
        self.checks("out/server-caching-2026-12-02T11-00-00-000Z/checks.json", ["FAILURE"])
        self.assertEqual(load_conformance([self.tmp.path / "out"])["conformance:server:caching"].result, "fail")

    def test_directory_without_runner_timestamp_is_an_error(self):
        self.checks("out/whatever/checks.json", ["SUCCESS"])
        with self.assertRaises(EvidenceError):
            load_conformance([self.tmp.path / "out"])


class RecordTests(EvidenceTestBase):
    def record(self, scenarios, lane="L1-unit-stateless", commit=COMMIT, ctest=None, catch2=None, conformance=None):
        return build_record(
            scenarios=scenarios,
            lane=lane,
            commit=commit,
            host="gitlab",
            compiler="gcc 14.2",
            os_name="Ubuntu 24.04",
            peer_versions={"mcp": "2.2.0"},
            started_at="2026-12-02T10:00:00Z",
            finished_at="2026-12-02T10:05:00Z",
            exit_code=0,
            ctest=ctest or {},
            catch2=catch2 or {},
            conformance=conformance or {},
            titles=[],
        )

    def test_record_shape_and_lane_filter(self):
        catch2 = {"mcp_sdk_test_ext_tasks": [("token case", Result("pass", 3))]}
        record = self.record(
            [scenario("TSK-P-001", "mcp_sdk_test_ext_tasks", "token case"), scenario("TSK-P-002", "x", lane="L3")],
            catch2=catch2,
        )
        self.assertEqual(
            record,
            {
                "commit": COMMIT,
                "lane": "L1-unit-stateless",
                "host": "gitlab",
                "toolchain": {"compiler": "gcc 14.2", "os": "Ubuntu 24.04", "peer_versions": {"mcp": "2.2.0"}},
                "started_at": "2026-12-02T10:00:00Z",
                "finished_at": "2026-12-02T10:05:00Z",
                "exit_code": 0,
                "scenarios": [
                    {"id": "TSK-P-001", "result": "pass", "test": "mcp_sdk_test_ext_tasks", "duration_ms": 3, "case": "token case"}
                ],
            },
        )

    def test_conformance_scenario_resolves_from_runner_output(self):
        conformance = {"conformance:server:tasks-lifecycle": Result("pass", 0)}
        record = self.record([scenario("TSK-P-003", "conformance:server:tasks-lifecycle", lane="L5")], lane="L5", conformance=conformance)
        self.assertEqual(record["scenarios"][0]["result"], "pass")

    def test_short_commit_is_refused(self):
        with self.assertRaises(EvidenceError):
            self.record([], commit=COMMIT[:8])

    def test_malformed_lane_is_refused(self):
        with self.assertRaises(EvidenceError):
            self.record([], lane="unit")

    def test_record_is_written_once(self):
        path = self.tmp.path / "evidence" / "l1.json"
        write_once(path, {"a": 1})
        with self.assertRaises(EvidenceError):
            write_once(path, {"a": 2})
        self.assertEqual(json.loads(path.read_text()), {"a": 1})

    def test_lanes_l8_and_l9_are_accepted(self):
        for lane in ("L8", "L8-soak-tsan", "L9-bench"):
            with self.subTest(lane=lane):
                self.assertEqual(self.record([], lane=lane)["lane"], lane)
        with self.assertRaises(EvidenceError):
            self.record([], lane="L10")

    def test_planned_scenario_is_never_recorded(self):
        catch2 = {"mcp_sdk_test_ext_tasks": [("token case", Result("pass", 3))]}
        record = self.record([scenario("TSK-P-001", "", lane="L1", state="planned")], catch2=catch2)
        self.assertEqual(record["scenarios"], [])

    def test_prefix_scenario_without_a_per_case_result_is_left_out(self):
        for executable in ("pass", "fail"):
            with self.subTest(executable=executable):
                ctest = {"mcp_sdk_test_ext_tasks": Result(executable, 500)}
                prefix = scenario("TSK-P-001", "mcp_sdk_test_ext_tasks", "token case", state="prefix")
                self.assertEqual(self.record([prefix], ctest=ctest)["scenarios"], [])

    def test_prefix_scenario_without_case_and_ctest_result_is_left_out(self):
        self.assertEqual(self.record([scenario("TSK-P-001", "mcp_sdk_test_x", lane="L3", state="prefix")], lane="L3")["scenarios"], [])

    def test_prefix_scenario_with_a_result_is_recorded_as_it_is(self):
        for result in ("fail", "pass"):
            with self.subTest(result=result):
                catch2 = {"mcp_sdk_test_ext_tasks": [("token case", Result(result, 3))]}
                prefix = scenario("TSK-P-001", "mcp_sdk_test_ext_tasks", "token case", state="prefix")
                entries = self.record([prefix], catch2=catch2)["scenarios"]
                self.assertEqual(entries, [{"id": "TSK-P-001", "result": result, "test": "mcp_sdk_test_ext_tasks", "duration_ms": 3, "case": "token case"}])


class EndToEndTests(EvidenceTestBase):
    """make_evidence output is accepted or refused by the gate exactly as the results say."""

    def setUp(self):
        super().setUp()
        rows = [{"id": "TSK-01", "package": "TSK", "required": True, "polarity": "both"}]
        self.tmp.write("repo/tests/extensions/rows.json", json.dumps({"rows": rows}))
        self.tmp.write("repo/tests/CMakeLists.txt", "mcp_add_test(mcp_sdk_test_ext_tasks ext_tasks_test.cpp)\n")
        self.tmp.write(
            "repo/tests/ext_tasks_test.cpp",
            'TEST_CASE("token case", "[TSK-P-001]") {}\nTEST_CASE("cancel/second case", "[TSK-N-001]") {}\n'
            'TEST_CASE("cancel", "[x]") {}\n',
        )
        registry = {
            "package": "TSK",
            "scenarios": [
                {"id": "TSK-P-001", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "token case"},
                {"id": "TSK-N-001", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "cancel/second case"},
            ],
        }
        self.tmp.write("repo/tests/extensions/registry/tsk.json", json.dumps(registry))
        self.repo = self.tmp.path / "repo"
        self.catch2 = self.tmp.write("junit/mcp_sdk_test_ext_tasks.xml", CATCH2_TASKS_XML)

    def make(self, out, ctest_xml):
        ctest = self.tmp.write("ctest.xml", ctest_xml)
        args = [
            "--root", str(self.repo), "--commit", COMMIT, "--lane", "L1-unit-stateless", "--out", str(out),
            "--exit-code", "0", "--started-at", "s", "--finished-at", "f", "--compiler", "c",
            "--ctest-junit", str(ctest), "--catch2-junit", str(self.catch2), "--peer-version", "mcp=2.2.0",
        ]
        with contextlib.redirect_stdout(io.StringIO()):
            return main(args)

    def test_passing_lane_satisfies_the_gate(self):
        out = self.tmp.path / "evidence" / "l1.json"
        self.assertEqual(self.make(out, CTEST_XML), 0)
        self.assertEqual(run_gate(self.repo, out.parent, COMMIT), [])

    def test_failed_executable_makes_the_gate_fail(self):
        out = self.tmp.path / "evidence" / "l1.json"
        failing = CTEST_XML.replace(
            '<testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="0.5" status="run">',
            '<testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="0.5" status="fail"><failure message="SIGSEGV"/>',
        )
        self.assertEqual(self.make(out, failing), 0)
        problems = run_gate(self.repo, out.parent, COMMIT)
        self.assertIn(f"TSK-P-001: no pass result in the evidence for commit {COMMIT}", problems)

    def test_record_never_contains_test_output(self):
        out = self.tmp.path / "evidence" / "l1.json"
        self.assertEqual(self.make(out, CTEST_XML), 0)
        text = out.read_text()
        self.assertNotIn(SECRET, text)
        self.assertNotIn("Bearer", text)

    def test_invalid_registry_writes_nothing(self):
        self.tmp.write("repo/tests/extensions/registry/bad.json", "{not json")
        out = self.tmp.path / "evidence" / "l1.json"
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self.make(out, CTEST_XML), 2)
        self.assertFalse(out.exists())

    def test_prefix_and_planned_scenarios_in_a_lane_record(self):
        self.tmp.write(
            "repo/tests/ext_tasks_test.cpp",
            'TEST_CASE("token case", "[TSK-P-001]") {}\nTEST_CASE("cancel/second case", "[TSK-N-001]") {}\n'
            'TEST_CASE("cancel", "[cm-prefix][TSK-P-002]") {}\nTEST_CASE("left out", "[cm-prefix][TSK-P-003]") {}\n',
        )
        stateful = {
            "package": "TSK",
            "scenarios": [
                {"id": "TSK-P-002", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "cancel", "state": "prefix"},
                {"id": "TSK-P-003", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "left out", "state": "prefix"},
                {"id": "TSK-N-002", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "state": "planned"},
            ],
        }
        self.tmp.write("repo/tests/extensions/registry/tsk_more.json", json.dumps(stateful))
        out = self.tmp.path / "evidence" / "l1.json"
        self.assertEqual(self.make(out, CTEST_XML), 0)
        results = {entry["id"]: entry["result"] for entry in json.loads(out.read_text())["scenarios"]}
        self.assertEqual(results, {"TSK-P-001": "pass", "TSK-N-001": "pass", "TSK-P-002": "fail"})
        self.assertEqual(run_gate(self.repo, out.parent, COMMIT), [])
        self.assertEqual(
            run_gate(self.repo, out.parent, COMMIT, True),
            [f"TSK-P-003: state prefix has no fail, crash or timeout result in the evidence for commit {COMMIT}"],
        )


SOAK_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="2" failures="{failures}">
  <testcase name="mcp_sdk_test_runtime" classname="mcp_sdk_test_runtime" time="100" status="run">
    <properties><property name="cmake_labels" value="cm;concurrency;mode_legacy"/></properties>
  </testcase>
  <testcase name="{second}" classname="{second}" time="50" status="{status}">
    {failure}<properties><property name="cmake_labels" value="{labels}"/></properties>
  </testcase>
</testsuite>
"""


def soak_xml(second="mcp_sdk_test_client_model", status="run", labels="cm;concurrency"):
    failure = '<failure message="Failed"/>' if status == "fail" else ""
    return SOAK_XML.format(failures=1 if status == "fail" else 0, second=second, status=status, failure=failure, labels=labels)


def bench_record(at64=None, **fields):
    """A record of a full benchmark run; at64 maps (transport, method) to (req/s, p50 ms) at 64."""
    runs = []
    for transport in ("stdio", "http"):
        for method in ("ping", "tools/call"):
            for concurrency in (1, 64):
                throughput, p50 = (at64 or {}).get((transport, method), (1000.0, 2.0)) if concurrency == 64 else (500.0, 0.1)
                runs.append({"transport": transport, "method": method, "concurrency": concurrency, "requests": 200, "throughput_rps": throughput, "latency_ms": {"p50": p50}})
    record = {"tool": "mcp_sdk_bench_roundtrip", "commit": "c", "os": "Darwin 27.0.0 arm64", "hardware_concurrency": 16, "build_type": "Release", "quick": False, "background_errors": 0, "runs": runs}
    record.update(fields)
    return record


class DerivedInputTests(EvidenceTestBase):
    """The lanes whose results are not test cases: policy (L7), soak (L8) and benchmark (L9)."""

    def derive(self, scenarios=(), policy=(), bench=(), baseline=None, repeat=None, sanitizer=None, ctest=()):
        return derive_results(list(scenarios), policy=list(policy), bench=list(bench), bench_baseline=baseline, repeat=repeat, sanitizer=sanitizer, ctest_paths=list(ctest))

    def bench(self, at64=None, name="bench.json", **fields):
        return self.tmp.write(name, json.dumps(bench_record(at64, **fields)))

    def test_a_policy_record_resolves_its_named_checks_ahead_of_the_case(self):
        checks = {"record-equals-target": {"result": "pass", "problems": []}, "this-capture-listed": {"result": "fail", "problems": ["x"]}}
        path = self.tmp.write("policy.json", json.dumps({"patterns": {}, "total_enforced": 0, "checks": checks}))
        derived, reasons = self.derive(policy=[path])
        self.assertEqual(derived, {"policy:record-equals-target": Result("pass", 0), "policy:this-capture-listed": Result("fail", 0)})
        self.assertEqual(reasons, [])
        target = scenario("TSK-P-001", "policy:record-equals-target", "policy: the record equals the target", lane="L7")
        self.assertEqual(resolve(target, {}, {}, {}, [], derived), Result("pass", 0))
        self.assertEqual(resolve(scenario("TSK-N-001", "policy:this-capture-listed", "statement", lane="L7"), {}, {}, {}, [], derived), Result("fail", 0))
        self.assertEqual(resolve(scenario("TSK-N-002", "policy:no-unapproved-entry", "statement", lane="L7"), {}, {}, {}, [], derived), Result("not-run", 0))

    def test_a_policy_record_without_named_checks_is_refused(self):
        for text in ('{"patterns": {}, "total_enforced": 0}', '{"checks": {"a": {"result": "maybe"}}}', "[]"):
            with self.subTest(text=text):
                with self.assertRaises(EvidenceError):
                    load_policy([self.tmp.write("policy.json", text)])

    def test_a_benchmark_within_the_threshold_passes(self):
        baseline = self.bench(name="base.json")
        now = self.bench({("http", "ping"): (901.0, 2.19)})
        derived, reasons = self.derive(bench=[now], baseline=baseline)
        self.assertEqual(derived, {"bench:no-failure": Result("pass", 0), "bench:within-threshold": Result("pass", 0)})
        self.assertEqual(reasons, [])

    def test_a_benchmark_outside_the_threshold_fails(self):
        baseline = self.bench(name="base.json")
        cases = {
            "throughput": ({("http", "ping"): (899.0, 2.0)}, "bench:within-threshold: bench.json: http ping at 64: 899 req/s, below 0.9 x 1000"),
            "median": ({("stdio", "tools/call"): (1000.0, 2.21)}, "bench:within-threshold: bench.json: stdio tools/call at 64: median 2.210 ms, above 1.1 x 2.000"),
        }
        for name, (at64, reason) in cases.items():
            with self.subTest(name=name):
                derived, reasons = self.derive(bench=[self.bench(at64)], baseline=baseline)
                self.assertEqual(derived["bench:within-threshold"], Result("fail", 0))
                self.assertEqual(derived["bench:no-failure"], Result("pass", 0))
                self.assertEqual(reasons, [reason])

    def test_records_of_another_machine_or_of_a_quick_run_are_not_compared(self):
        baseline = self.bench(name="base.json")
        cases = {
            "machine": ({"hardware_concurrency": 8}, "bench:within-threshold: bench.json has hardware_concurrency 8, the baseline 16"),
            "quick": ({"quick": True}, "bench:within-threshold: bench.json is not the record of a full run"),
        }
        for name, (fields, reason) in cases.items():
            with self.subTest(name=name):
                derived, reasons = self.derive(bench=[self.bench(**fields)], baseline=baseline)
                self.assertEqual(derived["bench:within-threshold"], Result("fail", 0))
                self.assertEqual(reasons, [reason])

    def test_a_benchmark_with_a_missing_scenario_or_a_background_error_fails_no_failure(self):
        partial = bench_record()
        partial["runs"] = [run for run in partial["runs"] if run["transport"] == "stdio"]
        derived, reasons = self.derive(bench=[self.tmp.write("partial.json", json.dumps(partial))])
        self.assertEqual(derived, {"bench:no-failure": Result("fail", 0)})
        self.assertEqual(reasons, ["bench:no-failure: partial.json has no requests for http ping at 1, http ping at 64, http tools/call at 1, http tools/call at 64"])
        derived, reasons = self.derive(bench=[self.bench(background_errors=2)])
        self.assertEqual(derived, {"bench:no-failure": Result("fail", 0)})
        self.assertEqual(reasons, ["bench:no-failure: bench.json reports 2 background errors"])

    def test_a_malformed_benchmark_record_is_refused(self):
        broken = bench_record()
        del broken["runs"][0]["latency_ms"]
        for record in (broken, dict(bench_record(), tool="other")):
            with self.subTest(tool=record["tool"]):
                with self.assertRaises(EvidenceError):
                    self.derive(bench=[self.tmp.write("bench.json", json.dumps(record))])

    def test_a_soak_passes_only_with_its_repeat_count_its_sanitizer_its_label_and_every_run_passed(self):
        soak = [scenario("TSK-P-001", "soak:concurrency", "statement", lane="L8")]
        cases = {
            "pass": (soak_xml(), 200, "thread", []),
            "short": (soak_xml(), 100, "thread", ["soak:concurrency: each test ran at most 100 times, the soak needs 200"]),
            "sanitizer": (soak_xml(), 200, "address", ["soak:concurrency: the build's sanitizer is 'address', the soak needs 'thread'"]),
            "label": (soak_xml(second="mcp_sdk_test_smoke", labels="smoke"), 200, "thread", ["soak:concurrency: tests without the label 'concurrency': mcp_sdk_test_smoke"]),
            "failed": (soak_xml(status="fail"), 200, "thread", ["soak:concurrency: tests that did not pass every run: mcp_sdk_test_client_model"]),
        }
        for name, (xml, repeat, sanitizer, expected) in cases.items():
            with self.subTest(name=name):
                path = self.tmp.write("soak.xml", xml)
                derived, reasons = self.derive(soak, repeat=repeat, sanitizer=sanitizer, ctest=[path])
                self.assertEqual(derived, {"soak:concurrency": Result("fail" if expected else "pass", 150000)})
                self.assertEqual(reasons, expected)
        derived, _ = self.derive(soak, sanitizer="thread", ctest=[self.tmp.write("soak.xml", soak_xml())])
        self.assertEqual(derived, {})

    def test_the_command_line_resolves_benchmark_scenarios(self):
        self.tmp.write("tests/extensions/rows.json", json.dumps({"rows": [{"id": "TSK-01", "package": "TSK", "required": True, "polarity": "both"}]}))
        self.tmp.write(
            "tests/extensions/registry/tsk.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-901", "polarity": "positive", "rows": ["TSK-01"], "lane": "L9", "lane_kind": "milestone", "test": "bench:within-threshold", "case": "within"},
                        {"id": "TSK-N-902", "polarity": "negative", "rows": ["TSK-01"], "lane": "L9", "lane_kind": "milestone", "test": "bench:no-failure", "case": "no failure"},
                    ],
                }
            ),
        )
        baseline = self.bench(name="base.json")
        now = self.bench({("http", "ping"): (800.0, 2.0)})
        out = self.tmp.path / "evidence" / "l9.json"
        arguments = ["--root", str(self.tmp.path), "--lane", "L9-bench-macos", "--out", str(out), "--exit-code", "0", "--compiler", "clang"]
        arguments += ["--started-at", "s", "--finished-at", "f", "--commit", COMMIT, "--bench", str(now), "--bench-baseline", str(baseline)]
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            self.assertEqual(main(arguments), 0)
        self.assertIn("NOTE: bench:within-threshold: bench.json: http ping at 64: 800 req/s, below 0.9 x 1000", printed.getvalue())
        results = {entry["id"]: entry["result"] for entry in json.loads(out.read_text())["scenarios"]}
        self.assertEqual(results, {"TSK-P-901": "fail", "TSK-N-902": "pass"})


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Unit tests for tools/extensions/run_isolated_scenarios.py."""

import contextlib
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timezone
from pathlib import Path
from unittest import mock

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import run_isolated_scenarios as runner  # noqa: E402
from run_isolated_scenarios import CTestEntry, case_timeout, detail_lines, locate, main, parse_ctest_json, redact  # noqa: E402
from check_extension_scenarios import Scenario, check_evidence, load_evidence, load_registry  # noqa: E402

SECRET_JWT = "eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiJ1c2VyLTQyIn0.c2lnbmF0dXJlLWJ5dGVz"
SECRET_OPAQUE = "opaque-access-0123456789"
FAKE_TEST = "mcp_sdk_test_fake"
LANE = "L1-cm-isolated-test"
POSIX_ONLY = unittest.skipIf(os.name == "nt", "the fake test executables are POSIX scripts")

FAKE_SCRIPT = r'''#!{python}
import os, signal, subprocess, sys, time
tag = sys.argv[1] if len(sys.argv) > 1 else ""
print("Filters: " + tag)
print("Randomness seeded to: 42", flush=True)
if os.environ.get("BAZEL_TEST") or os.environ.get("XML_OUTPUT_FILE"):
    print("Catch2 JUnit variables reached the case")
    sys.exit(7)
if os.path.realpath(os.getcwd()) != os.path.realpath({cwd!r}):
    print("wrong working directory " + os.getcwd())
    sys.exit(8)
if tag in ("[TSK-P-001]", "[TSK-N-003]"):
    print("=" * 79)
    print("All tests passed (3 assertions in 1 test case)")
    sys.exit(0)
if tag == "[TSK-N-001]":
    for i in range(40):
        print("noise line %d" % i)
    print("Authorization: Bearer {opaque}")
    print("sent {jwt} to the resource server")
    print('{{"access_token": "{opaque}", "token_type": "Bearer"}}')
    print("REQUIRE( status == 200 ) with expansion: 401 == 200")
    print("=" * 79)
    print("test cases: 1 | 1 failed")
    print("assertions: 2 | 1 passed | 1 failed")
    print()
    sys.exit(1)
if tag == "[TSK-P-002]":
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"])
    with open({pid_file!r}, "w") as handle:
        handle.write(str(child.pid))
    time.sleep(120)
if tag == "[TSK-P-003]":
    os.kill(os.getpid(), signal.SIGTERM)
if tag in ("[TSK-P-004]", "[TSK-N-004]"):
    print("No test cases matched '" + tag + "'")
    print("=" * 79)
    print("No tests ran")
    sys.exit(2)
if tag == "[TSK-P-006]":
    print("=" * 79)
    print("test cases: 1 | 1 skipped")
    print("assertions: - none -")
    sys.exit(4)
print("unexpected tag " + tag)
sys.exit(99)
'''


def entry(scenario_id, state=None, lane="L1", test=FAKE_TEST):
    polarity = "positive" if "-P-" in scenario_id else "negative"
    data = {"id": scenario_id, "polarity": polarity, "rows": ["TSK-01"], "lane": lane, "test": test}
    if lane == "L1":
        data["case"] = f"case {scenario_id}"
    if state is not None:
        data["state"] = state
    return data


REGISTRY = {
    "package": "TSK",
    "scenarios": [
        entry("TSK-P-001"),  # passes
        entry("TSK-N-001"),  # fails, printing credentials
        entry("TSK-P-002", "prefix"),  # hangs, with a child process
        entry("TSK-P-003", "prefix"),  # SIGTERM
        entry("TSK-P-004"),  # no test case carries the tag
        entry("TSK-N-004", "prefix"),  # no test case carries the tag
        entry("TSK-N-003", "prefix"),  # passes
        {"id": "TSK-P-005", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "state": "planned"},
        entry("TSK-P-006"),  # skipped
        entry("TSK-N-002", test="mcp_sdk_test_missing"),  # no executable
        entry("TSK-P-007", lane="L3"),  # other lane
    ],
}
OTHER_PACKAGE = {"package": "APP", "scenarios": [{**entry("APP-P-001"), "rows": ["APP-01"]}]}


def git(root, *args):
    command = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false", *args]
    return subprocess.run(command, cwd=root, check=True, capture_output=True, text=True).stdout


def process_alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    stat = Path(f"/proc/{pid}/stat")
    if stat.is_file():
        # A killed process whose new parent does not reap it stays a zombie.
        return stat.read_text().rsplit(")", 1)[1].split()[0] != "Z"
    return True


class FakeRepo:
    """A git repository with a registry, a tracked source file and a build directory with one fake Catch2 executable."""

    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory()
        base = Path(self._tmp.name).resolve()
        self.root = base / "repo"
        self.build = self.root / "build"
        self.out = base / "evidence"
        self.pid_file = base / "child.pid"
        self.write("tests/extensions/registry/tsk.json", json.dumps(REGISTRY))
        self.write("tests/extensions/registry/app.json", json.dumps(OTHER_PACKAGE))
        self.write("src/x.cpp", "int x = 0;\n")
        self.write("include/x.hpp", "#pragma once\n")
        self.write("README.md", "fake\n")
        fake = self.write(
            f"build/tests/{FAKE_TEST}",
            FAKE_SCRIPT.format(python=sys.executable, cwd=str(self.build), opaque=SECRET_OPAQUE, jwt=SECRET_JWT, pid_file=str(self.pid_file)),
        )
        fake.chmod(0o755)
        git(self.root, "init", "-q")
        toplevel = Path(git(self.root, "rev-parse", "--show-toplevel").strip()).resolve()
        if toplevel != self.root:
            raise RuntimeError(f"fake repository resolved to {toplevel}, not {self.root}")
        git(self.root, "add", "tests", "src", "include", "README.md")
        git(self.root, "commit", "-q", "-m", "fake")
        self.commit = git(self.root, "rev-parse", "HEAD").strip()

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def run(self, *args):
        out, err = io.StringIO(), io.StringIO()
        base = ["--root", str(self.root), "--build-dir", str(self.build), "--packages", "TSK", "--lane", LANE, "--out", str(self.out)]
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = main([*base, "--compiler", "fake-cc 1.0", *args])
        return code, out.getvalue().splitlines(), err.getvalue()

    def records(self):
        return [(path, json.loads(path.read_text())) for path in sorted(self.out.glob("*.json"))]

    def close(self):
        self._tmp.cleanup()


@POSIX_ONLY
class FullRunTests(unittest.TestCase):
    """One run of every selectable scenario, with a hang among them."""

    @classmethod
    def setUpClass(cls):
        cls.repo = FakeRepo()
        leaked = {"BAZEL_TEST": "1", "XML_OUTPUT_FILE": str(cls.repo.root / "leak.xml")}
        with mock.patch.dict(os.environ, leaked):
            cls.code, cls.lines, cls.err = cls.repo.run("--timeout", "2", "--jobs", "8")
        [(cls.path, cls.record)] = cls.repo.records()
        cls.entries = {item["id"]: item for item in cls.record["scenarios"]}

    @classmethod
    def tearDownClass(cls):
        cls.repo.close()

    def test_the_run_completes_with_exit_zero_whatever_the_results(self):
        self.assertEqual(self.code, 0, self.err)
        self.assertTrue(self.lines[-1].startswith(f"wrote {self.path} for {LANE} at {self.repo.commit}: "), self.lines)

    def test_each_case_gets_its_own_result(self):
        results = {scenario_id: item["result"] for scenario_id, item in self.entries.items()}
        self.assertEqual(
            results,
            {
                "TSK-P-001": "pass",
                "TSK-N-001": "fail",
                "TSK-P-002": "timeout",
                "TSK-P-003": "crash",
                "TSK-P-004": "not-run",
                "TSK-N-004": "not-run",
                "TSK-N-003": "pass",
                "TSK-P-006": "skipped",
                "TSK-N-002": "not-run",
            },
        )

    def test_exit_codes_signals_and_durations(self):
        self.assertEqual(self.entries["TSK-P-001"]["exit_code"], 0)
        self.assertEqual(self.entries["TSK-N-001"]["exit_code"], 1)
        self.assertEqual(self.entries["TSK-P-004"]["exit_code"], 2)
        self.assertEqual(self.entries["TSK-P-006"]["exit_code"], 4)
        self.assertEqual(self.entries["TSK-P-003"]["signal"], "SIGTERM")
        self.assertEqual(self.entries["TSK-P-002"]["signal"], "SIGKILL")
        self.assertGreaterEqual(self.entries["TSK-P-002"]["duration_ms"], 1900)
        missing = self.entries["TSK-N-002"]
        self.assertNotIn("exit_code", missing)
        self.assertNotIn("signal", missing)
        self.assertEqual(missing["detail"], ["no executable found for CTest test 'mcp_sdk_test_missing'"])
        self.assertEqual(self.entries["TSK-P-001"]["case"], "case TSK-P-001")
        self.assertEqual(self.entries["TSK-P-001"]["test"], FAKE_TEST)

    def test_the_process_group_of_a_timed_out_case_is_killed(self):
        child = int(self.repo.pid_file.read_text())
        deadline = time.monotonic() + 5
        while process_alive(child) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(process_alive(child), f"child process {child} of the timed-out case survived")

    def test_record_shape_and_file_name(self):
        self.assertRegex(self.path.name, rf"^{LANE}-{self.repo.commit}-\d{{8}}T\d{{9}}Z\.json$")
        record = {key: value for key, value in self.record.items() if key not in ("scenarios", "started_at", "finished_at", "host")}
        self.assertEqual(
            record,
            {
                "commit": self.repo.commit,
                "lane": LANE,
                "toolchain": {"compiler": "fake-cc 1.0", "os": runner.detect_os(), "peer_versions": {}},
                "exit_code": 1,
                "runner": "isolated",
                "timeout_s": 2.0,
                "dirty": False,
            },
        )
        self.assertRegex(self.record["started_at"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")
        self.assertIn(self.record["host"], ("local", "gitlab", "github"))

    def test_planned_and_unselected_scenarios_are_not_run(self):
        for scenario_id in ("TSK-P-005", "TSK-P-007", "APP-P-001"):
            self.assertNotIn(scenario_id, self.entries)

    def test_detail_is_the_redacted_tail_of_the_output(self):
        detail = self.entries["TSK-N-001"]["detail"]
        self.assertEqual(len(detail), 20)
        self.assertEqual(detail[-1], "assertions: 2 | 1 passed | 1 failed")
        self.assertIn("Authorization: <redacted>", detail)
        self.assertIn("sent <redacted> to the resource server", detail)
        self.assertIn('{"access_token": "<redacted>", "token_type": "Bearer"}', detail)
        text = self.path.read_text()
        self.assertNotIn(SECRET_OPAQUE, text)
        self.assertNotIn(SECRET_JWT.split(".")[1], text)

    def test_the_gate_reads_the_record(self):
        problems = []
        records = load_evidence(self.repo.out, self.repo.commit, problems)
        self.assertEqual(problems, [])
        scenarios = load_registry(self.repo.root / "tests" / "extensions" / "registry", problems)
        found = check_evidence(scenarios, records, self.repo.commit, require_prefix_evidence=True)
        label = records[0][0]
        for expected in (
            f"{label}: TSK-N-001 result is 'fail' for commit {self.repo.commit}",
            f"{label}: TSK-P-004 result is 'not-run' for commit {self.repo.commit}",
            f"{label}: TSK-P-006 result is 'skipped' for commit {self.repo.commit}",
            f"{label}: TSK-N-003 passes before its fix: drop state prefix and the cm-prefix tag, or the test does not reach the defect",
            f"TSK-N-004: state prefix has no fail, crash or timeout result in the evidence for commit {self.repo.commit}",
        ):
            self.assertIn(expected, found)
        for quiet in ("TSK-P-001", "TSK-P-002", "TSK-P-003", "TSK-P-005"):
            self.assertFalse(any(quiet in problem for problem in found), (quiet, found))

    def test_the_gate_counts_timeout_and_crash_as_non_pass_for_active_scenarios(self):
        problems = []
        records = load_evidence(self.repo.out, self.repo.commit, problems)
        active = [scenario._replace(state=None) for scenario in load_registry(self.repo.root / "tests" / "extensions" / "registry", problems)]
        found = check_evidence(active, records, self.repo.commit)
        label = records[0][0]
        self.assertIn(f"{label}: TSK-P-002 result is 'timeout' for commit {self.repo.commit}", found)
        self.assertIn(f"{label}: TSK-P-003 result is 'crash' for commit {self.repo.commit}", found)
        self.assertIn(f"TSK-P-002: no pass result in the evidence for commit {self.repo.commit}", found)


@POSIX_ONLY
class RunnerTestBase(unittest.TestCase):
    def setUp(self):
        self.repo = FakeRepo()
        self.addCleanup(self.repo.close)


class VerifyTests(RunnerTestBase):
    def test_verify_passes_when_results_match_the_states(self):
        code, lines, err = self.repo.run("--verify", "--only", "TSK-P-001,TSK-P-003")
        self.assertEqual(code, 0, (lines, err))

    def test_verify_reports_an_active_scenario_that_did_not_pass(self):
        code, lines, _ = self.repo.run("--verify", "--only", "TSK-N-001,TSK-P-001")
        self.assertEqual(code, 1)
        self.assertEqual(lines[-1], "TSK-N-001: active scenario result is 'fail' (expected 'pass')")

    def test_verify_reports_a_prefix_scenario_that_passed(self):
        code, lines, _ = self.repo.run("--verify", "--only", "TSK-N-003")
        self.assertEqual(code, 1)
        self.assertEqual(
            lines[-1], "TSK-N-003: prefix scenario passed: drop state prefix and the cm-prefix tag, or the test does not reach the defect"
        )

    def test_verify_reports_a_prefix_scenario_that_did_not_run(self):
        code, lines, _ = self.repo.run("--verify", "--only", "TSK-N-004")
        self.assertEqual(code, 1)
        self.assertEqual(lines[-1], "TSK-N-004: prefix scenario result is 'not-run' (expected 'fail', 'crash' or 'timeout')")

    def test_without_verify_a_mismatch_still_exits_zero(self):
        code, _, _ = self.repo.run("--only", "TSK-N-001,TSK-N-003")
        self.assertEqual(code, 0)
        [(_, record)] = self.repo.records()
        self.assertEqual({item["id"]: item["result"] for item in record["scenarios"]}, {"TSK-N-001": "fail", "TSK-N-003": "pass"})


class WriteOnceTests(RunnerTestBase):
    def test_an_existing_record_is_never_overwritten(self):
        fixed = datetime(2026, 12, 6, 10, 0, 0, 123000, tzinfo=timezone.utc)
        with mock.patch.object(runner, "utc_now", return_value=fixed):
            self.assertEqual(self.repo.run("--only", "TSK-P-001")[0], 0)
            [(path, _)] = self.repo.records()
            before = path.read_text()
            code, _, err = self.repo.run("--only", "TSK-N-001")
        self.assertEqual(code, 2)
        self.assertIn("written once", err)
        self.assertEqual(path.name, f"{LANE}-{self.repo.commit}-20261206T100000123Z.json")
        self.assertEqual(path.read_text(), before)
        self.assertEqual(len(self.repo.records()), 1)


class DirtyTreeTests(RunnerTestBase):
    def assertRefused(self):
        code, _, err = self.repo.run("--only", "TSK-P-001")
        self.assertEqual(code, 2)
        self.assertIn("--allow-dirty", err)
        self.assertFalse(self.repo.out.exists())
        return err

    def test_modified_tracked_source_is_refused(self):
        self.repo.write("src/x.cpp", "int x = 1;\n")
        self.assertIn("src/x.cpp", self.assertRefused())

    def test_staged_header_change_is_refused(self):
        self.repo.write("include/x.hpp", "#pragma once\nint y;\n")
        git(self.repo.root, "add", "include/x.hpp")
        self.assertIn("include/x.hpp", self.assertRefused())

    def test_untracked_test_source_is_refused(self):
        self.repo.write("tests/new_test.cpp", "\n")
        self.assertIn("tests/new_test.cpp", self.assertRefused())

    def test_changes_outside_src_include_and_tests_do_not_count(self):
        self.repo.write("README.md", "changed\n")
        self.assertEqual(self.repo.run("--only", "TSK-P-001")[0], 0)
        [(_, record)] = self.repo.records()
        self.assertFalse(record["dirty"])

    def test_allow_dirty_runs_and_marks_the_record(self):
        self.repo.write("src/x.cpp", "int x = 1;\n")
        code, lines, _ = self.repo.run("--only", "TSK-P-001", "--allow-dirty")
        self.assertEqual(code, 0)
        self.assertIn("(dirty working tree)", lines[-1])
        [(_, record)] = self.repo.records()
        self.assertTrue(record["dirty"])
        self.assertEqual(record["commit"], self.repo.commit)


class SelectionTests(RunnerTestBase):
    def selected(self, *args):
        code, _, err = self.repo.run(*args)
        self.assertEqual(code, 0, err)
        [(_, record)] = self.repo.records()
        return sorted(item["id"] for item in record["scenarios"])

    def assertUsageError(self, *args, message):
        code, _, err = self.repo.run(*args)
        self.assertEqual(code, 2)
        self.assertIn(message, err)
        self.assertFalse(self.repo.out.exists())

    def test_state_active_runs_only_active_scenarios(self):
        self.assertEqual(self.selected("--state", "active"), ["TSK-N-001", "TSK-N-002", "TSK-P-001", "TSK-P-004", "TSK-P-006"])

    def test_state_prefix_runs_only_prefix_scenarios(self):
        self.assertEqual(self.selected("--state", "prefix", "--only", "TSK-P-003,TSK-N-003"), ["TSK-N-003", "TSK-P-003"])

    def test_only_outside_the_selection_is_refused(self):
        self.assertUsageError("--state", "prefix", "--only", "TSK-P-001", message="outside the selection")

    def test_planned_scenarios_are_never_run(self):
        self.assertUsageError("--only", "TSK-P-005", message="planned scenarios are never run")

    def test_record_lane_must_start_with_the_scenario_lane(self):
        self.assertUsageError("--lane", "L3-cm-isolated", message="--lane must start with the registry lane L1")
        self.assertUsageError("--lane", "L12-x", "--scenario-lane", "L1", message="--lane must start")

    def test_scenario_lane_selects_other_lanes(self):
        self.assertEqual(self.selected("--scenario-lane", "L3", "--lane", "L3-isolated"), ["TSK-P-007"])

    def test_malformed_packages_are_refused(self):
        self.assertUsageError("--packages", "tsk", message="--packages expects registry packages")

    def test_empty_selection_is_refused(self):
        self.assertUsageError("--packages", "ZZZ", message="no scenario of ZZZ on lane L1")


class CTestDiscoveryTests(unittest.TestCase):
    def test_executable_and_working_directory_from_ctest_json(self):
        data = {
            "kind": "ctestInfo",
            "tests": [
                {
                    "name": "mcp_sdk_test_a",
                    "command": ["/usr/bin/python3", "/src/tools/launcher.py", "/b/tests/mcp_sdk_test_a", "~[cm-prefix]"],
                    "properties": [{"name": "LABELS", "value": ["cm"]}, {"name": "WORKING_DIRECTORY", "value": "/b/tests"}, {"name": "TIMEOUT", "value": 1200}],
                },
                {"name": "mcp_sdk_test_b", "properties": [{"name": "WORKING_DIRECTORY", "value": "/b/tests"}, {"name": "TIMEOUT", "value": "soon"}]},
                {"name": "mcp_sdk_test_c", "command": ["/b/tests/mcp_sdk_test_c.exe"]},
            ],
        }
        self.assertEqual(
            parse_ctest_json(data),
            {
                "mcp_sdk_test_a": CTestEntry(Path("/b/tests/mcp_sdk_test_a"), Path("/b/tests"), 1200.0),
                "mcp_sdk_test_b": CTestEntry(None, Path("/b/tests")),
                "mcp_sdk_test_c": CTestEntry(Path("/b/tests/mcp_sdk_test_c.exe"), None),
            },
        )

    def test_locate_falls_back_to_the_tests_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "tests").mkdir()
            (build / "tests" / "mcp_sdk_test_b").write_text("")
            ctest = {"mcp_sdk_test_b": CTestEntry(build / "gone" / "mcp_sdk_test_b", build / "tests", 300.0)}
            self.assertEqual(locate(build, "mcp_sdk_test_b", ctest), CTestEntry(build / "tests" / "mcp_sdk_test_b", build / "tests", 300.0))
            self.assertEqual(locate(build, "mcp_sdk_test_x", {}), CTestEntry(None, build))

    def test_an_active_case_runs_with_the_longer_ctest_timeout_of_its_test(self):
        def scenario(state):
            return Scenario("TSK-P-001", "positive", ("TSK-01",), "L1", "mcp_sdk_test_a", "case", "tsk.json", state)

        slow = CTestEntry(Path("/b/tests/mcp_sdk_test_a"), Path("/b/tests"), 1200.0)
        self.assertEqual(case_timeout(scenario(None), slow, 60.0), 1200.0)
        # A prefix case is expected to fail, crash or hang: it keeps the run's bound.
        self.assertEqual(case_timeout(scenario("prefix"), slow, 60.0), 60.0)
        # The CTest value never shortens the run's bound, and a test without one keeps it.
        self.assertEqual(case_timeout(scenario(None), slow, 2000.0), 2000.0)
        self.assertEqual(case_timeout(scenario(None), CTestEntry(Path("/b/tests/mcp_sdk_test_a"), None), 60.0), 60.0)



class DarwinQuietCrashTests(unittest.TestCase):
    def test_prepare_env_sets_abort_on_error_zero_on_darwin_without_clobbering_explicit_choice(self):
        env = runner.prepare_env(
            {"ASAN_OPTIONS": "detect_leaks=0", "TSAN_OPTIONS": "abort_on_error=1", "BAZEL_TEST": "1"},
            platform="darwin",
        )
        self.assertNotIn("BAZEL_TEST", env)
        self.assertEqual(env["ASAN_OPTIONS"], "detect_leaks=0:abort_on_error=0")
        self.assertEqual(env["TSAN_OPTIONS"], "abort_on_error=1")
        self.assertEqual(env["UBSAN_OPTIONS"], "abort_on_error=0")

    def test_prepare_env_leaves_sanitizer_options_untouched_off_darwin(self):
        env = runner.prepare_env({"PATH": "/usr/bin"}, platform="linux")
        self.assertNotIn("ASAN_OPTIONS", env)

class RedactionTests(unittest.TestCase):
    def test_credentials_are_replaced(self):
        cases = {
            "Authorization: Bearer abc.def-ghi": "Authorization: <redacted>",
            "authorization=Basic dXNlcjpwYXNz": "authorization=<redacted>",
            '"Authorization": "DPoP xyz", "id": 1': '"Authorization": <redacted>',
            "Proxy-Authorization: Basic Zm9vOmJhcg==": "Proxy-Authorization: <redacted>",
            "Cookie: session=abc": "Cookie: <redacted>",
            "Set-Cookie: sid=1; HttpOnly": "Set-Cookie: <redacted>",
            "got bearer tok_123-abc~x/y+z= from cache": "got bearer <redacted> from cache",
            "header Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ== sent": "header Basic <redacted> sent",
            f"id {SECRET_JWT} end": "id <redacted> end",
            "jwe eyJhbGciOiJSU0EtT0FFUCJ9.a2V5.aXY.Y2lwaGVy.dGFn done": "jwe <redacted> done",
            "unpadded aaaaaaaaaaaa.bbbbbbbbbbbb.cccccccccccc here": "unpadded <redacted> here",
            "access_token=abc123&state=x": "access_token=<redacted>&state=x",
            '{"refresh_token": "r-1", "expires_in": 3600}': '{"refresh_token": "<redacted>", "expires_in": 3600}',
            "client_secret: s3cr3t": "client_secret: <redacted>",
            "client_assertion=xyz&grant_type=client_credentials": "client_assertion=<redacted>&grant_type=client_credentials",
            "password=hunter2": "password=<redacted>",
            "token: opaque": "token: <redacted>",
            "db_password=hunter2 csrf_token: abc": "db_password=<redacted> csrf_token: <redacted>",
        }
        for line, expected in cases.items():
            with self.subTest(line=line):
                self.assertEqual(redact(line), expected)

    def test_ordinary_output_is_kept(self):
        for line in (
            "REQUIRE( status == 200 ) with expansion: 401 == 200",
            "tests/concurrency/gap_router_test.cpp:42: FAILED:",
            "exit code: 2",
            "test cases: 1 | 1 failed",
            "CM-ABANDON: request still pending after 2000 ms",
        ):
            with self.subTest(line=line):
                self.assertEqual(redact(line), line)

    def test_detail_keeps_the_last_twenty_lines_without_trailing_blanks(self):
        output = "\n".join(f"line {i}" for i in range(30)) + "\n\n  \n"
        self.assertEqual(detail_lines(output), [f"line {i}" for i in range(10, 30)])

    def test_long_lines_are_cut_after_redaction(self):
        line = "x" * 370 + " Authorization: Bearer " + SECRET_OPAQUE
        [detail] = detail_lines(line)
        self.assertEqual(detail, "x" * 370 + " Authorization: <redacted>")
        [long_detail] = detail_lines("y" * 500 + " plain")
        self.assertEqual(long_detail, "y" * 400 + "...")
        [jwt_detail] = detail_lines("y" * 395 + " " + SECRET_JWT)
        self.assertNotIn("eyJ", jwt_detail)


if __name__ == "__main__":
    unittest.main()

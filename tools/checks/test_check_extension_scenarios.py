#!/usr/bin/env python3
"""Unit tests for tools/checks/check_extension_scenarios.py."""

import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_extension_scenarios import main, parse_test_cases, run  # noqa: E402

COMMIT = "0123456789abcdef0123456789abcdef01234567"
OTHER_COMMIT = "fedcba9876543210fedcba9876543210fedcba98"


def scenario(scenario_id, rows, lane="L1", test="mcp_sdk_test_ext_tasks", case=None, state=None, not_applicable=None, lane_kind=None):
    polarity = "positive" if "-P-" in scenario_id else "negative"
    entry = {"id": scenario_id, "polarity": polarity, "rows": rows, "lane": lane, "test": test}
    if lane in ("L1", "L2"):
        entry["case"] = case if case is not None else f"case {scenario_id}"
    elif case is not None:
        entry["case"] = case
    if state is not None:
        entry["state"] = state
    if not_applicable is not None:
        entry["not_applicable"] = not_applicable
    if lane_kind is not None:
        entry["lane_kind"] = lane_kind
    return entry


def planned(scenario_id, rows, lane="L1"):
    polarity = "positive" if "-P-" in scenario_id else "negative"
    return {"id": scenario_id, "polarity": polarity, "rows": rows, "lane": lane, "state": "planned"}


class TempRepo:
    """A throw-away repository root with rows, registry, tests and CMake files."""

    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.write_rows([("TSK-01", False, "both"), ("TSK-02", False, "both")])
        self.write("tests/CMakeLists.txt", "mcp_add_test(mcp_sdk_test_ext_tasks ext_tasks_test.cpp)\n")

    def close(self):
        self._tmp.cleanup()

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def write_rows(self, rows):
        entries = [{"id": i, "package": i.split("-")[0], "required": r, "polarity": p} for i, r, p in rows]
        self.write("tests/extensions/rows.json", json.dumps({"rows": entries}))

    def write_registry(self, package, scenarios, name=None):
        name = name or package.lower()
        self.write(f"tests/extensions/registry/{name}.json", json.dumps({"package": package, "scenarios": scenarios}))

    def write_cases(self, cases, rel="tests/ext_tasks_test.cpp"):
        body = "".join(f'TEST_CASE("{title}", "[ext]{tags}")\n{{\n}}\n\n' for title, tags in cases)
        self.write(rel, "#include <catch2/catch_test_macros.hpp>\n\n" + body)

    def write_evidence(self, name, commit, lane, results):
        record = {
            "commit": commit,
            "lane": lane,
            "host": "local",
            "toolchain": {"compiler": "c", "os": "o", "peer_versions": {}},
            "started_at": "s",
            "finished_at": "f",
            "exit_code": 0,
            "scenarios": [{"id": i, "result": r, "test": "t", "duration_ms": 1} for i, r in results],
        }
        self.write(f"evidence/{name}.json", json.dumps(record))

    def problems(self, evidence=False, commit=COMMIT, require_prefix=False, notices=None):
        return run(self.root, self.root / "evidence" if evidence else None, commit if evidence else None, require_prefix, notices)


class GateTestBase(unittest.TestCase):
    def setUp(self):
        self.repo = TempRepo()
        self.addCleanup(self.repo.close)

    def write_valid_tsk(self, required=True):
        self.repo.write_rows([("TSK-01", required, "both"), ("TSK-02", False, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"]), scenario("TSK-N-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]"), ("case TSK-N-001", "[TSK-N-001]")])

    def assertProblem(self, fragment, problems):
        self.assertTrue(any(fragment in problem for problem in problems), f"{fragment!r} not in {problems}")


class RegistryShapeTests(GateTestBase):
    def test_empty_registry_with_unrequired_rows_passes(self):
        self.assertEqual(self.repo.problems(), [])

    def test_consistent_registry_passes(self):
        self.write_valid_tsk()
        self.assertEqual(self.repo.problems(), [])

    def test_duplicate_id_across_files_fails(self):
        self.write_valid_tsk()
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])], name="tsk-extra")
        self.assertProblem("duplicate scenario id TSK-P-001", self.repo.problems())

    def test_duplicate_id_in_one_file_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"]), scenario("TSK-P-001", ["TSK-02"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertProblem("duplicate scenario id TSK-P-001", self.repo.problems())

    def test_malformed_ids_fail(self):
        bad = [dict(scenario("TSK-P-001", ["TSK-01"]), id=i) for i in ("TSK-P-12", "tsk-P-001", "TSK-X-001", "TSK-P-0001")]
        self.repo.write_registry("TSK", bad)
        problems = self.repo.problems()
        for scenario_id in ("TSK-P-12", "tsk-P-001", "TSK-X-001", "TSK-P-0001"):
            self.assertProblem(f"malformed scenario id '{scenario_id}'", problems)

    def test_polarity_contradicting_id_fails(self):
        self.repo.write_registry("TSK", [dict(scenario("TSK-P-001", ["TSK-01"]), polarity="negative")])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertProblem("TSK-P-001 has polarity 'negative'", self.repo.problems())

    def test_scenario_filed_under_other_package_fails(self):
        self.repo.write_registry("APP", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertProblem("TSK-P-001 is filed under package APP", self.repo.problems())

    def test_unknown_row_reference_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-99"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertProblem("unknown requirement row 'TSK-99'", self.repo.problems())

    def test_catch2_lane_without_case_fails(self):
        entry = scenario("TSK-P-001", ["TSK-01"])
        del entry["case"]
        self.repo.write_registry("TSK", [entry])
        self.assertProblem('needs the Catch2 "case" title', self.repo.problems())

    def test_missing_rows_file_fails(self):
        (self.repo.root / "tests/extensions/rows.json").unlink()
        self.assertProblem("missing requirement row list", self.repo.problems())


class TagBindingTests(GateTestBase):
    def test_missing_tag_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "")])
        self.assertProblem("no Catch2 test case in tests/**/*.cpp carries the tag [TSK-P-001]", self.repo.problems())

    def test_tag_only_in_comment_does_not_count(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write("tests/ext_tasks_test.cpp", '// TEST_CASE("case TSK-P-001", "[TSK-P-001]")\n/* [TSK-P-001] */\n')
        problems = self.repo.problems()
        self.assertProblem("no Catch2 test case in tests/**/*.cpp carries the tag [TSK-P-001]", problems)
        self.assertFalse(any("orphan" in problem for problem in problems))

    def test_tag_outside_a_test_case_declaration_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write("tests/ext_tasks_test.cpp", 'TEST_CASE("case TSK-P-001", "[ext]")\n{\n  SECTION("[TSK-P-001]") {}\n}\n')
        self.assertProblem("tag [TSK-P-001] is not on a Catch2 test case declaration (tests/ext_tasks_test.cpp:3)", self.repo.problems())

    def test_orphan_tag_fails(self):
        self.write_valid_tsk()
        self.repo.write_cases([("unregistered", "[TSK-N-002]")], rel="tests/ext_tasks_more_test.cpp")
        self.assertProblem("orphan tag [TSK-N-002] in tests (tests/ext_tasks_more_test.cpp:3) has no registry entry", self.repo.problems())

    def test_near_miss_tag_is_reported(self):
        self.repo.write_cases([("typo", "[TSK-P-01]")])
        self.assertProblem("malformed scenario tag [TSK-P-01]", self.repo.problems())

    def test_case_title_mismatch_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], case="registered title")])
        self.repo.write_cases([("actual title", "[TSK-P-001]")])
        self.assertProblem("registry case 'registered title' differs from the tagged test case 'actual title'", self.repo.problems())

    def test_tag_on_two_cases_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]"), ("second", "[TSK-P-001]")])
        self.assertProblem("tag [TSK-P-001] is on 2 test cases", self.repo.problems())

    def test_undeclared_ctest_name_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], test="mcp_sdk_test_ext_typo")])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertProblem("CTest name 'mcp_sdk_test_ext_typo' is not declared", self.repo.problems())

    def test_integration_lane_needs_no_catch2_tag(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L5", test="conformance:server:tasks-lifecycle")])
        self.assertEqual(self.repo.problems(), [])


class RowCoverageTests(GateTestBase):
    def test_required_row_without_negative_scenario_fails(self):
        self.repo.write_rows([("TSK-01", True, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertEqual(self.repo.problems(), ["required row TSK-01 has no negative scenario"])

    def test_required_row_without_positive_scenario_fails(self):
        self.repo.write_rows([("TSK-01", True, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-N-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-N-001", "[TSK-N-001]")])
        self.assertEqual(self.repo.problems(), ["required row TSK-01 has no positive scenario"])

    def test_negative_only_row_is_closed_by_a_negative_scenario(self):
        self.repo.write_rows([("TSK-01", True, "negative-only")])
        self.repo.write_registry("TSK", [scenario("TSK-N-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-N-001", "[TSK-N-001]")])
        self.assertEqual(self.repo.problems(), [])

    def test_negative_only_row_still_needs_its_negative_scenario(self):
        self.repo.write_rows([("TSK-01", True, "negative-only")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertEqual(self.repo.problems(), ["required row TSK-01 has no negative scenario"])

    def test_unrequired_row_is_not_enforced(self):
        self.repo.write_rows([("TSK-01", False, "both")])
        self.assertEqual(self.repo.problems(), [])

    def test_malformed_rows_are_reported(self):
        self.repo.write("tests/extensions/rows.json", json.dumps({"rows": [
            {"id": "TSK-1", "package": "TSK", "required": False},
            {"id": "TSK-02", "package": "APP", "required": False},
            {"id": "TSK-03", "package": "TSK", "required": "yes"},
            {"id": "TSK-04", "package": "TSK", "required": False, "polarity": "positive-only"},
        ]}))
        problems = self.repo.problems()
        self.assertProblem("malformed row id 'TSK-1'", problems)
        self.assertProblem("row TSK-02 has package 'APP'", problems)
        self.assertProblem('row TSK-03 needs a boolean "required"', problems)
        self.assertProblem("row TSK-04 has unknown polarity 'positive-only'", problems)


class EvidenceTests(GateTestBase):
    def test_passing_evidence_for_the_commit_passes(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l1", COMMIT, "L1-unit-stateless", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [])

    def test_missing_evidence_fails(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l1", COMMIT, "L1-unit-stateless", [("TSK-P-001", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [f"TSK-N-001: no pass result in the evidence for commit {COMMIT}"])

    def test_evidence_of_another_commit_does_not_count(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l1", OTHER_COMMIT, "L1-unit-stateless", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        problems = self.repo.problems(evidence=True)
        self.assertProblem(f"no evidence record for commit {COMMIT}", problems)
        self.assertProblem(f"TSK-P-001: no pass result in the evidence for commit {COMMIT}", problems)

    def test_a_failure_in_any_record_fails_despite_a_pass_elsewhere(self):
        self.write_valid_tsk()
        self.repo.write_evidence("linux", COMMIT, "L1-linux", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        self.repo.write_evidence("windows", COMMIT, "L1-windows", [("TSK-P-001", "fail"), ("TSK-N-001", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [f"evidence/windows.json: TSK-P-001 result is 'fail' for commit {COMMIT}"])

    def test_skipped_and_not_run_are_not_pass(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l1", COMMIT, "L1", [("TSK-P-001", "skipped"), ("TSK-N-001", "not-run")])
        problems = self.repo.problems(evidence=True)
        self.assertProblem("TSK-P-001: no pass result", problems)
        self.assertProblem("TSK-N-001: no pass result", problems)

    def test_pass_from_the_wrong_lane_does_not_count(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l3", COMMIT, "L3-python", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        problems = self.repo.problems(evidence=True)
        self.assertProblem("TSK-P-001 belongs to lane L1, record lane is L3-python", problems)
        self.assertProblem("TSK-P-001: no pass result", problems)

    def test_lane_prefix_is_matched_on_a_boundary(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l12", COMMIT, "L12", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        self.assertProblem("TSK-P-001: no pass result", self.repo.problems(evidence=True))

    def test_scenario_unknown_to_the_registry_fails(self):
        self.write_valid_tsk()
        self.repo.write_evidence("l1", COMMIT, "L1", [("TSK-P-001", "pass"), ("TSK-N-001", "pass"), ("TSK-P-009", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), ["evidence/l1.json: scenario TSK-P-009 is not in the registry"])

    def test_short_commit_is_refused(self):
        self.write_valid_tsk()
        self.assertProblem("--commit must be a full 40-character", self.repo.problems(evidence=True, commit=COMMIT[:12]))


class NotApplicableLaneTests(GateTestBase):
    WINDOWS = {"L1-unit-windows": "the scripted child is a POSIX shell script"}
    PASSES = [("TSK-P-001", "pass"), ("TSK-N-001", "pass")]

    def write_tsk(self, not_applicable, state=None):
        self.repo.write_rows([("TSK-01", False, "both"), ("TSK-02", False, "both")])
        self.repo.write_registry(
            "TSK", [scenario("TSK-P-001", ["TSK-01"], state=state, not_applicable=not_applicable), scenario("TSK-N-001", ["TSK-01"])]
        )
        prefix_tag = "[cm-prefix]" if state == "prefix" else ""
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]" + prefix_tag), ("case TSK-N-001", "[TSK-N-001]")])

    def write_windows(self, result):
        self.repo.write_evidence("windows", COMMIT, "L1-unit-windows", [("TSK-P-001", result), ("TSK-N-001", "pass")])

    def test_a_skip_on_a_declared_lane_is_accepted(self):
        self.write_tsk(self.WINDOWS)
        self.repo.write_evidence("linux", COMMIT, "L1-unit-linux", self.PASSES)
        self.write_windows("skipped")
        self.assertEqual(self.repo.problems(evidence=True), [])

    def test_a_skip_on_an_undeclared_lane_still_fails(self):
        self.write_tsk(self.WINDOWS)
        self.repo.write_evidence("linux", COMMIT, "L1-unit-linux", self.PASSES)
        self.repo.write_evidence("macos", COMMIT, "L1-unit-macos", [("TSK-P-001", "skipped"), ("TSK-N-001", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [f"evidence/macos.json: TSK-P-001 result is 'skipped' for commit {COMMIT}"])

    def test_other_results_on_a_declared_lane_still_fail(self):
        for result in ("fail", "not-run"):
            with self.subTest(result=result):
                self.write_tsk(self.WINDOWS)
                self.repo.write_evidence("linux", COMMIT, "L1-unit-linux", self.PASSES)
                self.write_windows(result)
                self.assertEqual(self.repo.problems(evidence=True), [f"evidence/windows.json: TSK-P-001 result is {result!r} for commit {COMMIT}"])

    def test_a_pass_on_a_declared_lane_reports_the_stale_declaration(self):
        self.write_tsk(self.WINDOWS)
        self.repo.write_evidence("linux", COMMIT, "L1-unit-linux", self.PASSES)
        self.write_windows("pass")
        self.assertEqual(
            self.repo.problems(evidence=True),
            ['evidence/windows.json: TSK-P-001 passes on lane L1-unit-windows, which its "not_applicable" names: drop the declaration'],
        )

    def test_a_scenario_skipped_on_every_lane_has_no_pass(self):
        self.write_tsk(self.WINDOWS)
        self.write_windows("skipped")
        self.assertEqual(self.repo.problems(evidence=True), [f"TSK-P-001: no pass result in the evidence for commit {COMMIT}"])

    def test_malformed_declarations_fail(self):
        cases = (
            ({"L1-unit-windows": " "}, 'malformed "not_applicable"'),
            (["L1-unit-windows"], 'malformed "not_applicable"'),
            ({"L1": "no lane of its own"}, "which is not a record lane of L1"),
            ({"L2-auth-off": "another lane"}, "which is not a record lane of L1"),
        )
        for value, fragment in cases:
            with self.subTest(value=value):
                self.write_tsk(value)
                self.assertProblem(fragment, self.repo.problems())

    def test_a_prefix_scenario_cannot_declare_lanes(self):
        self.write_tsk(self.WINDOWS, state="prefix")
        self.assertProblem('TSK-P-001 is prefix and cannot declare "not_applicable" lanes', self.repo.problems())


class CommandLineTests(GateTestBase):
    def run_main(self, *args):
        out = io.StringIO()
        with redirect_stdout(out):
            code = main(["--root", str(self.repo.root), *args])
        return code, out.getvalue().splitlines()

    def test_exit_zero_on_consistent_registry(self):
        self.write_valid_tsk()
        code, lines = self.run_main()
        self.assertEqual(code, 0)
        self.assertTrue(lines[0].startswith("OK:"))

    def test_exit_one_with_one_line_per_problem(self):
        self.repo.write_rows([("TSK-01", True, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("unregistered", "[TSK-N-005]")])
        code, lines = self.run_main()
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            [
                "TSK-P-001: no Catch2 test case in tests/**/*.cpp carries the tag [TSK-P-001]",
                "orphan tag [TSK-N-005] in tests (tests/ext_tasks_test.cpp:3) has no registry entry",
                "required row TSK-01 has no negative scenario",
            ],
        )

    def test_missing_evidence_directory_fails(self):
        self.write_valid_tsk()
        code, lines = self.run_main("--evidence", str(self.repo.root / "nowhere"), "--commit", COMMIT)
        self.assertEqual(code, 1)
        self.assertTrue(any("evidence directory does not exist" in line for line in lines))

    def test_require_prefix_evidence_needs_evidence(self):
        self.write_valid_tsk()
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as raised:
            self.run_main("--require-prefix-evidence")
        self.assertEqual(raised.exception.code, 2)

    def test_require_prefix_evidence_flag_reports_missing_prefix_results(self):
        self.write_valid_tsk()
        self.repo.write_registry("TSK", [scenario("TSK-P-002", ["TSK-02"], state="prefix")], name="tsk-prefix")
        self.repo.write_cases([("case TSK-P-002", "[cm-prefix][TSK-P-002]")], rel="tests/ext_tasks_prefix_test.cpp")
        self.repo.write_evidence("l1", COMMIT, "L1", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])
        evidence = ["--evidence", str(self.repo.root / "evidence"), "--commit", COMMIT]
        self.assertEqual(self.run_main(*evidence)[0], 0)
        code, lines = self.run_main(*evidence, "--require-prefix-evidence")
        self.assertEqual(code, 1)
        self.assertEqual(lines, [f"TSK-P-002: state prefix has no fail, crash or timeout result in the evidence for commit {COMMIT}"])


class StateShapeTests(GateTestBase):
    def test_lanes_l8_and_l9_are_accepted(self):
        self.repo.write_registry(
            "TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L8", lane_kind="milestone"), scenario("TSK-N-001", ["TSK-01"], lane="L9", lane_kind="milestone")]
        )
        self.assertEqual(self.repo.problems(), [])

    def test_lanes_outside_l1_to_l9_are_malformed(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L10"), scenario("TSK-N-001", ["TSK-01"], lane="L0")])
        problems = self.repo.problems()
        self.assertProblem("TSK-P-001 has malformed lane 'L10' (expected L1..L9)", problems)
        self.assertProblem("TSK-N-001 has malformed lane 'L0' (expected L1..L9)", problems)

    def test_unknown_state_fails(self):
        self.repo.write_registry(
            "TSK", [scenario("TSK-P-001", ["TSK-01"], state="active"), dict(scenario("TSK-N-001", ["TSK-01"]), state=None)]
        )
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]"), ("case TSK-N-001", "[TSK-N-001]")])
        problems = self.repo.problems()
        self.assertProblem("TSK-P-001 has unknown state 'active'", problems)
        self.assertProblem("TSK-N-001 has unknown state None", problems)

    def test_planned_needs_no_test_case_tag_or_ctest_name(self):
        self.repo.write_registry("TSK", [planned("TSK-P-001", ["TSK-01"]), planned("TSK-N-001", ["TSK-01"], lane="L6")])
        self.assertEqual(self.repo.problems(), [])

    def test_planned_with_a_test_name_needs_no_declared_ctest_name(self):
        self.repo.write_registry("TSK", [dict(planned("TSK-P-001", ["TSK-01"]), test="mcp_sdk_test_not_yet")])
        self.assertEqual(self.repo.problems(), [])

    def test_planned_shape_package_and_rows_are_still_validated(self):
        self.repo.write_registry(
            "TSK",
            [
                planned("TSK-P-001", ["TSK-99"]),
                dict(planned("TSK-P-002", ["TSK-01"]), polarity="negative"),
                planned("APP-P-001", ["TSK-01"]),
                dict(planned("TSK-P-003", ["TSK-01"]), test=""),
                dict(planned("TSK-P-004", ["TSK-01"]), case=""),
                planned("TSK-P-005", []),
            ],
        )
        problems = self.repo.problems()
        self.assertProblem("TSK-P-001 names unknown requirement row 'TSK-99'", problems)
        self.assertProblem("TSK-P-002 has polarity 'negative'", problems)
        self.assertProblem("APP-P-001 is filed under package TSK", problems)
        self.assertProblem('TSK-P-003 needs a "test" name', problems)
        self.assertProblem('TSK-P-004 has an empty or non-string "case"', problems)
        self.assertProblem('TSK-P-005 needs a non-empty "rows" array', problems)

    def test_planned_tag_in_tests_fails(self):
        self.repo.write_registry("TSK", [planned("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]")])
        self.assertEqual(
            self.repo.problems(),
            ["TSK-P-001: tag [TSK-P-001] is in tests (tests/ext_tasks_test.cpp:3); remove state planned once the test exists"],
        )


class MilestoneLaneTests(GateTestBase):
    """Lanes L8 and L9 run at milestone gates: verified when a record of the lane exists, a notice when not."""

    def setUp(self):
        super().setUp()
        self.repo.write_rows([("TSK-01", True, "both"), ("TSK-02", True, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"]), scenario("TSK-N-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[TSK-P-001]"), ("case TSK-N-001", "[TSK-N-001]")])
        self.repo.write_registry(
            "TSK",
            [
                scenario("TSK-P-901", ["TSK-02"], lane="L9", test="bench:within-threshold", lane_kind="milestone"),
                scenario("TSK-N-902", ["TSK-02"], lane="L9", test="bench:no-failure", lane_kind="milestone"),
            ],
            name="tsk_l9",
        )
        self.repo.write_evidence("l1", COMMIT, "L1-unit-linux", [("TSK-P-001", "pass"), ("TSK-N-001", "pass")])

    def test_an_absent_milestone_lane_is_a_notice_not_a_problem(self):
        notices = []
        self.assertEqual(self.repo.problems(evidence=True, notices=notices), [])
        self.assertEqual(
            notices,
            [f"lane L9 runs at milestone gates and has no record for commit {COMMIT}: TSK-N-902, TSK-P-901 not verified (not run, neither a pass nor a failure)"],
        )

    def test_a_present_milestone_lane_that_passes_passes_without_notice(self):
        self.repo.write_evidence("l9", COMMIT, "L9-bench-macos", [("TSK-P-901", "pass"), ("TSK-N-902", "pass")])
        notices = []
        self.assertEqual(self.repo.problems(evidence=True, notices=notices), [])
        self.assertEqual(notices, [])

    def test_a_present_milestone_lane_that_fails_fails(self):
        self.repo.write_evidence("l9", COMMIT, "L9-bench-macos", [("TSK-P-901", "fail"), ("TSK-N-902", "pass")])
        notices = []
        problems = self.repo.problems(evidence=True, notices=notices)
        self.assertProblem(f"TSK-P-901 result is 'fail' for commit {COMMIT}", problems)
        self.assertProblem(f"TSK-P-901: no pass result in the evidence for commit {COMMIT}", problems)
        self.assertEqual(notices, [])

    def test_a_present_milestone_lane_without_the_scenario_fails(self):
        self.repo.write_evidence("l9", COMMIT, "L9-bench-macos", [("TSK-N-902", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [f"TSK-P-901: no pass result in the evidence for commit {COMMIT}"])

    def test_a_per_push_scenario_without_a_record_still_fails(self):
        self.repo.write_evidence("l1", COMMIT, "L1-unit-linux", [("TSK-P-001", "pass")])
        self.assertEqual(self.repo.problems(evidence=True), [f"TSK-N-001: no pass result in the evidence for commit {COMMIT}"])

    def test_command_line_prints_the_notice_and_passes(self):
        out = io.StringIO()
        with redirect_stdout(out):
            code = main(["--root", str(self.repo.root), "--evidence", str(self.repo.root / "evidence"), "--commit", COMMIT])
        self.assertEqual(code, 0)
        lines = out.getvalue().splitlines()
        self.assertTrue(lines[0].startswith("NOTICE: lane L9 runs at milestone gates"), lines)
        self.assertEqual(lines[-1], "OK: extension scenario registry is consistent with tests and evidence")

    def test_lane_kind_shape(self):
        cases = [
            (scenario("TSK-P-801", ["TSK-02"], lane="L8", test="soak:concurrency"), 'TSK-P-801 is on lane L8, which runs at milestone gates: it needs "lane_kind": "milestone"'),
            (scenario("TSK-P-802", ["TSK-02"], lane="L8", test="soak:concurrency", lane_kind="nightly"), "TSK-P-802 has unknown lane_kind 'nightly'"),
            (scenario("TSK-P-803", ["TSK-02"], lane="L7", test="policy:x", lane_kind="milestone"), "TSK-P-803 has lane_kind 'milestone' but lane L7; only L8 and L9 run at milestone gates"),
        ]
        for entry, fragment in cases:
            with self.subTest(fragment=fragment):
                self.repo.write_registry("TSK", [entry], name="tsk_shape")
                self.assertProblem(fragment, self.repo.problems())
        self.repo.write_registry("TSK", [planned("TSK-P-804", ["TSK-02"], lane="L8")], name="tsk_shape")
        self.assertEqual(self.repo.problems(), [])


class PrefixBindingTests(GateTestBase):
    def test_prefix_scenario_with_cm_prefix_case_passes(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], state="prefix")])
        self.repo.write_cases([("case TSK-P-001", "[concurrency][cm-prefix][TSK-P-001]")])
        self.assertEqual(self.repo.problems(), [])

    def test_prefix_scenario_needs_its_tag_on_a_test_case(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], state="prefix")])
        self.repo.write_cases([("case TSK-P-001", "[cm-prefix]")])
        problems = self.repo.problems()
        self.assertProblem("no Catch2 test case in tests/**/*.cpp carries the tag [TSK-P-001]", problems)

    def test_prefix_scenario_needs_a_matching_title_and_ctest_name(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], test="mcp_sdk_test_typo", case="registered", state="prefix")])
        self.repo.write_cases([("actual", "[cm-prefix][TSK-P-001]")])
        problems = self.repo.problems()
        self.assertProblem("registry case 'registered' differs from the tagged test case 'actual'", problems)
        self.assertProblem("CTest name 'mcp_sdk_test_typo' is not declared", problems)

    def test_prefix_scenario_without_cm_prefix_tag_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], state="prefix")])
        self.repo.write_cases([("case TSK-P-001", "[concurrency][TSK-P-001]")])
        self.assertEqual(
            self.repo.problems(), ["TSK-P-001: state prefix needs the tag [cm-prefix] on its test case (tests/ext_tasks_test.cpp:3)"]
        )

    def test_cm_prefix_inside_another_tag_does_not_count(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], state="prefix")])
        self.repo.write_cases([("case TSK-P-001", "[no-cm-prefix][TSK-P-001]")])
        self.assertProblem("TSK-P-001: state prefix needs the tag [cm-prefix]", self.repo.problems())

    def test_active_scenario_with_cm_prefix_tag_fails(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[cm-prefix][TSK-P-001]")])
        self.assertEqual(
            self.repo.problems(),
            ["TSK-P-001: test case carries [cm-prefix] but the scenario has no state prefix (tests/ext_tasks_test.cpp:3)"],
        )

    def test_cm_prefix_case_without_a_scenario_tag_fails(self):
        self.repo.write_cases([("stray", "[concurrency][cm-prefix]")])
        self.assertEqual(
            self.repo.problems(), ["test case 'stray' (tests/ext_tasks_test.cpp:3) carries [cm-prefix] but no scenario id tag"]
        )

    def test_cm_prefix_rule_covers_a_tagged_case_on_other_lanes(self):
        self.repo.write_registry(
            "TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L5", state="prefix"), scenario("TSK-N-001", ["TSK-01"], lane="L5")]
        )
        self.repo.write_cases([("a", "[TSK-P-001]"), ("b", "[cm-prefix][TSK-N-001]")])
        problems = self.repo.problems()
        self.assertProblem("TSK-P-001: state prefix needs the tag [cm-prefix]", problems)
        self.assertProblem("TSK-N-001: test case carries [cm-prefix] but the scenario has no state prefix", problems)

    def test_prefix_scenario_on_another_lane_needs_no_tagged_case(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L5", state="prefix")])
        self.assertEqual(self.repo.problems(), [])

    def test_case_title_is_checked_on_another_lane_when_the_tag_is_on_a_case(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L5", case="registered")])
        self.repo.write_cases([("actual", "[TSK-P-001]")])
        self.assertProblem("registry case 'registered' differs from the tagged test case 'actual'", self.repo.problems())

    def test_sanitizer_lane_scenario_is_bound_like_a_unit_lane_scenario(self):
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L6", state="prefix")])
        self.assertProblem('TSK-P-001 is on lane L6 and needs the Catch2 "case" title', self.repo.problems())
        title = "case TSK-P-001"
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L6", state="prefix", case=title)])
        self.assertProblem("TSK-P-001: no Catch2 test case in tests/**/*.cpp carries the tag [TSK-P-001]", self.repo.problems())
        self.repo.write_cases([(title, "[cm-prefix][TSK-P-001]"), ("second", "[cm-prefix][TSK-P-001]")])
        self.assertProblem("tag [TSK-P-001] is on 2 test cases", self.repo.problems())
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], lane="L6", state="prefix", case=title, test="mcp_sdk_test_ext_typo")])
        self.repo.write_cases([(title, "[cm-prefix][TSK-P-001]")])
        self.assertProblem("CTest name 'mcp_sdk_test_ext_typo' is not declared", self.repo.problems())


class StateRowCoverageTests(GateTestBase):
    def test_prefix_and_planned_scenarios_do_not_close_a_required_row(self):
        self.repo.write_rows([("TSK-01", True, "both")])
        self.repo.write_registry("TSK", [scenario("TSK-P-001", ["TSK-01"], state="prefix"), planned("TSK-N-001", ["TSK-01"])])
        self.repo.write_cases([("case TSK-P-001", "[cm-prefix][TSK-P-001]")])
        self.assertEqual(
            self.repo.problems(),
            [
                "required row TSK-01 has no positive scenario (its positive scenarios are prefix or planned, which do not count)",
                "required row TSK-01 has no negative scenario (its negative scenarios are prefix or planned, which do not count)",
            ],
        )

    def test_active_scenarios_close_a_row_that_also_has_prefix_and_planned_ones(self):
        self.write_valid_tsk()
        self.repo.write_registry("TSK", [scenario("TSK-P-002", ["TSK-01"], state="prefix"), planned("TSK-N-002", ["TSK-01"])], name="tsk-more")
        self.repo.write_cases([("case TSK-P-002", "[cm-prefix][TSK-P-002]")], rel="tests/ext_tasks_more_test.cpp")
        self.assertEqual(self.repo.problems(), [])


class StateEvidenceTests(GateTestBase):
    def setUp(self):
        super().setUp()
        self.write_valid_tsk()
        self.repo.write_registry("TSK", [scenario("TSK-P-002", ["TSK-01"], state="prefix"), planned("TSK-N-002", ["TSK-01"])], name="tsk-more")
        self.repo.write_cases([("case TSK-P-002", "[cm-prefix][TSK-P-002]")], rel="tests/ext_tasks_more_test.cpp")

    def evidence(self, *extra, lane="L1-unit"):
        self.repo.write_evidence("l1", COMMIT, lane, [("TSK-P-001", "pass"), ("TSK-N-001", "pass"), *extra])

    def test_prefix_and_planned_without_results_pass_by_default(self):
        self.evidence()
        self.assertEqual(self.repo.problems(evidence=True), [])

    def test_result_for_a_planned_scenario_fails(self):
        self.evidence(("TSK-N-002", "not-run"))
        self.assertEqual(
            self.repo.problems(evidence=True), ["evidence/l1.json: TSK-N-002 is planned and has no test, but the record reports 'not-run'"]
        )

    def test_passing_prefix_scenario_fails(self):
        self.evidence(("TSK-P-002", "pass"))
        self.assertEqual(
            self.repo.problems(evidence=True),
            [
                "evidence/l1.json: TSK-P-002 passes before its fix: drop state prefix and the cm-prefix tag, "
                "or the test does not reach the defect"
            ],
        )

    def test_non_pass_prefix_results_are_expected(self):
        for result in ("fail", "crash", "timeout", "not-run", "skipped"):
            with self.subTest(result=result):
                self.evidence(("TSK-P-002", result))
                self.assertEqual(self.repo.problems(evidence=True), [])
                (self.repo.root / "evidence" / "l1.json").unlink()

    def test_prefix_result_from_the_wrong_lane_fails(self):
        self.evidence()
        self.repo.write_evidence("l3", COMMIT, "L3-python", [("TSK-P-002", "fail")])
        self.assertEqual(self.repo.problems(evidence=True), ["evidence/l3.json: TSK-P-002 belongs to lane L1, record lane is L3-python"])

    def test_require_prefix_evidence_without_a_prefix_result_fails(self):
        self.evidence()
        self.assertEqual(
            self.repo.problems(evidence=True, require_prefix=True),
            [f"TSK-P-002: state prefix has no fail, crash or timeout result in the evidence for commit {COMMIT}"],
        )

    def test_require_prefix_evidence_does_not_count_not_run_or_skipped(self):
        self.evidence(("TSK-P-002", "not-run"))
        self.repo.write_evidence("l1-again", COMMIT, "L1-isolated", [("TSK-P-002", "skipped")])
        self.assertProblem("TSK-P-002: state prefix has no fail, crash or timeout result", self.repo.problems(evidence=True, require_prefix=True))

    def test_require_prefix_evidence_is_met_by_a_fail_crash_or_timeout(self):
        for result in ("fail", "crash", "timeout"):
            with self.subTest(result=result):
                self.evidence(("TSK-P-002", result))
                self.assertEqual(self.repo.problems(evidence=True, require_prefix=True), [])
                (self.repo.root / "evidence" / "l1.json").unlink()

    def test_timeout_and_crash_of_an_active_scenario_fail(self):
        self.repo.write_evidence("l1", COMMIT, "L1", [("TSK-P-001", "timeout"), ("TSK-N-001", "crash")])
        problems = self.repo.problems(evidence=True)
        self.assertProblem(f"evidence/l1.json: TSK-P-001 result is 'timeout' for commit {COMMIT}", problems)
        self.assertProblem(f"evidence/l1.json: TSK-N-001 result is 'crash' for commit {COMMIT}", problems)
        self.assertProblem("TSK-P-001: no pass result", problems)


class Catch2ParserTests(unittest.TestCase):
    def test_macro_variants(self):
        text = (
            'TEST_CASE_METHOD(Fixture, "method case", "[a][TSK-P-001]") {}\n'
            'SCENARIO("story", "[b]") {}\n'
            'TEST_CASE(\n    "split "\n    "title",\n    "[c]"\n    "[d]")\n{}\n'
            'TEST_CASE(R"(raw "quoted" title)", "[e]") {}\n'
            'TEST_CASE("escaped \\"quote\\"", "[f]") {}\n'
            'TEST_CASE("no tags") {}\n'
        )
        cases = [(case.title, case.tags, case.line) for case in parse_test_cases(text, "x.cpp")]
        self.assertEqual(
            cases,
            [
                ("method case", ("a", "TSK-P-001"), 1),
                ("Scenario: story", ("b",), 2),
                ("split title", ("c", "d"), 3),
                ('raw "quoted" title', ("e",), 9),
                ('escaped "quote"', ("f",), 10),
                ("no tags", (), 11),
            ],
        )

    def test_commented_and_embedded_macros_are_ignored(self):
        text = '// TEST_CASE("a", "[x]")\n/* TEST_CASE("b") */\nauto s = "TEST_CASE(\\"c\\")";\nMY_TEST_CASE("d", "[y]")\n'
        self.assertEqual(parse_test_cases(text, "x.cpp"), [])


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Unit tests for tools/checks/check_extension_scenarios.py."""

import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_extension_scenarios import main, parse_test_cases, run  # noqa: E402

COMMIT = "0123456789abcdef0123456789abcdef01234567"
OTHER_COMMIT = "fedcba9876543210fedcba9876543210fedcba98"


def scenario(scenario_id, rows, lane="L1", test="mcp_sdk_test_ext_tasks", case=None):
    polarity = "positive" if "-P-" in scenario_id else "negative"
    entry = {"id": scenario_id, "polarity": polarity, "rows": rows, "lane": lane, "test": test}
    if lane in ("L1", "L2"):
        entry["case"] = case if case is not None else f"case {scenario_id}"
    elif case is not None:
        entry["case"] = case
    return entry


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

    def problems(self, evidence=False, commit=COMMIT):
        return run(self.root, self.root / "evidence" if evidence else None, commit if evidence else None)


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

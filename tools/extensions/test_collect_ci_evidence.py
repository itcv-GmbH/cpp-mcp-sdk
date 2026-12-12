#!/usr/bin/env python3
"""Unit tests for tools/extensions/collect_ci_evidence.py."""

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

from collect_ci_evidence import (  # noqa: E402
    collect_and_verify,
    detect_compiler,
    main,
    write_meta_file,
)
from make_evidence import EvidenceError  # noqa: E402

COMMIT = "0123456789abcdef0123456789abcdef01234567"

CTEST_L1_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="1" failures="0">
  <testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="0.2" status="run"/>
</testsuite>
"""

CATCH2_L1_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuites>
  <testsuite name="mcp_sdk_test_ext_tasks" errors="0" failures="0" tests="2">
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="task passes" time="0.01"/>
    <testcase classname="mcp_sdk_test_ext_tasks.global" name="task refused" time="0.01"/>
  </testsuite>
</testsuites>
"""

CTEST_L3_OK_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="1" failures="0">
  <testcase name="mcp_sdk_integration_ext_ok" classname="mcp_sdk_integration_ext_ok" time="0.4" status="run"/>
</testsuite>
"""

CTEST_L3_GAP_FAIL_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="1" failures="1">
  <testcase name="mcp_sdk_integration_ext_gap" classname="mcp_sdk_integration_ext_gap" time="0.3" status="fail">
    <failure message="upstream bug"/>
  </testcase>
</testsuite>
"""

CTEST_L2_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="1" failures="0">
  <testcase name="mcp_sdk_test_auth_oauth_client_disabled" classname="mcp_sdk_test_auth_oauth_client_disabled" time="0.05" status="run"/>
</testsuite>
"""

CATCH2_L2_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuites>
  <testsuite name="mcp_sdk_test_auth_oauth_client_disabled" errors="0" failures="0" tests="1">
    <testcase classname="mcp_sdk_test_auth_oauth_client_disabled.global" name="disabled oauth throws" time="0.01"/>
  </testsuite>
</testsuites>
"""

CTEST_L1_MIXED_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="3" failures="1">
  <testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="0.2" status="run"/>
  <testcase name="mcp_sdk_test_concurrency_teardown_matrix" classname="mcp_sdk_test_concurrency_teardown_matrix" time="4.5" status="run"/>
  <testcase name="mcp_sdk_test_http_client_stop_table_turns_drop" classname="mcp_sdk_test_http_client_stop_table_turns_drop" time="1.0" status="fail">
    <failure message="effect (a)"/>
  </testcase>
</testsuite>
"""


class TempRepo:
    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.write(
            "tests/extensions/rows.json",
            json.dumps({"rows": [{"id": "TSK-01", "package": "TSK", "required": True, "polarity": "both"}]}),
        )
        self.write(
            "tests/CMakeLists.txt",
            "mcp_add_test(mcp_sdk_test_ext_tasks ext_tasks_test.cpp)\n"
            "mcp_add_test(mcp_sdk_test_auth_oauth_client_disabled auth_oauth_client_disabled_test.cpp)\n",
        )
        self.write(
            "tests/integration/CMakeLists.txt",
            "add_test(NAME mcp_sdk_integration_ext_ok COMMAND x)\n"
            "add_test(NAME mcp_sdk_integration_ext_gap COMMAND x)\n",
        )
        self.write(
            "tests/ext_tasks_test.cpp",
            'TEST_CASE("task passes", "[TSK-P-001]") {}\n'
            'TEST_CASE("task refused", "[TSK-N-001]") {}\n',
        )
        self.write(
            "tests/extensions/registry/tsk.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-001", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "task passes"},
                        {"id": "TSK-N-001", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "task refused"},
                    ],
                }
            ),
        )
        self.write(
            "tests/extensions/registry/tsk_l3.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-800", "polarity": "positive", "rows": ["TSK-01"], "lane": "L3", "test": "mcp_sdk_integration_ext_ok"},
                        {"id": "TSK-P-801", "polarity": "positive", "rows": ["TSK-01"], "lane": "L3", "test": "mcp_sdk_integration_ext_gap"},
                    ],
                }
            ),
        )

    def write(self, rel: str, content: str) -> Path:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        return path

    def close(self) -> None:
        self._tmp.cleanup()


class CollectCiEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.repo = TempRepo()
        self.addCleanup(self.repo.close)
        self.meta_dir = self.repo.root / "build" / "ci" / "evidence-meta"
        self.out_dir = self.repo.root / "evidence"

    def _populate_green_lanes(self, include_l3_gap_xml: bool = True, l6_catch2_xml: str = CATCH2_L1_XML) -> None:
        self.repo.write("build/ci/junit-l1.xml", CTEST_L1_XML)
        self.repo.write("build/ci/catch2-l1/mcp_sdk_test_ext_tasks.xml", CATCH2_L1_XML)
        write_meta_file(
            out=self.meta_dir / "L1-unit-linux.json",
            lane="L1-unit-linux",
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-03T10:00:00Z",
            finished_at="2026-12-03T10:01:00Z",
            exit_code=0,
            peer_versions={},
            ctest_junit=["build/ci/junit-l1.xml"],
            catch2_junit=["build/ci/catch2-l1"],
            conformance=[],
        )

        self.repo.write("build/ci/junit-l2.xml", CTEST_L2_XML)
        self.repo.write("build/ci/catch2-l2/mcp_sdk_test_auth_oauth_client_disabled.xml", CATCH2_L2_XML)
        write_meta_file(
            out=self.meta_dir / "L2-auth-off.json",
            lane="L2-auth-off",
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-03T10:00:00Z",
            finished_at="2026-12-03T10:01:00Z",
            exit_code=0,
            peer_versions={},
            ctest_junit=["build/ci/junit-l2.xml"],
            catch2_junit=["build/ci/catch2-l2"],
            conformance=[],
        )

        self.repo.write("build/ci/junit-l3.xml", CTEST_L3_OK_XML)
        l3_junits = ["build/ci/junit-l3.xml"]
        if include_l3_gap_xml:
            self.repo.write("build/ci/junit-l3-gap.xml", CTEST_L3_GAP_FAIL_XML)
            l3_junits.append("build/ci/junit-l3-gap.xml")
        write_meta_file(
            out=self.meta_dir / "L3-interop-python.json",
            lane="L3-interop-python",
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-03T10:00:00Z",
            finished_at="2026-12-03T10:01:00Z",
            exit_code=0,
            peer_versions={"mcp": "2.2.0"},
            ctest_junit=l3_junits,
            catch2_junit=[],
            conformance=[],
        )

        self.repo.write("build/ci/junit-l6.xml", CTEST_L1_XML)
        self.repo.write("build/ci/catch2-l6/mcp_sdk_test_ext_tasks.xml", l6_catch2_xml)
        write_meta_file(
            out=self.meta_dir / "L6-sanitize-address.json",
            lane="L6-sanitize-address",
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-03T10:00:00Z",
            finished_at="2026-12-03T10:01:00Z",
            exit_code=0,
            peer_versions={},
            ctest_junit=["build/ci/junit-l6.xml"],
            catch2_junit=["build/ci/catch2-l6"],
            conformance=[],
        )

    def test_full_green_pipeline_with_explicit_known_gap_passes(self):
        self._populate_green_lanes()
        problems, notices, written = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L2-auth-off", "L3-interop-python", "L6-sanitize-address"],
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=["L6-sanitize-address"],
            require_catch2_lanes=["L2-auth-off"],
            require_ctest_passes=["L2-auth-off:mcp_sdk_test_auth_oauth_client_disabled"],
        )
        self.assertEqual(problems, [])
        self.assertEqual(notices, [])
        self.assertEqual(len(written), 4)
        l1 = json.loads((self.out_dir / f"L1-unit-linux-{COMMIT}.json").read_text())
        self.assertEqual({s["id"]: s["result"] for s in l1["scenarios"]}, {"TSK-P-001": "pass", "TSK-N-001": "pass"})

    def test_known_gap_not_run_fails(self):
        self._populate_green_lanes(include_l3_gap_xml=False)
        problems, _, _ = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L3-interop-python"],
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        self.assertTrue(any("TSK-P-801" in p and "not-run" in p for p in problems), problems)

    def test_unapproved_failure_fails(self):
        self._populate_green_lanes()
        problems, _, _ = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L3-interop-python"],
            known_gaps=[],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        self.assertTrue(any("TSK-P-801" in p for p in problems), problems)

    def test_missing_catch2_case_in_l6_fails(self):
        incomplete_xml = CATCH2_L1_XML.replace('<testcase classname="mcp_sdk_test_ext_tasks.global" name="task refused" time="0.01"/>', "")
        self._populate_green_lanes(l6_catch2_xml=incomplete_xml)
        problems, _, _ = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L3-interop-python", "L6-sanitize-address"],
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=["L6-sanitize-address"],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        self.assertTrue(any("L6-sanitize-address" in p and "TSK-N-001" in p and "not-run" in p for p in problems), problems)

    def test_ctest_level_entries_resolve_on_mixed_lanes(self):
        # The pipeline 32801 shape: a mixed lane whose Catch2 XML covers the plain test
        # but never the CTest-level entries; both matrix cases share one CTest entry;
        # one split entry failed; one binding's entry is missing from the JUnit.
        self.repo.write(
            "tests/extensions/registry/fixture_ctest_level.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-900", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_concurrency_teardown_matrix", "case": "fixture: matrix case one"},
                        {"id": "TSK-P-901", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_concurrency_teardown_matrix", "case": "fixture: matrix case two"},
                        {"id": "TSK-N-902", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_http_client_stop_table_turns_drop", "case": "fixture: failing entry case"},
                        {"id": "TSK-P-903", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_http_client_stop_table_turns_two", "case": "fixture: missing entry case"},
                        {"id": "TSK-N-904", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "fixture: absent case"},
                    ],
                }
            ),
        )
        self.repo.write(
            "tests/fixture_ctest_level.cpp",
            'TEST_CASE("fixture: matrix case one", "[TSK-P-900]") {}\n'
            'TEST_CASE("fixture: matrix case two", "[TSK-P-901]") {}\n'
            'TEST_CASE("fixture: failing entry case", "[TSK-N-902]") {}\n'
            'TEST_CASE("fixture: missing entry case", "[TSK-P-903]") {}\n'
            'TEST_CASE("fixture: absent case", "[TSK-N-904]") {}\n',
        )
        cmake_path = self.repo.root / "tests" / "CMakeLists.txt"
        cmake_path.write_text(
            cmake_path.read_text(encoding="utf-8")
            + "add_test(NAME mcp_sdk_test_concurrency_teardown_matrix COMMAND x)\n"
            + "add_test(NAME mcp_sdk_test_http_client_stop_table_turns_drop COMMAND x)\n"
            + "add_test(NAME mcp_sdk_test_http_client_stop_table_turns_two COMMAND x)\n",
            encoding="utf-8",
        )
        self.repo.write("build/ci/junit-l1.xml", CTEST_L1_MIXED_XML)
        self.repo.write("build/ci/catch2-l1/mcp_sdk_test_ext_tasks.xml", CATCH2_L1_XML)
        write_meta_file(
            out=self.meta_dir / "L1-unit-linux.json",
            lane="L1-unit-linux",
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-13T10:00:00Z",
            finished_at="2026-12-13T10:01:00Z",
            exit_code=1,
            peer_versions={},
            ctest_junit=["build/ci/junit-l1.xml"],
            catch2_junit=["build/ci/catch2-l1"],
            conformance=[],
        )
        problems, _, written = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux"],
            known_gaps=[],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        l1 = json.loads((self.out_dir / f"L1-unit-linux-{COMMIT}.json").read_text())
        self.assertEqual(
            {s["id"]: s["result"] for s in l1["scenarios"]},
            {
                "TSK-P-001": "pass",
                "TSK-N-001": "pass",
                "TSK-P-900": "pass",
                "TSK-P-901": "pass",
                "TSK-N-902": "fail",
                "TSK-P-903": "not-run",
                "TSK-N-904": "not-run",
            },
        )
        self.assertTrue(any("exit_code is 1" in p for p in problems), problems)
        for scenario_id in ("TSK-N-902", "TSK-P-903", "TSK-N-904"):
            self.assertTrue(any(scenario_id in p for p in problems), (scenario_id, problems))
        for scenario_id in ("TSK-P-900", "TSK-P-901"):
            self.assertFalse(any(scenario_id in p for p in problems), (scenario_id, problems))
        self.assertEqual(len(written), 1)

    def test_missing_expected_lane_fails(self):
        self._populate_green_lanes()
        problems, _, _ = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L1-unit-windows"],
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        self.assertTrue(any("L1-unit-windows" in p for p in problems), problems)

    def test_utf8_bom_meta_from_windows_powershell_is_accepted(self):
        self._populate_green_lanes()
        bom_path = self.meta_dir / "L1-unit-windows.json"
        payload = json.loads((self.meta_dir / "L1-unit-linux.json").read_text())
        payload["lane"] = "L1-unit-windows"
        payload["compiler"] = "MSVC 19.41.34120.0"
        payload["os"] = "Windows"
        bom_path.write_bytes(b"\xef\xbb\xbf" + json.dumps(payload).encode("utf-8"))
        problems, _, _ = collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L1-unit-windows", "L3-interop-python"],
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )
        self.assertEqual(problems, [])

    def _add_prefix_and_planned(self) -> None:
        self.repo.write(
            "tests/ext_tasks_prefix_test.cpp",
            'TEST_CASE("task stuck", "[cm-prefix][TSK-P-002]") {}\n',
        )
        self.repo.write(
            "tests/extensions/registry/tsk_cm.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-002", "polarity": "positive", "rows": ["TSK-01"], "lane": "L1", "test": "mcp_sdk_test_ext_tasks", "case": "task stuck", "state": "prefix"},
                        {"id": "TSK-N-002", "polarity": "negative", "rows": ["TSK-01"], "lane": "L1", "state": "planned"},
                    ],
                }
            ),
        )

    def _collect_all_lanes(self, known_gaps=("TSK-P-801",)):
        return collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=["L1-unit-linux", "L2-auth-off", "L3-interop-python", "L6-sanitize-address"],
            known_gaps=list(known_gaps),
            verify_l1_catch2_lanes=["L6-sanitize-address"],
            require_catch2_lanes=["L2-auth-off"],
            require_ctest_passes=["L2-auth-off:mcp_sdk_test_auth_oauth_client_disabled"],
        )

    def test_prefix_and_planned_scenarios_without_results_pass_collect(self):
        self._add_prefix_and_planned()
        self._populate_green_lanes()
        problems, notices, written = self._collect_all_lanes()
        self.assertEqual(problems, [])
        self.assertEqual(notices, [])
        self.assertEqual(len(written), 4)
        record = json.loads((self.out_dir / f"L1-unit-linux-{COMMIT}.json").read_text())
        self.assertEqual({s["id"] for s in record["scenarios"]}, {"TSK-P-001", "TSK-N-001"})

    def test_prefix_result_in_a_lane_junit_is_recorded_as_it_is(self):
        self._add_prefix_and_planned()
        self._populate_green_lanes()
        stuck = '<testcase classname="mcp_sdk_test_ext_tasks.global" name="task stuck" time="0.01">{}</testcase>\n  </testsuite>'
        for result, inner in (("fail", '<failure message="timed out"/>'), ("pass", "")):
            with self.subTest(result=result):
                self.repo.write(
                    "build/ci/catch2-l1/mcp_sdk_test_ext_tasks.xml", CATCH2_L1_XML.replace("</testsuite>", stuck.format(inner))
                )
                for path in self.out_dir.glob("*.json"):
                    path.unlink()
                problems, _, _ = self._collect_all_lanes()
                record = json.loads((self.out_dir / f"L1-unit-linux-{COMMIT}.json").read_text())
                self.assertEqual({s["id"]: s["result"] for s in record["scenarios"]}["TSK-P-002"], result)
                if result == "fail":
                    self.assertEqual(problems, [])
                else:
                    self.assertEqual(len(problems), 1, problems)
                    self.assertIn("TSK-P-002 passes before its fix", problems[0])

    def test_known_gap_naming_a_prefix_scenario_is_refused(self):
        self._add_prefix_and_planned()
        self._populate_green_lanes()
        with self.assertRaises(EvidenceError) as raised:
            self._collect_all_lanes(known_gaps=("TSK-P-801", "TSK-P-002"))
        self.assertIn("TSK-P-002", str(raised.exception))

    def test_detect_compiler_and_cli_write_meta(self):
        cmake_file = self.repo.write(
            "build/ci/CMakeFiles/3.28.3/CMakeCXXCompiler.cmake",
            'set(CMAKE_CXX_COMPILER_ID "GNU")\nset(CMAKE_CXX_COMPILER_VERSION "14.2.0")\n',
        )
        self.assertEqual(detect_compiler(cmake_file.parents[2]), "GNU 14.2.0")
        meta_out = self.meta_dir / "L1-unit-cli.json"
        with contextlib.redirect_stdout(io.StringIO()):
            rc = main(
                [
                    "write-meta",
                    "--lane",
                    "L1-unit-cli",
                    "--out",
                    str(meta_out),
                    "--exit-code",
                    "0",
                    "--started-at",
                    "2026-12-03T10:00:00Z",
                    "--finished-at",
                    "2026-12-03T10:01:00Z",
                    "--build-dir",
                    str(cmake_file.parents[2]),
                    "--os",
                    "Ubuntu 24.04",
                    "--ctest-junit",
                    "build/ci/junit-l1.xml",
                    "--catch2-junit",
                    "build/ci/catch2-l1",
                ]
            )
        self.assertEqual(rc, 0)
        written = json.loads(meta_out.read_text())
        self.assertEqual(written["compiler"], "GNU 14.2.0")
        self.assertEqual(written["catch2_junit"], ["build/ci/catch2-l1"])


if __name__ == "__main__":
    unittest.main()

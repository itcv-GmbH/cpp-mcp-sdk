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


SOAK_XML = """<?xml version="1.0" encoding="UTF-8"?>
<testsuite name="(empty)" tests="1" failures="{failures}">
  <testcase name="mcp_sdk_test_ext_tasks" classname="mcp_sdk_test_ext_tasks" time="30" status="{status}">
    {failure}<properties><property name="cmake_labels" value="cm;concurrency"/></properties>
  </testcase>
</testsuite>
"""


def bench_record(http_ping_rps=1000.0):
    runs = [
        {
            "transport": transport,
            "method": method,
            "concurrency": concurrency,
            "requests": 200,
            "throughput_rps": http_ping_rps if (transport, method, concurrency) == ("http", "ping", 64) else 1000.0,
            "latency_ms": {"p50": 2.0},
        }
        for transport in ("stdio", "http")
        for method in ("ping", "tools/call")
        for concurrency in (1, 64)
    ]
    return {"tool": "mcp_sdk_bench_roundtrip", "os": "Darwin", "hardware_concurrency": 16, "build_type": "Release", "quick": False, "background_errors": 0, "runs": runs}


class PolicyAndMilestoneLaneTests(unittest.TestCase):
    """L7 from the policy record; L8 and L9 verified when present and a notice when absent."""

    def setUp(self):
        self.repo = TempRepo()
        self.addCleanup(self.repo.close)
        self.meta_dir = self.repo.root / "build" / "ci" / "evidence-meta"
        self.out_dir = self.repo.root / "evidence"
        self.repo.write(
            "tests/extensions/registry/tsk_lanes.json",
            json.dumps(
                {
                    "package": "TSK",
                    "scenarios": [
                        {"id": "TSK-P-750", "polarity": "positive", "rows": ["TSK-01"], "lane": "L7", "test": "policy:record-equals-target", "case": "policy: equals the target"},
                        {"id": "TSK-P-850", "polarity": "positive", "rows": ["TSK-01"], "lane": "L8", "lane_kind": "milestone", "test": "soak:concurrency", "case": "soak"},
                        {"id": "TSK-P-950", "polarity": "positive", "rows": ["TSK-01"], "lane": "L9", "lane_kind": "milestone", "test": "bench:within-threshold", "case": "within"},
                        {"id": "TSK-N-950", "polarity": "negative", "rows": ["TSK-01"], "lane": "L9", "lane_kind": "milestone", "test": "bench:no-failure", "case": "no failure"},
                    ],
                }
            ),
        )
        self.repo.write("build/ci/junit-l1.xml", CTEST_L1_XML)
        self.repo.write("build/ci/catch2-l1/mcp_sdk_test_ext_tasks.xml", CATCH2_L1_XML)
        self.meta("L1-unit-linux", ctest_junit=["build/ci/junit-l1.xml"], catch2_junit=["build/ci/catch2-l1"])
        self.repo.write("build/ci/junit-l3.xml", CTEST_L3_OK_XML)
        self.repo.write("build/ci/junit-l3-gap.xml", CTEST_L3_GAP_FAIL_XML)
        self.meta("L3-interop-python", ctest_junit=["build/ci/junit-l3.xml", "build/ci/junit-l3-gap.xml"])
        self.policy("pass")

    def meta(self, lane, exit_code=0, **inputs):
        fields = {"ctest_junit": [], "catch2_junit": [], "conformance": []}
        fields.update(inputs)
        write_meta_file(
            out=self.meta_dir / f"{lane}.json",
            lane=lane,
            compiler="GNU 14.2.0",
            os_name="Ubuntu 24.04",
            started_at="2026-12-20T10:00:00Z",
            finished_at="2026-12-20T10:01:00Z",
            exit_code=exit_code,
            peer_versions={},
            **fields,
        )

    def policy(self, result, exit_code=0):
        checks = {"record-equals-target": {"result": result, "problems": [] if result == "pass" else ["src/a.cpp: mutex: 2 matches, allowed 1"]}}
        self.repo.write("build/ci/policy/record.json", json.dumps({"patterns": {}, "total_enforced": 0, "checks": checks}))
        self.meta("L7-policy", exit_code=exit_code, policy=["build/ci/policy/record.json"])

    def soak(self, status="run", repeat=200, sanitizer="thread"):
        failure = '<failure message="Failed"/>' if status == "fail" else ""
        self.repo.write("build/soak/junit.xml", SOAK_XML.format(failures=int(status == "fail"), status=status, failure=failure))
        self.meta("L8-soak-tsan-macos", ctest_junit=["build/soak/junit.xml"], repeat=repeat, sanitizer=sanitizer)

    def bench(self, http_ping_rps=1000.0):
        self.repo.write("build/bench/base.json", json.dumps(bench_record()))
        self.repo.write("build/bench/now.json", json.dumps(bench_record(http_ping_rps)))
        self.meta("L9-bench-macos", bench=["build/bench/now.json"], bench_baseline="build/bench/base.json")

    def collect(self, expected=("L1-unit-linux", "L3-interop-python", "L7-policy")):
        return collect_and_verify(
            root=self.repo.root,
            meta_dir=self.meta_dir,
            out_dir=self.out_dir,
            commit=COMMIT,
            host="gitlab",
            expected_lanes=list(expected),
            known_gaps=["TSK-P-801"],
            verify_l1_catch2_lanes=[],
            require_catch2_lanes=[],
            require_ctest_passes=[],
        )

    def results(self, lane):
        record = json.loads((self.out_dir / f"{lane}-{COMMIT}.json").read_text())
        return {entry["id"]: entry["result"] for entry in record["scenarios"]}

    def test_the_policy_lane_record_passes_and_milestone_lanes_absent_are_notices(self):
        problems, notices, written = self.collect()
        self.assertEqual(problems, [])
        self.assertEqual(len(written), 3)
        self.assertEqual(self.results("L7-policy"), {"TSK-P-750": "pass"})
        self.assertEqual(
            notices,
            [
                f"lane L8 runs at milestone gates and has no record for commit {COMMIT}: TSK-P-850 not verified (not run, neither a pass nor a failure)",
                f"lane L9 runs at milestone gates and has no record for commit {COMMIT}: TSK-N-950, TSK-P-950 not verified (not run, neither a pass nor a failure)",
            ],
        )

    def test_a_policy_mismatch_fails_the_policy_lane(self):
        self.policy("fail", exit_code=1)
        problems, _, _ = self.collect()
        self.assertEqual(self.results("L7-policy"), {"TSK-P-750": "fail"})
        self.assertIn("lane L7-policy: exit_code is 1 (expected 0)", problems)
        self.assertTrue(any(f"TSK-P-750 result is 'fail' for commit {COMMIT}" in problem for problem in problems), problems)

    def test_a_missing_policy_lane_fails(self):
        (self.meta_dir / "L7-policy.json").unlink()
        problems, _, _ = self.collect()
        self.assertIn("missing expected lane metadata: L7-policy", problems)
        self.assertIn(f"TSK-P-750: no pass result in the evidence for commit {COMMIT}", problems)

    def test_present_milestone_lanes_that_pass_are_verified(self):
        self.soak()
        self.bench()
        problems, notices, written = self.collect()
        self.assertEqual(problems, [])
        self.assertEqual(notices, [])
        self.assertEqual(len(written), 5)
        self.assertEqual(self.results("L8-soak-tsan-macos"), {"TSK-P-850": "pass"})
        self.assertEqual(self.results("L9-bench-macos"), {"TSK-P-950": "pass", "TSK-N-950": "pass"})

    def test_present_milestone_lanes_that_fail_fail(self):
        self.soak(status="fail")
        self.bench(http_ping_rps=800.0)
        problems, notices, _ = self.collect()
        self.assertEqual(notices, [])
        self.assertEqual(self.results("L8-soak-tsan-macos"), {"TSK-P-850": "fail"})
        self.assertEqual(self.results("L9-bench-macos"), {"TSK-P-950": "fail", "TSK-N-950": "pass"})
        self.assertIn("lane L8-soak-tsan-macos: soak:concurrency: tests that did not pass every run: mcp_sdk_test_ext_tasks", problems)
        self.assertIn("lane L9-bench-macos: bench:within-threshold: now.json: http ping at 64: 800 req/s, below 0.9 x 1000", problems)
        for scenario_id in ("TSK-P-850", "TSK-P-950"):
            self.assertTrue(any(f"{scenario_id} result is 'fail'" in problem for problem in problems), (scenario_id, problems))

    def test_a_soak_shorter_than_its_count_or_without_thread_sanitizer_fails(self):
        for repeat, sanitizer in ((50, "thread"), (200, "address")):
            with self.subTest(repeat=repeat, sanitizer=sanitizer):
                for path in self.out_dir.glob("*.json"):
                    path.unlink()
                self.soak(repeat=repeat, sanitizer=sanitizer)
                problems, _, _ = self.collect()
                self.assertEqual(self.results("L8-soak-tsan-macos"), {"TSK-P-850": "fail"})
                self.assertTrue(any("TSK-P-850 result is 'fail'" in problem for problem in problems), problems)

    def test_write_meta_records_the_new_inputs_and_detects_the_sanitizer(self):
        build = self.repo.root / "build" / "tsan"
        self.repo.write("build/tsan/CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\nMCP_SDK_SANITIZER:STRING=thread\n")
        out = self.meta_dir / "L8-cli.json"
        arguments = ["write-meta", "--lane", "L8-cli", "--out", str(out), "--exit-code", "0", "--started-at", "s", "--finished-at", "f"]
        arguments += ["--compiler", "AppleClang 21", "--build-dir", str(build), "--os", "macOS", "--ctest-junit", "build/soak/junit.xml", "--repeat", "200"]
        arguments += ["--policy", "build/ci/policy/record.json", "--bench", "b.json", "--bench-baseline", "base.json"]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(arguments), 0)
        written = json.loads(out.read_text())
        self.assertEqual(
            {key: written[key] for key in ("repeat", "sanitizer", "policy", "bench", "bench_baseline")},
            {"repeat": 200, "sanitizer": "thread", "policy": ["build/ci/policy/record.json"], "bench": ["b.json"], "bench_baseline": "base.json"},
        )


if __name__ == "__main__":
    unittest.main()

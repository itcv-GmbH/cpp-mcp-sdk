#!/usr/bin/env python3
"""Unit tests for tools/coverage/mcp_coverage.py (computation core and lcov command sequence)."""

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPT_DIR = Path(__file__).resolve().parent
TESTDATA = SCRIPT_DIR / "testdata"
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from mcp_coverage import (
    apply_exemptions,
    compute_mode_metrics,
    compute_percent,
    gate_decision,
    is_product_rel,
    lines_to_counts,
    llvm_segments_to_lines,
    load_exemptions,
    load_json,
    main,
    merge_llvm_exports,
    mode_test_env,
    module_for_rel,
    normalize_rel,
    parse_lcov_tracefile,
    parse_llvm_combined,
    parse_llvm_export,
)
from mcp_coverage import CoverageError


class PercentTests(unittest.TestCase):
    def test_rounds_to_two_decimals(self):
        self.assertEqual(compute_percent(1, 3), 33.33)

    def test_zero_total_is_none(self):
        self.assertIsNone(compute_percent(0, 0))

    def test_full_cover(self):
        self.assertEqual(compute_percent(10, 10), 100.0)


class NormalizeRelTests(unittest.TestCase):
    def test_inside_repo(self):
        self.assertEqual(normalize_rel("/repo/src/a.cpp", "/repo"), "src/a.cpp")

    def test_outside_repo_is_none(self):
        self.assertIsNone(normalize_rel("/other/src/a.cpp", "/repo"))

    def test_backslashes_normalized(self):
        if os.sep != "\\":
            # Windows-style absolute paths are outside a POSIX repo root.
            self.assertIsNone(normalize_rel(r"C:\repo\src\a.cpp", "/repo"))
            return
        self.assertEqual(normalize_rel(r"C:\repo\src\a.cpp", r"C:\repo"), "src/a.cpp")


class ProductScopeTests(unittest.TestCase):
    def test_src_is_product(self):
        self.assertTrue(is_product_rel("src/server/server.cpp"))

    def test_include_is_product(self):
        self.assertTrue(is_product_rel("include/mcp/server/server.hpp"))

    def test_non_product_rejected(self):
        self.assertFalse(is_product_rel("tests/server_test.cpp"))
        self.assertFalse(is_product_rel("vcpkg_installed/boost/asio.hpp"))
        self.assertFalse(is_product_rel("examples/foo.cpp"))


class ModuleMappingTests(unittest.TestCase):
    def test_src_module(self):
        self.assertEqual(module_for_rel("src/transport/http/server.cpp"), "transport")

    def test_include_module(self):
        self.assertEqual(module_for_rel("include/mcp/client/client.hpp"), "client")

    def test_include_root_files_are_core(self):
        self.assertEqual(module_for_rel("include/mcp/errors.hpp"), "core")

    def test_src_root_files_are_core(self):
        self.assertEqual(module_for_rel("src/singleton.cpp"), "core")

    def test_non_product_has_no_module(self):
        self.assertIsNone(module_for_rel("tests/server_test.cpp"))


class LlvmSegmentsTests(unittest.TestCase):
    def test_simple_covered_region(self):
        segments = [[1, 1, 1, 1, 1, 0], [3, 1, 1, 1, 0, 0]]
        covered, total = llvm_segments_to_lines(segments)
        self.assertEqual(total, {1, 2, 3})
        self.assertEqual(covered, {1, 2, 3})

    def test_uncovered_region(self):
        segments = [[1, 1, 0, 1, 1, 0], [4, 1, 0, 1, 0, 0]]
        covered, total = llvm_segments_to_lines(segments)
        self.assertEqual(total, {1, 2, 3, 4})
        self.assertEqual(covered, set())

    def test_mixed_regions(self):
        # Segments: covered region 1..2 (count 5), then region 3..6 count 0
        # (the count of a region applies from its start line through the line
        # before the next segment start).
        segments = [[1, 1, 5, 1, 1, 0], [2, 1, 5, 1, 0, 0],
                    [3, 1, 0, 1, 1, 0], [6, 1, 0, 1, 0, 0]]
        covered, total = llvm_segments_to_lines(segments)
        self.assertEqual(total, {1, 2, 3, 4, 5, 6})
        self.assertEqual(covered, {1, 2, 3})

    def test_artificial_segments_ignored(self):
        segments = [[-1, 0, -1, 0, 0, 0], [1, 1, 1, 1, 1, 0], [2, 1, 1, 1, 0, 0]]
        covered, total = llvm_segments_to_lines(segments)
        self.assertEqual(total, {1, 2})
        self.assertEqual(covered, {1, 2})

    def test_empty_segments(self):
        self.assertEqual(llvm_segments_to_lines([]), (set(), set()))


class LlvmExportFixtureTests(unittest.TestCase):
    """Per-binary fallback parsing (segment union across data sets)."""

    @classmethod
    def setUpClass(cls):
        cls.export_obj = json.loads(
            (TESTDATA / "sample_llvm_export.json").read_text(encoding="utf-8"))

    def test_parses_fixture_and_unions_across_data_sets(self):
        result = parse_llvm_export(self.export_obj)
        covered, total = result["/tmp/itcv-checkout/src/server/detail/helpers.cpp"]
        # Data set 1 covers lines 1..6; data set 2 covers lines 7..9; union = all.
        self.assertEqual(total, set(range(1, 10)))
        self.assertEqual(covered, set(range(1, 10)))

    def test_empty_data(self):
        self.assertEqual(parse_llvm_export({"data": []}), {})


class LlvmCombinedFixtureTests(unittest.TestCase):
    """Primary path: one combined export; llvm-cov's native summaries used."""

    @classmethod
    def setUpClass(cls):
        cls.export_obj = json.loads(
            (TESTDATA / "sample_llvm_export.json").read_text(encoding="utf-8"))

    def test_native_summary_is_authoritative(self):
        # helpers.cpp carries summary {count: 9, covered: 6} - the combined
        # view must trust llvm-cov's own (gap/column aware) numbers, not the
        # naive segment union (which would claim 9/9).
        result = parse_llvm_combined(self.export_obj)
        self.assertEqual(result["/tmp/itcv-checkout/src/server/detail/helpers.cpp"], (6, 9))

    def test_file_without_summary_is_omitted(self):
        # server.hpp has no summary in the fixture; the combined parse has no
        # authoritative numbers for it and must not guess.
        result = parse_llvm_combined(self.export_obj)
        self.assertNotIn("/tmp/itcv-checkout/include/mcp/server/server.hpp", result)

    def test_zero_coverage_file_kept_in_denominator(self):
        export_obj = {
            "data": [{"files": [
                {"filename": "/repo/src/server/never_run.cpp",
                 "summary": {"lines": {"count": 10, "covered": 0, "percent": 0.0}}},
            ]}]
        }
        result = parse_llvm_combined(export_obj)
        self.assertEqual(result["/repo/src/server/never_run.cpp"], (0, 10))

    def test_empty_data(self):
        self.assertEqual(parse_llvm_combined({"data": []}), {})


class LlvmMergeTests(unittest.TestCase):
    def test_unions_across_binaries(self):
        one = {"/repo/src/a.cpp": ({1, 2}, {1, 2, 3})}
        two = {"/repo/src/a.cpp": ({2, 4}, {2, 3, 4})}
        merged = merge_llvm_exports([one, two])
        covered, total = merged["/repo/src/a.cpp"]
        self.assertEqual(total, {1, 2, 3, 4})
        self.assertEqual(covered, {1, 2, 4})


class LcovTracefileFixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.trace = (TESTDATA / "sample_lcov.info").read_text(encoding="utf-8")

    def test_parses_files_and_counts(self):
        files = parse_lcov_tracefile(self.trace)
        self.assertEqual(
            files["/tmp/itcv-checkout/src/server/detail/helpers.cpp"],
            {10: 1, 11: 1, 12: 0, 13: 1})
        self.assertEqual(
            files["/tmp/itcv-checkout/src/client/client.cpp"],
            {20: 0, 21: 3})

    def test_lines_to_counts(self):
        self.assertEqual(lines_to_counts({1: 5, 2: 0, 3: 5}), (2, 3))
        self.assertEqual(lines_to_counts({}), (0, 0))
        # Initial (zero) tracefiles must parse to fully uncovered counts.
        self.assertEqual(lines_to_counts({1: 0, 2: 0}), (0, 2))


class ExemptionManifestTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def write_manifest(self, obj):
        path = Path(self.tmp.name) / "manifest.json"
        path.write_text(json.dumps(obj), encoding="utf-8")
        return str(path)

    def test_valid_manifest_parses(self):
        path = self.write_manifest(
            {"schema_version": 1,
             "exempt_files": [{"path": "src/a.cpp", "reason": "platform stub"}]})
        self.assertEqual(load_exemptions(path), [("src/a.cpp", "platform stub")])

    def test_no_manifest_means_no_exemptions(self):
        self.assertEqual(load_exemptions(""), [])

    def test_out_of_scope_path_rejected(self):
        path = self.write_manifest(
            {"schema_version": 1,
             "exempt_files": [{"path": "tests/foo_test.cpp", "reason": "nope"}]})
        with self.assertRaises(CoverageError):
            load_exemptions(path)

    def test_missing_reason_rejected(self):
        path = self.write_manifest(
            {"schema_version": 1, "exempt_files": [{"path": "src/a.cpp"}]})
        with self.assertRaises(CoverageError):
            load_exemptions(path)


class ApplyExemptionsTests(unittest.TestCase):
    FILE_LINES = {
        "src/a.cpp": (2, 3),
        "src/b.cpp": (1, 3),
        "src/stub/c.cpp": (1, 2),
    }

    def test_exact_and_glob_exemption(self):
        notes = []
        kept, exempted = apply_exemptions(
            self.FILE_LINES,
            [("src/a.cpp", "platform stub"), ("src/stub/*.cpp", "dead code")],
            notes)
        self.assertEqual(sorted(kept), ["src/b.cpp"])
        self.assertEqual([e["path"] for e in exempted], ["src/a.cpp", "src/stub/c.cpp"])
        self.assertEqual(exempted[0]["reason"], "platform stub")

    def test_unmatched_pattern_is_noted(self):
        notes = []
        apply_exemptions(self.FILE_LINES, [("src/zzz.cpp", "stale")], notes)
        self.assertTrue(any("matched no measured file" in note for note in notes))


class ModeMetricsTests(unittest.TestCase):
    def test_overall_percent(self):
        metrics = compute_mode_metrics(
            {"src/server/a.cpp": (2, 3), "src/client/b.cpp": (1, 4)}, [])
        self.assertEqual(metrics["overall"]["covered_lines"], 3)
        self.assertEqual(metrics["overall"]["total_lines"], 7)
        self.assertEqual(metrics["overall"]["percent"], 42.86)
        self.assertIn("server", metrics["modules"])
        self.assertIn("client", metrics["modules"])

    def test_exemptions_removed_from_both_sides(self):
        metrics = compute_mode_metrics(
            {"src/server/a.cpp": (2, 3), "src/server/b.cpp": (0, 3)},
            [("src/server/b.cpp", "fatal stub")])
        self.assertEqual(metrics["overall"]["total_lines"], 3)
        self.assertEqual(metrics["overall"]["percent"], 66.67)
        self.assertEqual(len(metrics["exempted_files"]), 1)

    def test_separate_mode_percentages(self):
        legacy = compute_mode_metrics({"src/server/a.cpp": (2, 2)}, [])
        stateless = compute_mode_metrics({"src/server/a.cpp": (1, 2)}, [])
        self.assertEqual(legacy["overall"]["percent"], 100.0)
        self.assertEqual(stateless["overall"]["percent"], 50.0)


class GateDecisionTests(unittest.TestCase):
    def make_metrics(self, percent):
        total = 100
        covered = int(round(percent * total / 100.0))
        return {"overall": {"total_lines": total, "covered_lines": covered,
                            "percent": percent}}

    def test_above_threshold_passes(self):
        decision = gate_decision({"legacy": self.make_metrics(90.0)}, 80)
        self.assertTrue(decision["pass"])
        self.assertEqual(decision["failures"], [])

    def test_below_threshold_fails(self):
        decision = gate_decision({"legacy": self.make_metrics(70.0)}, 80)
        self.assertFalse(decision["pass"])
        self.assertEqual(decision["failures"][0]["mode"], "legacy")

    def test_at_threshold_passes(self):
        decision = gate_decision({"legacy": self.make_metrics(80.0)}, 80)
        self.assertTrue(decision["pass"])

    def test_weak_mode_not_masked_by_strong_mode(self):
        decision = gate_decision({"legacy": self.make_metrics(95.0),
                                  "stateless": self.make_metrics(60.0)}, 80)
        self.assertFalse(decision["pass"])
        self.assertEqual([f["mode"] for f in decision["failures"]], ["stateless"])
        self.assertTrue(decision["modes"]["legacy"]["pass"])
        self.assertFalse(decision["modes"]["stateless"]["pass"])

    def test_per_mode_fails_even_when_aggregate_would_pass(self):
        decision = gate_decision({"legacy": self.make_metrics(95.0),
                                  "stateless": self.make_metrics(79.9)}, 80)
        self.assertFalse(decision["pass"])
        self.assertEqual([f["mode"] for f in decision["failures"]], ["stateless"])

    def test_per_mode_override_applies(self):
        decision = gate_decision({"legacy": self.make_metrics(70.0),
                                  "stateless": self.make_metrics(60.0)}, 80,
                                 {"legacy": 68, "stateless": 55})
        self.assertTrue(decision["pass"])
        self.assertEqual(decision["modes"]["legacy"]["threshold"], 68)
        self.assertEqual(decision["modes"]["stateless"]["threshold"], 55)

    def test_override_isolated_per_mode(self):
        decision = gate_decision({"legacy": self.make_metrics(70.0),
                                  "stateless": self.make_metrics(70.0)}, 80,
                                 {"stateless": 55})
        self.assertFalse(decision["pass"])
        self.assertEqual([f["mode"] for f in decision["failures"]], ["legacy"])
        self.assertEqual(decision["modes"]["legacy"]["threshold"], 80)

    def test_invalid_override_raises(self):
        with self.assertRaises(CoverageError):
            gate_decision({"legacy": self.make_metrics(70.0)}, 80, {"legacy": 120})

    def test_no_data_mode_fails_loudly(self):
        metrics = {"overall": {"total_lines": 0, "covered_lines": 0, "percent": None}}
        decision = gate_decision({"stateless": metrics,
                                  "legacy": self.make_metrics(95.0)}, 80)
        self.assertFalse(decision["pass"])
        self.assertIn("no coverage data", decision["failures"][0]["reason"])


class ModeEnvTests(unittest.TestCase):
    """Profile env propagation: per-mode runs must set MCP_SDK_PROTOCOL_MODE."""

    def test_stateless_profile_env_propagated(self):
        env = mode_test_env({"id": "stateless", "env": {"MCP_SDK_PROTOCOL_MODE": "2026-07-28"}}, {})
        self.assertEqual(env["MCP_SDK_PROTOCOL_MODE"], "2026-07-28")

    def test_legacy_profile_env_propagated(self):
        env = mode_test_env({"id": "legacy", "env": {"MCP_SDK_PROTOCOL_MODE": "legacy"}}, {})
        self.assertEqual(env["MCP_SDK_PROTOCOL_MODE"], "legacy")

    def test_extra_env_passthrough_and_precedence(self):
        env = mode_test_env({"env": {"MCP_SDK_PROTOCOL_MODE": "legacy"}},
                            {"LLVM_PROFILE_FILE": "/tmp/run-%p.profraw"})
        self.assertEqual(env["MCP_SDK_PROTOCOL_MODE"], "legacy")
        self.assertEqual(env["LLVM_PROFILE_FILE"], "/tmp/run-%p.profraw")
        env = mode_test_env({"env": {"MCP_SDK_PROTOCOL_MODE": "legacy"}},
                            {"MCP_SDK_PROTOCOL_MODE": "overridden"})
        self.assertEqual(env["MCP_SDK_PROTOCOL_MODE"], "overridden")

    def test_missing_mode_env_produces_no_key(self):
        env = mode_test_env({"id": "legacy", "env": {}}, {"PATH": "/bin"})
        self.assertNotIn("MCP_SDK_PROTOCOL_MODE", env)


class ProfilesContractTests(unittest.TestCase):
    """The shipped coverage_profiles.json must select both modes via labels
    and set the agreed MCP_SDK_PROTOCOL_MODE values."""

    @classmethod
    def setUpClass(cls):
        profile_path = SCRIPT_DIR / "coverage_profiles.json"
        cls.profiles = load_json(str(profile_path), "profiles file")

    def test_two_modes_with_expected_ids(self):
        self.assertEqual([m["id"] for m in self.profiles["modes"]], ["legacy", "stateless"])

    def test_label_selectors_per_mode(self):
        for mode in self.profiles["modes"]:
            self.assertEqual(mode["ctest_args"], ["-L", "mode_" + mode["id"]])

    def test_env_contract_per_mode(self):
        by_id = {m["id"]: m for m in self.profiles["modes"]}
        self.assertEqual(by_id["legacy"]["env"], {"MCP_SDK_PROTOCOL_MODE": "legacy"})
        self.assertEqual(by_id["stateless"]["env"], {"MCP_SDK_PROTOCOL_MODE": "2026-07-28"})


class LcovPipelineTests(unittest.TestCase):
    """The lcov backend driven through main(), with subprocess.run replaced by a
    recorder: assertions read the commands the driver issued, in order."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name).resolve()
        self.repo = root / "repo"
        self.build = root / "build"
        self.repo.mkdir()
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text("# empty\n", encoding="utf-8")
        self.profiles = root / "profiles.json"
        self.profiles.write_text(json.dumps({
            "schema_version": 1,
            "modes": [
                {"id": "legacy", "ctest_args": ["-L", "mode_legacy"],
                 "env": {"MCP_SDK_PROTOCOL_MODE": "legacy"}, "threshold_percent": 80},
                {"id": "stateless", "ctest_args": ["-L", "mode_stateless"],
                 "env": {"MCP_SDK_PROTOCOL_MODE": "2026-07-28"}, "threshold_percent": 84},
            ]}), encoding="utf-8")
        self.lcov_version_output = "lcov: LCOV version 2.0-1\n"
        self.commands = []
        self.stderr = io.StringIO()

    def tearDown(self):
        self.tmp.cleanup()

    def fake_run(self, argv, **kwargs):
        argv = [str(part) for part in argv]
        self.commands.append(argv)
        stdout = ""
        if argv[:2] == ["ctest", "--version"]:
            stdout = "ctest version 3.28.3\n"
        elif argv[0] == "ctest" and "--show-only=json-v1" in argv:
            stdout = json.dumps({"tests": [{"command": [str(self.build / "suite")]}]})
        elif argv[:2] == ["lcov", "--version"]:
            stdout = self.lcov_version_output
        elif argv[0] == "lcov" and "--add-tracefile" in argv:
            merged = Path(argv[argv.index("--output-file") + 1])
            merged.write_text("SF:%s\nDA:1,1\nDA:2,1\nend_of_record\n" % (self.repo / "src" / "a.cpp"),
                              encoding="utf-8")
        return subprocess.CompletedProcess(argv, 0, stdout, "")

    def run_driver(self, command, *extra):
        argv = [command, "--build-dir", str(self.build), "--repo-root", str(self.repo),
                "--profiles", str(self.profiles), "--exemptions", "", "--backend", "lcov",
                "--ctest", "ctest", "--lcov", "lcov", "--genhtml", "genhtml",
                "--llvm-profdata", "llvm-profdata", "--llvm-cov", "llvm-cov"] + list(extra)
        with mock.patch("mcp_coverage.subprocess.run", side_effect=self.fake_run), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(self.stderr):
            return main(argv)

    def summary(self):
        path = self.build / "coverage-report" / "coverage_summary.json"
        return json.loads(path.read_text(encoding="utf-8"))

    def ctest_runs(self):
        return [argv for argv in self.commands if argv[0] == "ctest" and "--output-on-failure" in argv]

    def captures(self):
        return [argv for argv in self.commands if argv[0] == "lcov" and "--capture" in argv]

    def test_mode_filter_keeps_only_selected_mode(self):
        self.assertEqual(self.run_driver("gate", "--mode", "stateless"), 0)
        test_runs = self.ctest_runs()
        self.assertEqual(len(test_runs), 1)
        self.assertEqual(test_runs[0][-2:], ["-L", "mode_stateless"])
        summary = self.summary()
        self.assertEqual(sorted(summary["modes"]), ["stateless"])
        self.assertEqual(sorted(summary["gate"]["modes"]), ["stateless"])
        self.assertEqual(summary["gate"]["modes"]["stateless"]["threshold"], 84)

    def test_unknown_mode_fails_before_running_anything(self):
        self.assertEqual(self.run_driver("gate", "--mode", "stateles"), 1)
        self.assertIn("unknown mode(s) stateles", self.stderr.getvalue())
        self.assertEqual(self.ctest_runs(), [])
        self.assertEqual(self.captures(), [])

    def test_initial_capture_runs_once_for_two_modes(self):
        self.assertEqual(self.run_driver("report"), 0)
        initial = [argv for argv in self.captures() if "--initial" in argv]
        self.assertEqual(len(initial), 1)
        first_test_run = self.commands.index(self.ctest_runs()[0])
        self.assertLess(self.commands.index(initial[0]), first_test_run)
        initial_file = initial[0][initial[0].index("--output-file") + 1]
        merges = [argv for argv in self.commands if argv[0] == "lcov" and "--add-tracefile" in argv]
        self.assertEqual(len(merges), 2)
        for merge in merges:
            self.assertEqual(merge[merge.index("--add-tracefile") + 1], initial_file)
        self.assertEqual(len(self.captures()), 3)
        self.assertEqual(sorted(self.summary()["modes"]), ["legacy", "stateless"])

    def test_captures_run_in_parallel_only_on_lcov_2(self):
        self.assertEqual(self.run_driver("report", "--mode", "legacy"), 0)
        self.assertEqual(len(self.captures()), 2)
        for capture in self.captures():
            self.assertIn("--parallel", capture)
            self.assertGreater(int(capture[capture.index("--parallel") + 1]), 0)

        self.commands = []
        self.lcov_version_output = "lcov: LCOV version 1.16\n"
        self.assertEqual(self.run_driver("report", "--mode", "legacy"), 0)
        self.assertEqual(len(self.captures()), 2)
        for capture in self.captures():
            self.assertNotIn("--parallel", capture)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""
Collect per-lane CI metadata and JUnit/conformance outputs into evidence records,
then verify that every required extension scenario passed.

Two subcommands:
  write-meta  Write one lane's metadata JSON right after its ctest run (or, for the
              lanes whose results are not test cases, after the run that produced
              their inputs: the policy record of L7, the soak of L8, the benchmark
              records of L9).
  collect     Run make_evidence for every lane metadata file in a directory,
              write <out-dir>/<lane>-<commit>.json, and enforce the scenario
              evidence gate (with optional explicit known-gap IDs for recorded
              upstream peer deviations). A lane that runs at milestone gates (L8,
              L9) is verified when its metadata is present and reported as a
              notice, not as a failure, when it is absent.
"""

import argparse
import glob
import json
import os
import platform
import re
import sys
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent.parent
sys.path.insert(0, str(SCRIPT_DIR))
sys.path.insert(0, str(ROOT / "tools" / "checks"))

from check_extension_scenarios import (  # noqa: E402
    COMMIT_RE,
    Scenario,
    check_registry,
    lane_matches,
    load_evidence,
    load_registry,
    load_rows,
    run as run_scenario_gate,
    scan_tests,
)
from make_evidence import (  # noqa: E402
    LANE_RECORD_RE,
    EvidenceError,
    Result,
    build_record,
    derive_results,
    detect_host,
    head_commit,
    known_titles,
    load_catch2_junit,
    load_conformance,
    load_ctest_junit,
    parse_peer_versions,
    resolve,
    write_once,
)

CMAKE_COMPILER_ID_RE = re.compile(r'set\(CMAKE_CXX_COMPILER_ID\s+"([^"]+)"\)')
CMAKE_COMPILER_VERSION_RE = re.compile(r'set\(CMAKE_CXX_COMPILER_VERSION\s+"([^"]+)"\)')
CMAKE_SANITIZER_RE = re.compile(r"^MCP_SDK_SANITIZER:[A-Z]+=(.*)$", re.M)
# Lane metadata fields that hold lists of repository-relative input paths.
META_PATH_LISTS = ("ctest_junit", "catch2_junit", "conformance", "policy", "bench")


# CTest entries whose runs never produce per-case Catch2 XML, so their case-bound
# scenarios resolve at the CTest entry level (see collect_and_verify): the teardown
# matrix binary strips the bazel report env at static initialization, and the stop
# table's split registrations in tests/concurrency/cm_tests.cmake are bare add_test
# entries - each runs one hidden case and carries no report env. The names are stable
# CTest identifiers; a rename turns the evidence gate red loudly, never silently.
CTEST_LEVEL_ENTRIES = frozenset(
    {
        "mcp_sdk_test_concurrency_teardown_matrix",
        "mcp_sdk_test_http_client_stop_table_builtin_stop",
        "mcp_sdk_test_http_client_stop_table_builtin_timeout",
        "mcp_sdk_test_http_client_stop_table_builtin_drop",
        "mcp_sdk_test_http_client_stop_table_builtin_two",
        "mcp_sdk_test_http_client_stop_table_executor_stop",
        "mcp_sdk_test_http_client_stop_table_executor_timeout",
        "mcp_sdk_test_http_client_stop_table_executor_drop",
        "mcp_sdk_test_http_client_stop_table_executor_two",
        "mcp_sdk_test_http_client_stop_table_turns_stop",
        "mcp_sdk_test_http_client_stop_table_turns_timeout",
        "mcp_sdk_test_http_client_stop_table_turns_drop",
        "mcp_sdk_test_http_client_stop_table_turns_two",
    }
)


def detect_compiler(build_dir: Path) -> str:
    """Read compiler id and version from CMake's generated CMakeCXXCompiler.cmake."""
    pattern = str(build_dir / "CMakeFiles" / "*" / "CMakeCXXCompiler.cmake")
    for match in sorted(glob.glob(pattern)):
        text = Path(match).read_text(encoding="utf-8", errors="replace")
        comp_id = CMAKE_COMPILER_ID_RE.search(text)
        comp_ver = CMAKE_COMPILER_VERSION_RE.search(text)
        if comp_id and comp_ver:
            return f"{comp_id.group(1)} {comp_ver.group(1)}"
    raise EvidenceError(f"{build_dir}: cannot detect compiler from CMakeCXXCompiler.cmake (pass --compiler)")


def detect_sanitizer(build_dir: Path) -> Optional[str]:
    """MCP_SDK_SANITIZER of a configured build directory, or None when it has none."""
    try:
        text = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    found = CMAKE_SANITIZER_RE.search(text)
    return (found.group(1).strip() or None) if found else None


def detect_os() -> str:
    """Return a concise OS label (PRETTY_NAME on Linux, platform.platform() elsewhere)."""
    os_release = Path("/etc/os-release")
    if os_release.is_file():
        for line in os_release.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("PRETTY_NAME="):
                return line.split("=", 1)[1].strip().strip('"')
    return platform.platform()


def _to_posix_path(raw: str) -> str:
    return raw.replace("\\", "/")


def _resolve_input_path(root: Path, raw: str) -> Path:
    path = Path(_to_posix_path(raw))
    return path if path.is_absolute() else (root / path)


def write_meta_file(
    *,
    out: Path,
    lane: str,
    compiler: str,
    os_name: str,
    started_at: str,
    finished_at: str,
    exit_code: int,
    peer_versions: Dict[str, str],
    ctest_junit: Sequence[str],
    catch2_junit: Sequence[str],
    conformance: Sequence[str],
    policy: Sequence[str] = (),
    bench: Sequence[str] = (),
    bench_baseline: Optional[str] = None,
    repeat: Optional[int] = None,
    sanitizer: Optional[str] = None,
) -> dict:
    if LANE_RECORD_RE.match(lane) is None:
        raise EvidenceError(f"lane must look like L1 or L1-unit-linux, got {lane!r}")
    if repeat is not None and repeat < 1:
        raise EvidenceError(f"repeat must be a positive count, got {repeat}")
    payload = {
        "lane": lane,
        "compiler": compiler,
        "os": os_name,
        "started_at": started_at,
        "finished_at": finished_at,
        "exit_code": exit_code,
        "peer_versions": peer_versions,
        "ctest_junit": [_to_posix_path(p) for p in ctest_junit],
        "catch2_junit": [_to_posix_path(p) for p in catch2_junit],
        "conformance": [_to_posix_path(p) for p in conformance],
        "policy": [_to_posix_path(p) for p in policy],
        "bench": [_to_posix_path(p) for p in bench],
    }
    if bench_baseline is not None:
        payload["bench_baseline"] = _to_posix_path(bench_baseline)
    if repeat is not None:
        payload["repeat"] = repeat
    if sanitizer:
        payload["sanitizer"] = sanitizer
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return payload


def load_meta_files(meta_dir: Path) -> Dict[str, dict]:
    if not meta_dir.is_dir():
        raise EvidenceError(f"{meta_dir}: metadata directory does not exist")
    metas: Dict[str, dict] = {}
    for path in sorted(meta_dir.glob("*.json")):
        try:
            data = json.loads(path.read_text(encoding="utf-8-sig"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise EvidenceError(f"{path}: cannot read lane metadata: {exc}") from exc
        if not isinstance(data, dict):
            raise EvidenceError(f"{path}: metadata must be a JSON object")
        lane = data.get("lane")
        if not isinstance(lane, str) or LANE_RECORD_RE.match(lane) is None:
            raise EvidenceError(f"{path}: malformed lane {lane!r}")
        if lane in metas:
            raise EvidenceError(f"{path}: duplicate metadata for lane {lane!r}")
        for required in ("compiler", "os", "started_at", "finished_at"):
            if not isinstance(data.get(required), str) or not data[required]:
                raise EvidenceError(f"{path}: missing string field {required!r}")
        if not isinstance(data.get("exit_code"), int) or isinstance(data.get("exit_code"), bool):
            raise EvidenceError(f"{path}: exit_code must be an integer")
        peers = data.get("peer_versions", {})
        if not isinstance(peers, dict) or not all(isinstance(k, str) and isinstance(v, str) for k, v in peers.items()):
            raise EvidenceError(f"{path}: peer_versions must be an object of strings")
        for list_field in META_PATH_LISTS:
            entries = data.get(list_field, [])
            if not isinstance(entries, list) or not all(isinstance(item, str) for item in entries):
                raise EvidenceError(f"{path}: {list_field} must be an array of path strings")
        for text_field in ("bench_baseline", "sanitizer"):
            if text_field in data and (not isinstance(data[text_field], str) or not data[text_field]):
                raise EvidenceError(f"{path}: {text_field} must be a non-empty string")
        repeat = data.get("repeat")
        if repeat is not None and (not isinstance(repeat, int) or isinstance(repeat, bool) or repeat < 1):
            raise EvidenceError(f"{path}: repeat must be a positive integer")
        metas[lane] = data
    if not metas:
        raise EvidenceError(f"{meta_dir}: no lane metadata JSON files found")
    return metas


def _problem_is_allowed_gap(problem: str, gap_ids: Set[str], commit: str) -> bool:
    for gap_id in gap_ids:
        if problem == f"{gap_id}: no pass result in the evidence for commit {commit}":
            return True
        if f": {gap_id} result is 'fail' for commit {commit}" in problem:
            return True
    return False


def collect_and_verify(
    *,
    root: Path,
    meta_dir: Path,
    out_dir: Path,
    commit: str,
    host: str,
    expected_lanes: Sequence[str],
    known_gaps: Sequence[str],
    verify_l1_catch2_lanes: Sequence[str],
    require_catch2_lanes: Sequence[str],
    require_ctest_passes: Sequence[str],
) -> Tuple[List[str], List[str], List[Path]]:
    """Build evidence records for every lane metadata file and verify them.

    Returns (problems, notices, written_paths). Records are written before
    verification errors are returned so CI can still archive them on failure.
    """
    if COMMIT_RE.match(commit) is None:
        raise EvidenceError(f"commit must be a full 40-character lowercase SHA, got {commit!r}")

    registry_problems: List[str] = []
    rows = load_rows(root / "tests" / "extensions" / "rows.json", registry_problems, root)
    scenarios = load_registry(root / "tests" / "extensions" / "registry", registry_problems, root)
    registry_problems.extend(check_registry(scenarios, rows, scan_tests(root)))
    if registry_problems:
        raise EvidenceError("registry is invalid:\n" + "\n".join(registry_problems))

    registry_by_id = {scenario.id: scenario for scenario in scenarios}
    gap_set = set(known_gaps)
    unknown_gaps = sorted(gap_id for gap_id in gap_set if gap_id not in registry_by_id)
    if unknown_gaps:
        raise EvidenceError(f"unknown --known-gap scenario id(s): {', '.join(unknown_gaps)}")
    stateful_gaps = sorted(gap_id for gap_id in gap_set if registry_by_id[gap_id].state is not None)
    if stateful_gaps:
        raise EvidenceError(f"--known-gap must name active scenarios; prefix or planned: {', '.join(stateful_gaps)}")

    metas = load_meta_files(meta_dir)
    titles = known_titles(root, scenarios)

    loaded_ctest: Dict[str, Dict[str, Result]] = {}
    loaded_catch2: Dict[str, Dict[str, List[Tuple[str, Result]]]] = {}
    written: List[Path] = []
    problems: List[str] = []
    notices: List[str] = []

    for lane in sorted(metas):
        meta = metas[lane]
        ctest_paths = [_resolve_input_path(root, p) for p in meta.get("ctest_junit", [])]
        catch2_paths = [_resolve_input_path(root, p) for p in meta.get("catch2_junit", [])]
        conformance_paths = [_resolve_input_path(root, p) for p in meta.get("conformance", [])]

        ctest = load_ctest_junit(ctest_paths)
        catch2 = load_catch2_junit(catch2_paths)
        conformance = load_conformance(conformance_paths)
        # Case-bound scenarios on CTest entries that never produce per-case Catch2 XML
        # (CTEST_LEVEL_ENTRIES) resolve at the entry level: the entry's exact CTest
        # result covers every case it ran. Each scenario appends its own entry, so the
        # two matrix cases sharing one entry both resolve; the old lane-wide fallback
        # missed mixed lanes entirely, and its assignment kept only one of the two. A
        # missing entry stays not-run (resolve() records the absent case itself); a
        # failed or skipped entry stays non-passing. Every other binding - and any
        # CTest-level entry that did produce XML in this lane - keeps strict
        # case-level Catch2 resolution.
        real_catch2 = set(catch2)
        for scenario in scenarios:
            if scenario.case is None or scenario.test not in CTEST_LEVEL_ENTRIES:
                continue
            entry = ctest.get(scenario.test)
            if entry is None or scenario.test in real_catch2:
                continue
            catch2.setdefault(scenario.test, []).append((scenario.case, entry))
        loaded_ctest[lane] = ctest
        loaded_catch2[lane] = catch2
        bench_baseline = meta.get("bench_baseline")
        derived, reasons = derive_results(
            scenarios,
            policy=[_resolve_input_path(root, p) for p in meta.get("policy", [])],
            bench=[_resolve_input_path(root, p) for p in meta.get("bench", [])],
            bench_baseline=_resolve_input_path(root, bench_baseline) if bench_baseline is not None else None,
            repeat=meta.get("repeat"),
            sanitizer=meta.get("sanitizer"),
            ctest_paths=ctest_paths,
        )
        problems.extend(f"lane {lane}: {reason}" for reason in reasons)

        record = build_record(
            scenarios=scenarios,
            lane=lane,
            commit=commit,
            host=host,
            compiler=meta["compiler"],
            os_name=meta["os"],
            peer_versions=meta.get("peer_versions", {}),
            started_at=meta["started_at"],
            finished_at=meta["finished_at"],
            exit_code=meta["exit_code"],
            ctest=ctest,
            catch2=catch2,
            conformance=conformance,
            titles=titles,
            derived=derived,
        )
        out_path = out_dir / f"{lane}-{commit}.json"
        write_once(out_path, record)
        written.append(out_path)

    for lane in expected_lanes:
        if lane not in metas:
            problems.append(f"missing expected lane metadata: {lane}")

    for lane in sorted(metas):
        if metas[lane]["exit_code"] != 0:
            problems.append(f"lane {lane}: exit_code is {metas[lane]['exit_code']} (expected 0)")

    # Delegate full registry + record checking to check_extension_scenarios; a milestone lane
    # without a record comes back as a notice.
    gate_problems = run_scenario_gate(root, out_dir, commit, notices=notices)
    for problem in gate_problems:
        if not _problem_is_allowed_gap(problem, gap_set, commit):
            problems.append(problem)

    # Verify known-gap scenarios were actually executed (never not-run or skipped).
    if gap_set:
        ev_problems: List[str] = []
        records = load_evidence(out_dir, commit, ev_problems, root)
        problems.extend(ev_problems)
        gap_results: Dict[str, List[Tuple[str, str]]] = {gap_id: [] for gap_id in gap_set}
        for label, record in records:
            for entry in record["scenarios"]:
                sid = entry.get("id")
                if sid in gap_results:
                    gap_results[sid].append((label, str(entry.get("result"))))
        for gap_id in sorted(gap_set):
            observed = gap_results[gap_id]
            if not observed:
                problems.append(f"known gap {gap_id}: no lane record covered its lane {registry_by_id[gap_id].lane}")
                continue
            for label, result in observed:
                if result not in ("fail", "pass"):
                    problems.append(f"{label}: known gap {gap_id} has result {result!r} (must be executed: 'fail' or 'pass')")
            if all(result == "pass" for _, result in observed):
                notices.append(f"known gap {gap_id} passed in every covering lane; remove it from --known-gap")

    # Verify sanitizer/extra Catch2 lanes resolved all active L1 scenarios to pass
    # (prefix cases are left out of every lane; planned scenarios have no test).
    l1_scenarios = [s for s in sorted(scenarios, key=lambda item: item.id) if s.lane == "L1" and s.state is None]
    for lane in verify_l1_catch2_lanes:
        if lane not in metas:
            problems.append(f"verify-l1-catch2-lane {lane}: lane metadata missing")
            continue
        if not loaded_catch2[lane]:
            problems.append(f"verify-l1-catch2-lane {lane}: no Catch2 JUnit XML files loaded")
            continue
        for scenario in l1_scenarios:
            res = resolve(scenario, loaded_ctest[lane], loaded_catch2[lane], {}, titles)
            if res.result != "pass":
                problems.append(f"lane {lane}: L1 scenario {scenario.id} ({scenario.test} / {scenario.case}) resolved to {res.result!r}")

    # Verify Catch2-only lanes (such as L2 auth-off) produced non-empty passing Catch2 XMLs.
    for lane in require_catch2_lanes:
        if lane not in metas:
            problems.append(f"require-catch2-lane {lane}: lane metadata missing")
            continue
        suites = loaded_catch2[lane]
        total_cases = sum(len(entries) for entries in suites.values())
        if total_cases == 0:
            problems.append(f"require-catch2-lane {lane}: no Catch2 test cases found in JUnit XMLs")
            continue
        for test_name, entries in sorted(suites.items()):
            for case_name, res in entries:
                if res.result == "fail":
                    problems.append(f"require-catch2-lane {lane}: Catch2 case {test_name} / {case_name} failed")

    # Verify required specific CTest test passes (e.g. disabled auth test in L2).
    for spec in require_ctest_passes:
        lane, sep, test_name = spec.partition(":")
        if not sep or not lane or not test_name:
            raise EvidenceError(f"--require-ctest-pass expects LANE:TEST_NAME, got {spec!r}")
        if lane not in metas:
            problems.append(f"require-ctest-pass {spec}: lane metadata missing")
            continue
        res = loaded_ctest[lane].get(test_name)
        if res is None:
            problems.append(f"require-ctest-pass {spec}: test not found in CTest JUnit")
        elif res.result != "pass":
            problems.append(f"require-ctest-pass {spec}: result is {res.result!r}")

    return problems, notices, written


def _cmd_write_meta(args: argparse.Namespace) -> int:
    compiler = args.compiler
    if not compiler:
        if not args.build_dir:
            raise EvidenceError("pass either --compiler or --build-dir")
        compiler = detect_compiler(args.build_dir)
    os_name = args.os_name or detect_os()
    sanitizer = args.sanitizer or (detect_sanitizer(args.build_dir) if args.build_dir else None)
    write_meta_file(
        out=args.out,
        lane=args.lane,
        compiler=compiler,
        os_name=os_name,
        started_at=args.started_at,
        finished_at=args.finished_at,
        exit_code=args.exit_code,
        peer_versions=parse_peer_versions(args.peer_version),
        ctest_junit=args.ctest_junit,
        catch2_junit=args.catch2_junit,
        conformance=args.conformance,
        policy=args.policy,
        bench=args.bench,
        bench_baseline=args.bench_baseline,
        repeat=args.repeat,
        sanitizer=sanitizer,
    )
    print(f"wrote lane metadata {args.out} ({args.lane}, exit_code={args.exit_code}, compiler={compiler})")
    return 0


def _cmd_collect(args: argparse.Namespace) -> int:
    root = args.root.resolve()
    commit = args.commit or os.environ.get("CI_COMMIT_SHA") or head_commit(root)
    problems, notices, written = collect_and_verify(
        root=root,
        meta_dir=args.meta_dir,
        out_dir=args.out_dir,
        commit=commit,
        host=args.host,
        expected_lanes=args.expected_lane,
        known_gaps=args.known_gap,
        verify_l1_catch2_lanes=args.verify_l1_catch2_lane,
        require_catch2_lanes=args.require_catch2_lane,
        require_ctest_passes=args.require_ctest_pass,
    )
    for path in written:
        print(f"wrote {path}")
    for notice in notices:
        print(f"NOTICE: {notice}")
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        print(f"Evidence verification failed with {len(problems)} problem(s).", file=sys.stderr)
        return 1
    print(f"OK: {len(written)} evidence record(s) written and verified for commit {commit}")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Write lane metadata and collect/verify CI evidence records.")
    subparsers = parser.add_subparsers(dest="command", required=True)

    wm = subparsers.add_parser("write-meta", help="Write one lane's metadata JSON for later evidence collection.")
    wm.add_argument("--lane", required=True, help="lane id, e.g. L1-unit-linux")
    wm.add_argument("--out", required=True, type=Path, help="output metadata JSON path")
    wm.add_argument("--exit-code", required=True, type=int, help="exit code of the lane's gating test command")
    wm.add_argument("--started-at", required=True, help="lane start timestamp (ISO 8601 UTC)")
    wm.add_argument("--finished-at", required=True, help="lane end timestamp (ISO 8601 UTC)")
    wm.add_argument("--build-dir", type=Path, help="CMake build directory for compiler detection")
    wm.add_argument("--compiler", help="compiler string override")
    wm.add_argument("--os", dest="os_name", help="OS string override")
    wm.add_argument("--peer-version", action="append", default=[], metavar="NAME=VERSION")
    wm.add_argument("--ctest-junit", action="append", default=[], help="repo-relative path to ctest JUnit XML")
    wm.add_argument("--catch2-junit", action="append", default=[], help="repo-relative path to Catch2 JUnit dir/file")
    wm.add_argument("--conformance", action="append", default=[], help="repo-relative path to conformance results")
    wm.add_argument("--policy", action="append", default=[], help="repo-relative path to a check_concurrency_policy.py --record record (L7)")
    wm.add_argument("--bench", action="append", default=[], help="repo-relative path to a mcp_sdk_bench_roundtrip --out record (L9)")
    wm.add_argument("--bench-baseline", help="path to the baseline record the --bench records are compared with (L9)")
    wm.add_argument("--repeat", type=int, help="N of the lane's ctest --repeat until-fail:N (L8)")
    wm.add_argument("--sanitizer", help="MCP_SDK_SANITIZER of the build (default: read from --build-dir)")

    col = subparsers.add_parser("collect", help="Generate and verify evidence records from lane metadata.")
    col.add_argument("--meta-dir", required=True, type=Path, help="directory containing lane metadata JSON files")
    col.add_argument("--out-dir", required=True, type=Path, help="output directory for evidence JSON records")
    col.add_argument("--commit", help="40-hex commit SHA (default: $CI_COMMIT_SHA or git rev-parse HEAD)")
    col.add_argument("--host", default=detect_host(), help="gitlab, github, or local")
    col.add_argument("--root", type=Path, default=ROOT, help="repository root")
    col.add_argument("--expected-lane", action="append", default=[], help="lane name that must be present")
    col.add_argument("--known-gap", action="append", default=[], help="scenario ID allowed to report 'fail' (must still run)")
    col.add_argument(
        "--verify-l1-catch2-lane",
        action="append",
        default=[],
        help="Catch2 lane (e.g. L6-sanitize-address) whose JUnit XMLs must resolve every L1 scenario to 'pass'",
    )
    col.add_argument(
        "--require-catch2-lane",
        action="append",
        default=[],
        help="Catch2 lane (e.g. L2-auth-off) that must contain non-empty passing Catch2 JUnit XMLs",
    )
    col.add_argument(
        "--require-ctest-pass",
        action="append",
        default=[],
        metavar="LANE:TEST",
        help="require a specific CTest test to pass in a specific lane",
    )

    args = parser.parse_args(argv)
    try:
        if args.command == "write-meta":
            return _cmd_write_meta(args)
        return _cmd_collect(args)
    except EvidenceError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())

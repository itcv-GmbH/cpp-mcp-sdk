#!/usr/bin/env python3
"""
Write one evidence record (plan section 4) for one lane run.

Inputs:
- the scenario registry (tests/extensions/registry/*.json), which maps every scenario
  id to a CTest name ("test") and, for Catch2 lanes, a test case title ("case");
- `ctest --output-junit` files: one <testcase> per CTest test (executable granularity);
- Catch2 JUnit files written by the test executables themselves (one <testcase> per
  test case or leaf section, named "<case>" or "<case>/<section>/...");
- conformance runner output (`-o <dir>`): one `checks.json` per scenario run.

A scenario that names a "case" is resolved only from Catch2 per-case results; a passing
case whose executable failed under CTest is recorded as "fail". A scenario without a
"case" is resolved from CTest, or from conformance output when its test is
"conformance:<leg>:<scenario>". Anything not found is recorded as "not-run", except
for scenarios whose registry state is "planned" (no test exists) or "prefix" (lanes
leave [cm-prefix] cases out): planned scenarios are never recorded, and a prefix
scenario is recorded only when the inputs hold a result for it.

The record is written once: an existing output file is never overwritten.
Nothing from test output is copied into the record.
"""

import argparse
import json
import os
import platform
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Dict, Iterable, List, NamedTuple, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "tools" / "checks"))

from check_extension_scenarios import COMMIT_RE, Scenario, lane_matches, load_registry, scan_tests  # noqa: E402

LANE_RECORD_RE = re.compile(r"^L[1-9](?:-[a-z0-9][a-z0-9-]*)?$")
CONFORMANCE_PREFIX = "conformance:"
CONFORMANCE_DIR_RE = re.compile(r"^(?P<name>.+)-\d{4}-\d{2}-\d{2}T\d{2}-\d{2}-\d{2}-\d{3}Z$")
CONFORMANCE_LEGS = (("authorization-server-", "authorization-server"), ("server-", "server"))
RESULT_ORDER = {"pass": 0, "skipped": 1, "fail": 2}


class EvidenceError(Exception):
    pass


class Result(NamedTuple):
    result: str
    duration_ms: int


# --------------------------------------------------------------------------- inputs


def _duration_ms(element: ET.Element) -> int:
    try:
        return int(round(float(element.get("time", "0")) * 1000))
    except ValueError:
        return 0


def _junit_result(testcase: ET.Element) -> str:
    if testcase.find("failure") is not None or testcase.find("error") is not None:
        return "fail"
    status = testcase.get("status", "run")
    if status == "fail":
        return "fail"
    if testcase.find("skipped") is not None or status in ("notrun", "disabled"):
        return "skipped"
    return "pass"


def _parse_xml(path: Path) -> ET.Element:
    try:
        return ET.parse(str(path)).getroot()
    except (OSError, ET.ParseError) as exc:
        raise EvidenceError(f"{path}: cannot parse JUnit XML: {exc}") from exc


def _parse_catch2_documents(path: Path) -> ET.Element:
    """The root of one Catch2 JUnit file for a lane.

    Catch2's bazel writer appends one document per session that ends in the process; a
    test that forks inside its session (an abort probe) leaves the child's partial
    aborted-session document ahead of the parent's complete one, and the concatenation is
    not a single XML document. The last document is the complete session and the earlier
    ones are ignored; a file that cannot be parsed into any document still raises."""
    try:
        return ET.parse(str(path)).getroot()
    except OSError as exc:
        raise EvidenceError(f"{path}: cannot read JUnit XML: {exc}") from exc
    except ET.ParseError as exc:
        # The writer's documents need not carry their <testsuites> wrapper when a forked
        # session interleaves them: split on the close tag, drop junk around each segment,
        # and keep the last document - the parent's complete session.
        text = path.read_text(encoding="utf-8", errors="replace")
        roots = []
        for segment in text.split("</testsuites>"):
            cleaned = segment[segment.find("<"):]
            if not cleaned:
                continue
            if cleaned.startswith("<testsuites") and "</testsuites>" not in cleaned:
                cleaned += "</testsuites>"
            try:
                roots.append(ET.fromstring(cleaned))
            except ET.ParseError:
                continue
        if not roots:
            raise EvidenceError(f"{path}: cannot parse JUnit XML: {exc}") from exc
        return roots[-1]


def _suites(root: ET.Element) -> Iterable[ET.Element]:
    return [root] if root.tag == "testsuite" else root.iter("testsuite")


def combine(results: Sequence[Result]) -> Result:
    worst = max(results, key=lambda item: RESULT_ORDER[item.result]).result
    return Result(worst, sum(item.duration_ms for item in results))


def load_ctest_junit(paths: Sequence[Path]) -> Dict[str, Result]:
    """CTest test name -> result. Repeated runs of one test combine to the worst result."""
    collected: Dict[str, List[Result]] = {}
    for path in paths:
        for suite in _suites(_parse_xml(path)):
            for testcase in suite.findall("testcase"):
                name = testcase.get("name")
                if name:
                    collected.setdefault(name, []).append(Result(_junit_result(testcase), _duration_ms(testcase)))
    return {name: combine(results) for name, results in collected.items()}


def _xml_files(paths: Sequence[Path]) -> List[Path]:
    files: List[Path] = []
    for path in paths:
        if path.is_dir():
            files.extend(sorted(path.rglob("*.xml")))
        elif path.is_file():
            files.append(path)
        else:
            raise EvidenceError(f"{path}: no such file or directory")
    return files


def load_catch2_junit(paths: Sequence[Path]) -> Dict[str, List[Tuple[str, Result]]]:
    """CTest test name (the executable name) -> [(Catch2 testcase name, result)]."""
    collected: Dict[str, List[Tuple[str, Result]]] = {}
    for path in _xml_files(paths):
        # A fork-in-session file holds the complete session last (see the helper).
        for suite in _suites(_parse_catch2_documents(path)):
            test = suite.get("name", "")
            if test.lower().endswith(".exe"):
                test = test[:-4]
            if not test:
                raise EvidenceError(f"{path}: Catch2 <testsuite> without a name")
            for testcase in suite.findall("testcase"):
                name = testcase.get("name")
                if name is not None:
                    collected.setdefault(test, []).append((name, Result(_junit_result(testcase), _duration_ms(testcase))))
    return collected


def _conformance_id(relative_dir: str) -> Optional[str]:
    match = CONFORMANCE_DIR_RE.match(relative_dir)
    if match is None:
        return None
    name = match.group("name")
    for prefix, leg in CONFORMANCE_LEGS:
        if name.startswith(prefix):
            return f"{CONFORMANCE_PREFIX}{leg}:{name[len(prefix):]}"
    return f"{CONFORMANCE_PREFIX}client:{name}"


def _checks_result(path: Path) -> str:
    try:
        checks = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise EvidenceError(f"{path}: cannot read conformance checks: {exc}") from exc
    if not isinstance(checks, list) or not all(isinstance(check, dict) for check in checks):
        raise EvidenceError(f"{path}: expected a JSON array of checks")
    statuses = [check.get("status") for check in checks]
    if "FAILURE" in statuses:
        return "fail"
    if "SUCCESS" in statuses:
        return "pass"
    return "skipped"


def load_conformance(paths: Sequence[Path]) -> Dict[str, Result]:
    """"conformance:<leg>:<scenario>" -> result, from `checks.json` files or the runner's -o directory."""
    collected: Dict[str, List[Result]] = {}
    for path in paths:
        if path.is_dir():
            files = [(found, found.parent.relative_to(path).as_posix()) for found in sorted(path.rglob("checks.json"))]
        elif path.is_file():
            files = [(path, path.parent.name)]
        else:
            raise EvidenceError(f"{path}: no such file or directory")
        for checks_file, relative_dir in files:
            scenario = _conformance_id(relative_dir)
            if scenario is None:
                raise EvidenceError(f"{checks_file}: directory {relative_dir!r} is not a conformance result directory")
            collected.setdefault(scenario, []).append(Result(_checks_result(checks_file), 0))
    return {name: combine(results) for name, results in collected.items()}


# --------------------------------------------------------------------------- mapping


def case_result(case: str, entries: Sequence[Tuple[str, Result]], other_titles: Iterable[str]) -> Optional[Result]:
    """Combine the Catch2 entries of one test case: "<case>" and "<case>/<section>...".

    An entry that belongs to a longer known title (a different case named "<case>/x")
    is not attributed to <case>."""
    longer = [title for title in other_titles if title != case and title.startswith(case + "/")]
    matched = [
        result
        for name, result in entries
        if (name == case or name.startswith(case + "/"))
        and not any(name == title or name.startswith(title + "/") for title in longer)
    ]
    return combine(matched) if matched else None


def resolve(
    scenario: Scenario,
    ctest: Dict[str, Result],
    catch2: Dict[str, List[Tuple[str, Result]]],
    conformance: Dict[str, Result],
    titles: Sequence[str],
) -> Result:
    if scenario.case is not None:
        found = case_result(scenario.case, catch2.get(scenario.test, []), titles)
        if found is None:
            return Result("not-run", 0)
        executable = ctest.get(scenario.test)
        if found.result == "pass" and executable is not None and executable.result != "pass":
            return Result("fail", found.duration_ms)
        return found
    if scenario.test.startswith(CONFORMANCE_PREFIX):
        return conformance.get(scenario.test, Result("not-run", 0))
    return ctest.get(scenario.test, Result("not-run", 0))


def build_record(
    *,
    scenarios: Sequence[Scenario],
    lane: str,
    commit: str,
    host: str,
    compiler: str,
    os_name: str,
    peer_versions: Dict[str, str],
    started_at: str,
    finished_at: str,
    exit_code: int,
    ctest: Dict[str, Result],
    catch2: Dict[str, List[Tuple[str, Result]]],
    conformance: Dict[str, Result],
    titles: Sequence[str],
) -> dict:
    if COMMIT_RE.match(commit) is None:
        raise EvidenceError(f"commit must be a full 40-character lowercase SHA, got {commit!r}")
    if LANE_RECORD_RE.match(lane) is None:
        raise EvidenceError(f"lane must look like L1 or L1-unit-stateless, got {lane!r}")
    entries = []
    for scenario in sorted(scenarios, key=lambda item: item.id):
        if scenario.state == "planned" or not lane_matches(lane, scenario.lane):
            continue
        found = resolve(scenario, ctest, catch2, conformance, titles)
        if scenario.state == "prefix" and found.result == "not-run":
            continue
        entry = {"id": scenario.id, "result": found.result, "test": scenario.test, "duration_ms": found.duration_ms}
        if scenario.case is not None:
            entry["case"] = scenario.case
        entries.append(entry)
    return {
        "commit": commit,
        "lane": lane,
        "host": host,
        "toolchain": {"compiler": compiler, "os": os_name, "peer_versions": peer_versions},
        "started_at": started_at,
        "finished_at": finished_at,
        "exit_code": exit_code,
        "scenarios": entries,
    }


def write_once(path: Path, record: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    try:
        with path.open("x", encoding="utf-8") as handle:
            json.dump(record, handle, indent=2)
            handle.write("\n")
    except FileExistsError as exc:
        raise EvidenceError(f"{path}: evidence records are written once; the file already exists") from exc


# --------------------------------------------------------------------------- CLI


def detect_host() -> str:
    if os.environ.get("GITLAB_CI") == "true":
        return "gitlab"
    if os.environ.get("GITHUB_ACTIONS") == "true":
        return "github"
    return "local"


def head_commit(root: Path) -> str:
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=root, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError) as exc:
        raise EvidenceError(f"cannot determine the commit (pass --commit): {exc}") from exc


def parse_peer_versions(values: Sequence[str]) -> Dict[str, str]:
    peers: Dict[str, str] = {}
    for value in values:
        name, sep, version = value.partition("=")
        if not sep or not name or not version:
            raise EvidenceError(f"--peer-version expects NAME=VERSION, got {value!r}")
        peers[name] = version
    return peers


def known_titles(root: Path, scenarios: Sequence[Scenario]) -> List[str]:
    """Every Catch2 case title under tests/ plus the registry's titles.

    Used only to keep the sections of a case "a/b" out of a case "a"."""
    titles = {case.title for case in scan_tests(root).cases}
    titles.update(scenario.case for scenario in scenarios if scenario.case is not None)
    return sorted(titles)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Write one evidence record for one lane run.")
    parser.add_argument("--lane", required=True, help="lane id, e.g. L1-unit-stateless")
    parser.add_argument("--out", required=True, type=Path, help="output file; must not exist")
    parser.add_argument("--exit-code", required=True, type=int, help="exit code of the lane's test command")
    parser.add_argument("--started-at", required=True, help="lane start, ISO 8601 UTC")
    parser.add_argument("--finished-at", required=True, help="lane end, ISO 8601 UTC")
    parser.add_argument("--compiler", required=True, help='compiler and version, e.g. "gcc 14.2"')
    parser.add_argument("--os", dest="os_name", default=platform.platform(), help="operating system")
    parser.add_argument("--peer-version", action="append", default=[], metavar="NAME=VERSION")
    parser.add_argument("--commit", help="commit under test (default: git rev-parse HEAD)")
    parser.add_argument("--host", default=detect_host(), help="gitlab, github or local (default: detected)")
    parser.add_argument("--ctest-junit", action="append", default=[], type=Path, help="ctest --output-junit file")
    parser.add_argument("--catch2-junit", action="append", default=[], type=Path, help="Catch2 JUnit file or directory")
    parser.add_argument("--conformance", action="append", default=[], type=Path, help="conformance -o directory or checks.json")
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root (registry and tests)")
    args = parser.parse_args(argv)

    try:
        root = args.root.resolve()
        problems: List[str] = []
        scenarios = load_registry(root / "tests" / "extensions" / "registry", problems, root)
        if problems:
            raise EvidenceError("registry is invalid; run tools/checks/check_extension_scenarios.py:\n" + "\n".join(problems))
        record = build_record(
            scenarios=scenarios,
            lane=args.lane,
            commit=args.commit or head_commit(root),
            host=args.host,
            compiler=args.compiler,
            os_name=args.os_name,
            peer_versions=parse_peer_versions(args.peer_version),
            started_at=args.started_at,
            finished_at=args.finished_at,
            exit_code=args.exit_code,
            ctest=load_ctest_junit(args.ctest_junit),
            catch2=load_catch2_junit(args.catch2_junit),
            conformance=load_conformance(args.conformance),
            titles=known_titles(root, scenarios),
        )
        write_once(args.out, record)
    except EvidenceError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2
    counts: Dict[str, int] = {}
    for entry in record["scenarios"]:
        counts[entry["result"]] = counts.get(entry["result"], 0) + 1
    summary = ", ".join(f"{count} {result}" for result, count in sorted(counts.items())) or "no scenarios"
    print(f"wrote {args.out} for {record['lane']} at {record['commit']}: {summary}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

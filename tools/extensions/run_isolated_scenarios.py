#!/usr/bin/env python3
"""
Run registry scenarios one Catch2 test case per process and write one evidence record.

Each selected scenario runs as `<executable> "[<scenario id>]"` in its own process group
with a timeout, so a hang or a crash in one case cannot hide the others. This is how the
results of prefix scenarios are recorded: their cases carry [cm-prefix], which every
CTest lane leaves out.

Selection: the scenarios of the given packages on one registry lane (default L1) whose
state is active or prefix (--state). Planned scenarios have no test and are never run.

Executables come from `ctest --test-dir BUILD --show-only=json-v1` (the command element
named after the test, else the first one), else BUILD/tests/<test>[.exe]. A case runs in
the working directory CTest gives the test (the build directory when it gives none),
without BAZEL_TEST and XML_OUTPUT_FILE in its environment.

Results:
- "pass": exit 0 and at least one test case ran;
- "not-run": no executable, or no test case carries the tag ("No tests ran");
- "skipped": every test case that ran was skipped (Catch2 exit 4);
- "timeout": still running after --timeout seconds; the process group is killed. An active
  scenario of a test whose CTest entry sets a longer TIMEOUT runs with that one: the gating
  entry runs the same case under it. Its entry then records "timeout_s";
- "crash": ended by a signal (POSIX) or an exception status (Windows);
- "fail": any other exit.

The record has the make_evidence.py shape plus "runner": "isolated", "timeout_s" and
"dirty"; every scenario entry adds "exit_code" or "signal" (when a process ran) and
"detail": at most the last 20 lines of the case's output, with bearer tokens, JWTs,
Authorization and cookie header values and credential parameters replaced by <redacted>.
The record is written once, as <out>/<lane>-<commit>-<UTC timestamp>.json.

The run refuses to start when files under src/, include/ or tests/ differ from HEAD,
untracked ones included, because the record names HEAD as the commit; --allow-dirty runs
anyway and records "dirty": true.

Exit status: 0 when the run completed, whatever the results; 2 on a usage or setup
error. With --verify: 1 when an active scenario did not pass or a prefix scenario did
not fail, crash or time out, with one line per mismatch.

Only the standard library is used.
"""

import argparse
import collections
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, NamedTuple, Optional, Sequence, Set

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent.parent
sys.path.insert(0, str(SCRIPT_DIR))
sys.path.insert(0, str(ROOT / "tools" / "checks"))

from check_extension_scenarios import (  # noqa: E402
    LANE_RE,
    PACKAGE_RE,
    PREFIX_FAILURE_RESULTS,
    PREFIX_TAG,
    Scenario,
    lane_matches,
    load_registry,
)
from collect_ci_evidence import detect_compiler, detect_os  # noqa: E402
from make_evidence import LANE_RECORD_RE, EvidenceError, detect_host, head_commit, write_once  # noqa: E402

STATE_SELECTIONS = {"all": (None, "prefix"), "active": (None,), "prefix": ("prefix",)}
SOURCE_DIRS = ("src", "include", "tests")
STRIPPED_ENV = ("BAZEL_TEST", "XML_OUTPUT_FILE")
SANITIZER_OPTION_VARS = ("ASAN_OPTIONS", "TSAN_OPTIONS", "UBSAN_OPTIONS")
QUIET_SIGNAL_EXIT_BASE = 128
QUIET_SIGNAL_EXIT_MAX = 128 + 31
DETAIL_LINES = 20
DETAIL_LINE_CHARS = 400
OUTPUT_TAIL_BLOCKS = 64
OUTPUT_BLOCK_BYTES = 65536
READER_JOIN_S = 5.0
CTEST_TIMEOUT_S = 120
CATCH2_ALL_SKIPPED_EXIT = 4
WINDOWS_EXCEPTION_STATUS = 0xC0000000

NO_TESTS_RE = re.compile(r"^No tests ran\s*$", re.M)
TOTALS_RE = re.compile(r"^test cases:\s*(\d+)(.*)$", re.M)
SKIPPED_RE = re.compile(r"\|\s*(\d+) skipped")

REDACTED = "<redacted>"
HEADER_RE = re.compile(r"""(?i)\b((?:proxy-)?authorization|set-cookie|cookie|x-api-key|api-key)(["']?\s*[:=]\s*)\S.*""")
SCHEME_RE = re.compile(r"(?i)\b(bearer|dpop)\s+[A-Za-z0-9\-._~+/]+=*")
BASIC_RE = re.compile(r"\bBasic\s+[A-Za-z0-9+/]{8,}=*")
JWT_RE = re.compile(r"\beyJ[A-Za-z0-9_-]*(?:\.[A-Za-z0-9_-]*){1,4}")
DOTTED_TOKEN_RE = re.compile(r"[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}")
SECRET_PARAM_RE = re.compile(
    r"""(?i)(?<![A-Za-z0-9])(access_token|refresh_token|id_token|token|client_secret|client_assertion|assertion|subject_token|actor_token|"""
    r"""code_verifier|password|secret|api_key)(["']?\s*[:=]\s*["']?)([^\s"'&,;}]+)"""
)


class CTestEntry(NamedTuple):
    executable: Optional[Path]
    workdir: Optional[Path]
    timeout: Optional[float] = None


# --------------------------------------------------------------------------- output


def redact(line: str) -> str:
    """Replace anything that looks like a credential in one line of test output."""
    line = HEADER_RE.sub(lambda m: m.group(1) + m.group(2) + REDACTED, line)
    line = SCHEME_RE.sub(lambda m: m.group(1) + " " + REDACTED, line)
    line = BASIC_RE.sub("Basic " + REDACTED, line)
    line = JWT_RE.sub(REDACTED, line)
    line = DOTTED_TOKEN_RE.sub(REDACTED, line)
    return SECRET_PARAM_RE.sub(lambda m: m.group(1) + m.group(2) + REDACTED, line)


def detail_lines(output: str) -> List[str]:
    """The last DETAIL_LINES non-trailing-blank lines of `output`, redacted, each at most DETAIL_LINE_CHARS long."""
    lines = output.splitlines()
    while lines and not lines[-1].strip():
        lines.pop()
    detail = []
    for line in lines[-DETAIL_LINES:]:
        clean = redact(line)
        detail.append(clean if len(clean) <= DETAIL_LINE_CHARS else clean[:DETAIL_LINE_CHARS] + "...")
    return detail


def all_skipped(output: str) -> bool:
    totals = TOTALS_RE.findall(output)
    if not totals:
        return False
    total, rest = totals[-1]
    skipped = SKIPPED_RE.search(rest)
    return int(total) > 0 and skipped is not None and int(skipped.group(1)) == int(total)


def classify(returncode: int, timed_out: bool, output: str) -> str:
    if timed_out:
        return "timeout"
    if returncode < 0 or (os.name == "nt" and returncode & 0xFFFFFFFF >= WINDOWS_EXCEPTION_STATUS):
        return "crash"
    if NO_TESTS_RE.search(output):
        return "not-run"
    if returncode == 0:
        return "pass"
    if returncode == CATCH2_ALL_SKIPPED_EXIT and all_skipped(output):
        return "skipped"
    return "fail"


# --------------------------------------------------------------------------- executables


def parse_ctest_json(data: object) -> Dict[str, CTestEntry]:
    """CTest name -> (executable, working directory) from `ctest --show-only=json-v1` output."""
    entries: Dict[str, CTestEntry] = {}
    tests = data.get("tests") if isinstance(data, dict) else None
    for test in tests if isinstance(tests, list) else []:
        if not isinstance(test, dict) or not isinstance(test.get("name"), str):
            continue
        name = test["name"]
        command = [part for part in test.get("command") or [] if isinstance(part, str)]
        executable = None
        if command:
            # A test launcher or emulator comes first: prefer the element named after the test.
            named = [part for part in command if Path(part).stem == name]
            executable = Path(named[0] if named else command[0])
        workdir = None
        timeout = None
        for prop in test.get("properties") or []:
            if not isinstance(prop, dict):
                continue
            value = prop.get("value")
            if prop.get("name") == "WORKING_DIRECTORY" and isinstance(value, str):
                workdir = Path(value)
            if prop.get("name") == "TIMEOUT" and isinstance(value, (int, float)) and not isinstance(value, bool) and value > 0:
                timeout = float(value)
        entries[name] = CTestEntry(executable, workdir, timeout)
    return entries


def ctest_entries(build_dir: Path) -> Dict[str, CTestEntry]:
    """CTest's view of the build directory; empty when ctest is missing or fails."""
    try:
        completed = subprocess.run(
            ["ctest", "--test-dir", str(build_dir), "--show-only=json-v1"],
            capture_output=True,
            text=True,
            timeout=CTEST_TIMEOUT_S,
        )
        if completed.returncode == 0:
            return parse_ctest_json(json.loads(completed.stdout))
    except (OSError, subprocess.SubprocessError, json.JSONDecodeError):
        pass
    print(f"note: ctest --show-only failed for {build_dir}; looking for executables in {build_dir / 'tests'}", file=sys.stderr)
    return {}


def locate(build_dir: Path, test: str, ctest: Dict[str, CTestEntry]) -> CTestEntry:
    entry = ctest.get(test)
    candidates = [entry.executable] if entry is not None and entry.executable is not None else []
    candidates += [build_dir / "tests" / test, build_dir / "tests" / f"{test}.exe"]
    executable = next((path for path in candidates if path.is_file()), None)
    workdir = entry.workdir if entry is not None and entry.workdir is not None else build_dir
    return CTestEntry(executable, workdir, entry.timeout if entry is not None else None)


def case_timeout(scenario: Scenario, located: CTestEntry, timeout: float) -> float:
    """Seconds one case may run: --timeout, or the longer CTest TIMEOUT of its test for an active scenario."""
    if scenario.state is None and located.timeout is not None and located.timeout > timeout:
        return located.timeout
    return timeout


# --------------------------------------------------------------------------- running


def _group_options() -> dict:
    if os.name == "nt":
        return {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
    return {"start_new_session": True}


def _kill_group(proc: subprocess.Popen) -> None:
    """Kill the case's process group: the case after a timeout, and anything it left behind."""
    if os.name == "nt":
        if proc.poll() is None:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], capture_output=True)
        return
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass


def _signal_name(number: int) -> str:
    try:
        return signal.Signals(number).name
    except ValueError:
        return str(number)


class OutputTail:
    """The last OUTPUT_TAIL_BLOCKS blocks read from a pipe by a background thread."""

    def __init__(self, stream) -> None:
        self._blocks: collections.deque = collections.deque(maxlen=OUTPUT_TAIL_BLOCKS)
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._read, args=(stream,), daemon=True)
        self._thread.start()

    def _read(self, stream) -> None:
        for block in iter(lambda: stream.read1(OUTPUT_BLOCK_BYTES), b""):
            with self._lock:
                self._blocks.append(block)

    def text(self) -> str:
        # A process that left the group can keep the pipe open; take what has arrived.
        self._thread.join(READER_JOIN_S)
        with self._lock:
            data = b"".join(self._blocks)
        return data.decode("utf-8", errors="replace")


def prepare_env(base_env: Dict[str, str], platform: str = sys.platform) -> Dict[str, str]:
    env = {key: value for key, value in base_env.items() if key not in STRIPPED_ENV}
    if platform == "darwin":
        for var in SANITIZER_OPTION_VARS:
            existing = env.get(var, "").strip()
            if "abort_on_error" not in existing:
                env[var] = f"{existing}:abort_on_error=0" if existing else "abort_on_error=0"
    return env

def run_case(scenario: Scenario, located: CTestEntry, run_timeout: float, env: Dict[str, str]) -> dict:
    entry: dict = {"id": scenario.id, "result": "not-run", "test": scenario.test}
    timeout = case_timeout(scenario, located, run_timeout)
    if timeout != run_timeout:
        entry["timeout_s"] = timeout
    if scenario.case is not None:
        entry["case"] = scenario.case
    if located.executable is None:
        entry.update(duration_ms=0, detail=[f"no executable found for CTest test {scenario.test!r}"])
        return entry
    started = time.monotonic()
    try:
        proc = subprocess.Popen(
            [str(located.executable), f"[{scenario.id}]"],
            cwd=str(located.workdir),
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            **_group_options(),
        )
    except OSError as exc:
        entry.update(duration_ms=0, detail=[redact(f"cannot start {located.executable}: {exc}")])
        return entry
    tail = OutputTail(proc.stdout)
    timed_out = False
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
    _kill_group(proc)
    returncode = proc.wait()
    duration_ms = int(round((time.monotonic() - started) * 1000))
    output = tail.text()
    if (
        sys.platform == "darwin"
        and env.get("MCP_SDK_ALLOW_MACOS_CRASH_REPORTER") != "1"
        and not timed_out
        and QUIET_SIGNAL_EXIT_BASE < returncode <= QUIET_SIGNAL_EXIT_MAX
    ):
        returncode = -(returncode - QUIET_SIGNAL_EXIT_BASE)
    entry["result"] = classify(returncode, timed_out, output)
    entry["duration_ms"] = duration_ms
    if returncode < 0:
        entry["signal"] = _signal_name(-returncode)
    else:
        entry["exit_code"] = returncode
    entry["detail"] = detail_lines(output)
    return entry


def run_scenarios(scenarios: Sequence[Scenario], build_dir: Path, timeout: float, jobs: int) -> List[dict]:
    ctest = ctest_entries(build_dir)
    env = prepare_env(dict(os.environ))
    entries: List[dict] = []
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(run_case, scenario, locate(build_dir, scenario.test, ctest), timeout, env) for scenario in scenarios]
        for future in as_completed(futures):
            entry = future.result()
            print(f"{entry['id']}: {entry['result']} ({entry['duration_ms']} ms)", flush=True)
            entries.append(entry)
    return sorted(entries, key=lambda item: item["id"])


# --------------------------------------------------------------------------- selection and record


def parse_list(value: str) -> List[str]:
    return [item.strip() for item in value.split(",") if item.strip()]


def select_scenarios(scenarios: Sequence[Scenario], packages: Set[str], lane: str, state: str, only: Sequence[str]) -> List[Scenario]:
    wanted = STATE_SELECTIONS[state]
    selected: Dict[str, Scenario] = {}
    for scenario in scenarios:
        if scenario.id.split("-", 1)[0] in packages and scenario.lane == lane and scenario.state in wanted:
            selected.setdefault(scenario.id, scenario)
    if only:
        outside = sorted(set(only) - selected.keys())
        if outside:
            raise EvidenceError(
                f"--only names scenario(s) outside the selection (packages {','.join(sorted(packages))}, lane {lane}, "
                f"state {state}; planned scenarios are never run): {', '.join(outside)}"
            )
        selected = {scenario_id: selected[scenario_id] for scenario_id in only}
    return sorted(selected.values(), key=lambda item: item.id)


def dirty_paths(root: Path) -> List[str]:
    """`git status` lines for files under src/, include/ and tests/ that differ from HEAD, untracked ones included."""
    try:
        completed = subprocess.run(
            ["git", "status", "--porcelain=v1", "--untracked-files=all", "--", *SOURCE_DIRS],
            cwd=root,
            capture_output=True,
            text=True,
            check=True,
        )
    except (OSError, subprocess.CalledProcessError) as exc:
        raise EvidenceError(f"cannot check the working tree with git status: {exc}") from exc
    return [line for line in completed.stdout.splitlines() if line.strip()]


def utc_now() -> datetime:
    return datetime.now(timezone.utc)


def iso(moment: datetime) -> str:
    return moment.strftime("%Y-%m-%dT%H:%M:%SZ")


def verify(entries: Sequence[dict], scenarios: Sequence[Scenario]) -> List[str]:
    states = {scenario.id: scenario.state for scenario in scenarios}
    mismatches = []
    for entry in entries:
        result = entry["result"]
        if states[entry["id"]] is None and result != "pass":
            mismatches.append(f"{entry['id']}: active scenario result is {result!r} (expected 'pass')")
        elif states[entry["id"]] == "prefix" and result == "pass":
            mismatches.append(
                f"{entry['id']}: prefix scenario passed: drop state prefix and the {PREFIX_TAG} tag, or the test does not reach the defect"
            )
        elif states[entry["id"]] == "prefix" and result not in PREFIX_FAILURE_RESULTS:
            mismatches.append(f"{entry['id']}: prefix scenario result is {result!r} (expected 'fail', 'crash' or 'timeout')")
    return mismatches


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Run registry scenarios one Catch2 case per process and write one evidence record.")
    parser.add_argument("--build-dir", required=True, type=Path, help="CMake build directory with the test executables")
    parser.add_argument("--packages", required=True, help="comma-separated registry packages, e.g. GAP,CM")
    parser.add_argument("--lane", required=True, help="record lane; starts with the registry lane, e.g. L1-cm-isolated-macos")
    parser.add_argument("--out", required=True, type=Path, help="output directory for the record")
    parser.add_argument("--scenario-lane", default="L1", help="registry lane whose scenarios run (default L1)")
    parser.add_argument("--state", choices=sorted(STATE_SELECTIONS), default="all", help="which scenarios run (default all; planned never)")
    parser.add_argument("--timeout", type=float, default=60.0, help="seconds per case before its process group is killed (default 60)")
    parser.add_argument("--jobs", type=int, default=4, help="cases running at once (default 4)")
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root (registry and git)")
    parser.add_argument("--compiler", help="compiler and version (default: read from the build directory)")
    parser.add_argument("--verify", action="store_true", help="exit 1 when a result contradicts the scenario's registry state")
    parser.add_argument("--allow-dirty", action="store_true", help='run although src/, include/ or tests/ differ from HEAD; records "dirty": true')
    parser.add_argument("--only", help="comma-separated scenario ids to run, within the selection")
    args = parser.parse_args(argv)

    try:
        root = args.root.resolve()
        build_dir = args.build_dir.resolve()
        if not build_dir.is_dir():
            raise EvidenceError(f"{build_dir}: build directory does not exist")
        packages = set(parse_list(args.packages))
        bad_packages = sorted(package for package in packages if PACKAGE_RE.match(package) is None)
        if not packages or bad_packages:
            raise EvidenceError(f"--packages expects registry packages such as GAP,CM, got {args.packages!r}")
        if LANE_RE.match(args.scenario_lane) is None:
            raise EvidenceError(f"--scenario-lane must be L1..L9, got {args.scenario_lane!r}")
        if LANE_RECORD_RE.match(args.lane) is None or not lane_matches(args.lane, args.scenario_lane):
            raise EvidenceError(f"--lane must start with the registry lane {args.scenario_lane}, e.g. {args.scenario_lane}-cm-isolated, got {args.lane!r}")
        if args.timeout <= 0 or args.jobs < 1:
            raise EvidenceError("--timeout must be positive and --jobs at least 1")

        problems: List[str] = []
        scenarios = load_registry(root / "tests" / "extensions" / "registry", problems, root)
        if problems:
            raise EvidenceError("registry is invalid; run tools/checks/check_extension_scenarios.py:\n" + "\n".join(problems))
        selected = select_scenarios(scenarios, packages, args.scenario_lane, args.state, parse_list(args.only or ""))
        if not selected:
            raise EvidenceError(f"no scenario of {','.join(sorted(packages))} on lane {args.scenario_lane} with --state {args.state} in the registry")

        commit = head_commit(root)
        dirty = dirty_paths(root)
        if dirty and not args.allow_dirty:
            raise EvidenceError(
                "refusing to run: files under src/, include/ or tests/ differ from HEAD (commit them, or pass --allow-dirty "
                "to record a dirty run):\n" + "\n".join(dirty)
            )
        compiler = args.compiler or detect_compiler(build_dir)
        os_name = detect_os()

        started = utc_now()
        entries = run_scenarios(selected, build_dir, args.timeout, args.jobs)
        finished = utc_now()
        record = {
            "commit": commit,
            "lane": args.lane,
            "host": detect_host(),
            "toolchain": {"compiler": compiler, "os": os_name, "peer_versions": {}},
            "started_at": iso(started),
            "finished_at": iso(finished),
            "exit_code": 0 if all(entry["result"] == "pass" for entry in entries) else 1,
            "runner": "isolated",
            "timeout_s": args.timeout,
            "dirty": bool(dirty),
            "scenarios": entries,
        }
        stamp = started.strftime("%Y%m%dT%H%M%S") + f"{started.microsecond // 1000:03d}Z"
        out_path = args.out / f"{args.lane}-{commit}-{stamp}.json"
        write_once(out_path, record)
    except EvidenceError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    counts: Dict[str, int] = {}
    for entry in entries:
        counts[entry["result"]] = counts.get(entry["result"], 0) + 1
    summary = ", ".join(f"{count} {result}" for result, count in sorted(counts.items()))
    print(f"wrote {out_path} for {args.lane} at {commit}{' (dirty working tree)' if dirty else ''}: {summary}")
    if args.verify:
        mismatches = verify(entries, selected)
        for mismatch in mismatches:
            print(mismatch)
        if mismatches:
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

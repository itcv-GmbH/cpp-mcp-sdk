#!/usr/bin/env python3
"""
Runs teardown matrix cells (.mydocs/plans/plan-concurrency-model.md, section 9.2),
each in its own process:

    MCP_CM_MATRIX_CELL=<id> <build-dir>/tests/mcp_sdk_test_concurrency_teardown_matrix "[cm-matrix-cell]"

and classifies each run as pass, fail, timeout or crash. Only implemented cells run
(status "pass" or "prefix" in cells_router.json, cells_client.json, cells_server.json).

    run_cells.py --build-dir build/cm [--status prefix|pass|all] [--object router] [--cell ID]
                 [--timeout 60] [--jobs 4] [--out FILE] [--check] [--write-observed]

--out FILE        writes the evidence record {"commit", "lane", "started_at", "finished_at",
                  "cells": [{"id", "result", "duration_ms", "detail"}]}; refuses to overwrite.
--check           exits 1 when a "pass" cell does not pass, or a "prefix" cell passes
                  ("promote it"). A prefix cell marked "sanitizer" is judged only in a build
                  with that sanitizer. A prefix cell marked "intermittent" may pass or fail.
--write-observed  rewrites only the "observed" text of the prefix cells that ran, from the
                  build that shows the defect: a cell marked "sanitizer" only from a build with
                  that sanitizer, an unmarked cell only from a plain build. It never changes a
                  "status": statuses are set by hand after reading the result. It skips cells
                  marked "intermittent": their "observed" text is written by hand.

Results: pass = the case passed and printed its cell line; fail = a failed effect, a
ThreadSanitizer or UBSan report, or the cell did not run; timeout = killed after --timeout,
or the cell detected a hang itself and abandoned the process (exit 86); crash = a signal,
a Windows exception code or an AddressSanitizer report.

Standard library only.
"""

import argparse
import concurrent.futures
import datetime
import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List, NamedTuple, Optional, Tuple

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
TABLE_FILES = ("cells_router.json", "cells_client.json", "cells_server.json")
EXECUTABLE = "mcp_sdk_test_concurrency_teardown_matrix"
ABANDON_EXIT_CODE = 86  # cm_support::kAbandonExitCode
SANITIZER_OPTION_VARS = ("ASAN_OPTIONS", "TSAN_OPTIONS", "UBSAN_OPTIONS")
QUIET_SIGNAL_EXIT_BASE = 128
QUIET_SIGNAL_EXIT_MAX = 128 + 31
CANONICAL_KEYS = ("id", "status", "reason", "observed", "sanitizer", "intermittent")
DETAIL_LIMIT = 600

CELL_LINE_RE = re.compile(r"^CM-MATRIX-CELL (\S+) result=(\w+) ?(.*)$", re.M)
EFFECT_LINE_RE = re.compile(r"^CM-MATRIX-EFFECT \S+ (.*)$", re.M)
ABANDON_LINE_RE = re.compile(r"^CM-ABANDON: (.*)$", re.M)


class CellResult(NamedTuple):
    id: str
    result: str
    duration_ms: int
    detail: str


def load_tables() -> List[Tuple[Path, dict]]:
    tables = []
    for name in TABLE_FILES:
        path = HERE / name
        tables.append((path, json.loads(path.read_text(encoding="utf-8"))))
    return tables


def write_table(path: Path, table: dict) -> None:
    """Writes a table in the layout of the checked-in files: one cell per line."""
    lines = []
    for entry in table["cells"]:
        ordered = {key: entry[key] for key in CANONICAL_KEYS if key in entry}
        ordered.update({key: value for key, value in entry.items() if key not in ordered})
        lines.append("    " + json.dumps(ordered, ensure_ascii=False))
    objects = ", ".join(json.dumps(name) for name in table["objects"])
    text = '{\n  "objects": [' + objects + '],\n  "cells": [\n' + ",\n".join(lines) + "\n  ]\n}\n"
    path.write_text(text, encoding="utf-8")


def find_executable(build_dir: Path) -> Optional[Path]:
    tests = build_dir / "tests"
    for candidate in (tests / EXECUTABLE, tests / (EXECUTABLE + ".exe"), tests / "Release" / (EXECUTABLE + ".exe")):
        if candidate.is_file():
            return candidate
    return None


def build_sanitizer(build_dir: Path) -> str:
    """MCP_SDK_SANITIZER of the build ("", "address" or "thread")."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return ""
    match = re.search(r"^MCP_SDK_SANITIZER:[A-Z]+=(.*)$", cache.read_text(encoding="utf-8", errors="replace"), re.M)
    return match.group(1).strip() if match else ""


def lane_of(sanitizer: str) -> str:
    if sanitizer == "address":
        return "L6-cm-matrix-asan"
    if sanitizer == "thread":
        return "L6-cm-matrix-tsan"
    return "L1-cm-matrix"


def head_commit() -> str:
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def now_iso() -> str:
    return datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0).isoformat()


def shorten(text: str) -> str:
    text = " ".join(text.split())
    return text if len(text) <= DETAIL_LIMIT else text[: DETAIL_LIMIT - 3] + "..."


def signal_name(returncode: int) -> str:
    try:
        return signal.Signals(-returncode).name
    except ValueError:
        return f"signal {-returncode}"


def first_line_with(text: str, needle: str) -> str:
    for line in text.splitlines():
        if needle in line:
            return line.strip()
    return needle


FRAME_RE = re.compile(r"^\s*#(\d+) 0x[0-9a-fA-F]+ in (.*)$")


def frame_text(description: str) -> str:
    """`ns::f(args) file.cpp:12` -> `ns::f file.cpp:12` (no argument lists, no addresses)."""
    location = ""
    if " " in description and re.search(r"\S+:\d+$", description):
        description, location = description.rsplit(" ", 1)
    name = description.split("(", 1)[0].strip()
    return f"{name} {location}".strip()


def sanitizer_summary(stderr: str, marker: str) -> str:
    """Kind and first three frames of the first sanitizer report, without pids and addresses."""
    lines = stderr.splitlines()
    start = next((index for index, line in enumerate(lines) if marker in line), None)
    if start is None:
        return marker
    kind = lines[start].split(marker, 1)[1].strip()
    kind = re.sub(r"\s*\(pid=\d+\)", "", re.sub(r" on address 0x[0-9a-fA-F]+.*$", "", kind))
    access = ""
    frames: List[str] = []
    for line in lines[start + 1 :]:
        if not access and re.match(r"^\s*(READ|WRITE|Read|Write|Atomic)", line):
            access = re.sub(r" at 0x[0-9a-fA-F]+| thread T\d+", "", line.strip())
        match = FRAME_RE.match(line)
        if match:
            if match.group(1) == "0" and frames:
                break
            frames.append(frame_text(match.group(2)))
            if len(frames) == 3:
                break
    summary = marker.split("ERROR: ", 1)[-1].split("WARNING: ", 1)[-1] + kind
    if access:
        summary += f" ({access})"
    if frames:
        summary += " at " + " <- ".join(frames)
    return summary


def classify(cell_id: str, returncode: Optional[int], stdout: str, stderr: str, timeout: float) -> Tuple[str, str]:
    if returncode is None:
        return "timeout", f"killed after {timeout:g} s"
    if "ERROR: AddressSanitizer" in stderr:
        return "crash", sanitizer_summary(stderr, "ERROR: AddressSanitizer: ")
    if returncode == ABANDON_EXIT_CODE:
        abandon = ABANDON_LINE_RE.search(stderr)
        return "timeout", abandon.group(1) if abandon else "the cell abandoned the process (exit 86)"
    if returncode < 0:
        return "crash", signal_name(returncode)
    if os.name == "nt" and returncode >= 0xC0000000:
        return "crash", f"exception code 0x{returncode:08X}"

    cell_line = next((m for m in CELL_LINE_RE.finditer(stdout) if m.group(1) == cell_id), None)
    effects = [m.group(1) for m in EFFECT_LINE_RE.finditer(stdout)]
    if "WARNING: ThreadSanitizer" in stderr:
        return "fail", sanitizer_summary(stderr, "WARNING: ThreadSanitizer: ")
    if "runtime error:" in stderr:
        return "fail", "UBSan " + first_line_with(stderr, "runtime error:")
    if returncode == 0:
        if cell_line is None or cell_line.group(2) != "pass":
            return "fail", "exit 0 but the cell did not report a pass (did it run?)"
        return "pass", cell_line.group(3)
    if effects:
        return "fail", " | ".join(effects)
    if cell_line is None:
        tail = (stdout + stderr).strip().splitlines()[-3:]
        return "fail", f"exit {returncode}; the cell did not report: " + " / ".join(tail)
    return "fail", f"exit {returncode}: " + cell_line.group(3)


def prepare_env(base_env: Dict[str, str], cell_id: str, platform: str = sys.platform) -> Dict[str, str]:
    env = dict(base_env, MCP_CM_MATRIX_CELL=cell_id)
    if platform == "darwin":
        for var in SANITIZER_OPTION_VARS:
            existing = env.get(var, "").strip()
            if "abort_on_error" not in existing:
                env[var] = f"{existing}:abort_on_error=0" if existing else "abort_on_error=0"
    return env


def run_cell(executable: Path, cell_id: str, timeout: float) -> CellResult:
    env = prepare_env(dict(os.environ), cell_id)
    extra = {"start_new_session": True} if os.name == "posix" else {}
    started = time.monotonic()
    process = subprocess.Popen(
        [str(executable), "[cm-matrix-cell]"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        text=True,
        errors="replace",
        **extra,
    )
    returncode: Optional[int]
    try:
        stdout, stderr = process.communicate(timeout=timeout)
        returncode = process.returncode
    except subprocess.TimeoutExpired:
        if os.name == "posix":
            os.killpg(process.pid, signal.SIGKILL)
        else:
            process.kill()
        stdout, stderr = process.communicate()
        returncode = None
    if (
        returncode is not None
        and sys.platform == "darwin"
        and env.get("MCP_SDK_ALLOW_MACOS_CRASH_REPORTER") != "1"
        and QUIET_SIGNAL_EXIT_BASE < returncode <= QUIET_SIGNAL_EXIT_MAX
    ):
        returncode = -(returncode - QUIET_SIGNAL_EXIT_BASE)
    duration_ms = int((time.monotonic() - started) * 1000)
    result, detail = classify(cell_id, returncode, stdout, stderr, timeout)
    return CellResult(cell_id, result, duration_ms, shorten(detail))


def select(tables: List[Tuple[Path, dict]], status: str, objects: List[str], cells: List[str]) -> List[dict]:
    wanted = ("pass", "prefix") if status == "all" else (status,)
    selected = []
    for _, table in tables:
        for entry in table["cells"]:
            if entry.get("status") not in wanted:
                continue
            if objects and entry["id"].split("/", 1)[0] not in objects:
                continue
            if cells and entry["id"] not in cells:
                continue
            selected.append(entry)
    return selected


def judged_here(entry: dict, sanitizer: str) -> bool:
    """Whether a pass of this prefix cell in this build means "promote it".

    A cell marked "sanitizer" shows its defect only in a build with that sanitizer, and a
    cell marked "intermittent" passes in some runs by definition.
    """
    if entry.get("intermittent"):
        return False
    marked = entry.get("sanitizer", "")
    return not marked or marked == sanitizer


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Run teardown matrix cells, each in its own process.")
    parser.add_argument("--build-dir", default="build/cm", type=Path)
    parser.add_argument("--status", choices=("prefix", "pass", "all"), default="all")
    parser.add_argument("--object", action="append", default=[], help="only cells of this object (repeatable)")
    parser.add_argument("--cell", action="append", default=[], help="only this cell id (repeatable)")
    parser.add_argument("--timeout", type=float, default=60.0, help="seconds per cell process")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--out", type=Path, help="write the evidence record here (refuses to overwrite)")
    parser.add_argument("--check", action="store_true", help="exit 1 when a pass cell fails or a prefix cell passes")
    parser.add_argument("--write-observed", action="store_true", help="update the observed text of the prefix cells that ran")
    args = parser.parse_args(argv)

    if args.out is not None and args.out.exists():
        print(f"error: {args.out} exists; evidence records are never overwritten", file=sys.stderr)
        return 2
    executable = find_executable(args.build_dir)
    if executable is None:
        print(f"error: {EXECUTABLE} not found under {args.build_dir}/tests (build it first)", file=sys.stderr)
        return 2

    tables = load_tables()
    selected = select(tables, args.status, args.object, args.cell)
    if not selected:
        print("no implemented cell matches the selection", file=sys.stderr)
        return 2

    sanitizer = build_sanitizer(args.build_dir)
    lane = lane_of(sanitizer)
    started_at = now_iso()
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(lambda entry: run_cell(executable, entry["id"], args.timeout), selected))
    finished_at = now_iso()

    by_id: Dict[str, CellResult] = {result.id: result for result in results}
    counts: Dict[str, int] = {}
    problems: List[str] = []
    for entry in selected:
        result = by_id[entry["id"]]
        counts[result.result] = counts.get(result.result, 0) + 1
        print(f"{result.result:8} {result.duration_ms:6d} ms  [{entry['status']}] {result.id}  {result.detail}")
        if entry["status"] == "pass" and result.result != "pass":
            problems.append(f"{result.id}: status pass, observed {result.result}: {result.detail}")
        if entry["status"] == "prefix" and result.result == "pass" and judged_here(entry, sanitizer):
            problems.append(f"{result.id}: status prefix but it passes: promote it")

    flavour = sanitizer or "plain"
    print(f"\n{len(results)} cells ({flavour} build, lane {lane}): " + ", ".join(f"{name}={count}" for name, count in sorted(counts.items())))
    for problem in problems:
        print(f"MISMATCH {problem}")

    if args.out is not None:
        record = {
            "commit": head_commit(),
            "lane": lane,
            "started_at": started_at,
            "finished_at": finished_at,
            "cells": [result._asdict() for result in results],
        }
        with open(args.out, "x", encoding="utf-8") as handle:
            json.dump(record, handle, indent=2)
            handle.write("\n")
        print(f"wrote {args.out}")

    if args.write_observed:
        for path, table in tables:
            changed = False
            for entry in table["cells"]:
                result = by_id.get(entry["id"])
                # Observed in the build that shows the defect: a marked cell under its sanitizer, an unmarked one in a plain build.
                # An intermittent cell keeps its hand-written text: one run cannot describe it.
                if result is None or entry.get("status") != "prefix" or entry.get("sanitizer", "") != sanitizer or entry.get("intermittent"):
                    continue
                observed = f"{result.result} ({flavour} build): {result.detail}"
                if entry.get("observed") != observed:
                    entry["observed"] = observed
                    changed = True
            if changed:
                write_table(path, table)
                print(f"updated observed results in {path.name}")

    return 1 if args.check and problems else 0


if __name__ == "__main__":
    sys.exit(main())

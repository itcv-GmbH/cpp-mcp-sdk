#!/usr/bin/env python3
"""Run the official MCP conformance suite against a C++ fixture server.

The runner starts the C++ fixture server on an ephemeral port (the fixture
binds port 0 and prints its URL), runs `conformance server` against it, and
always stops the fixture. Two selections:

  --scenario NAME --spec-version REV  one scenario at that protocol revision
  --requirements REV                  every scenario the frozen requirement set
                                      of REV names, all against one fixture
                                      process (the long-lived server shape)

The runner's JSON result (outcome plus the suite's checks per scenario) is
written to --results-dir.

Exit status: 0 pass, 1 fail, 2 harness error (fixture did not start, timeout,
no checks). A single scenario passes when the suite exits 0 and reports no
FAILURE check; a requirement-set run passes when the suite exits 0, which it
does only when every scored scenario passes.
"""

import argparse
import datetime
import json
import os
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Optional

LANE = "L5-conformance-official"
FIXTURE_READY_TIMEOUT_SECONDS = 20.0
STOP_GRACE_SECONDS = 5.0
LISTEN_PATTERN = re.compile(r"listening on (http://\S+)")
# The suite saves each scenario's checks under server-<scenario>-<ISO timestamp>/.
RESULT_DIR_PATTERN = re.compile(r"^server-(?P<scenario>.+)-\d{4}-\d{2}-\d{2}T[0-9-]+Z$")


class HarnessError(RuntimeError):
    pass


class ManagedProcess:
    """A child process that is always stopped: stdin EOF, then SIGTERM, then SIGKILL."""

    def __init__(self, argv: list[str], log_path: Path) -> None:
        self._log = log_path.open("w", encoding="utf-8")
        self._lines: "queue.Queue[Optional[str]]" = queue.Queue()
        self.process = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        self._reader = threading.Thread(target=self._pump, daemon=True)
        self._reader.start()

    def _pump(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            self._log.write(line)
            self._log.flush()
            self._lines.put(line)
        self._lines.put(None)

    def wait_for(self, pattern: re.Pattern[str], timeout_seconds: float) -> re.Match[str]:
        deadline = time.monotonic() + timeout_seconds
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise HarnessError(f"fixture did not report readiness within {timeout_seconds:.0f}s")
            try:
                line = self._lines.get(timeout=remaining)
            except queue.Empty:
                continue
            if line is None:
                raise HarnessError(f"fixture exited with code {self.process.wait()} before reporting readiness")
            match = pattern.search(line)
            if match:
                return match

    def stop(self) -> None:
        if self.process.poll() is None and self.process.stdin is not None:
            try:
                self.process.stdin.close()
            except OSError:
                pass
        for action in (None, self.process.terminate, self.process.kill):
            if self.process.poll() is not None:
                break
            if action is not None:
                action()
            try:
                self.process.wait(timeout=STOP_GRACE_SECONDS)
            except subprocess.TimeoutExpired:
                continue
        self._reader.join(timeout=STOP_GRACE_SECONDS)
        self._log.close()


def raise_on_signal(signum: int, _frame: Any) -> None:
    raise SystemExit(128 + signum)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--node", required=True, help="Node.js executable")
    parser.add_argument("--node-dir", required=True, help="Directory holding the npm ci install of the pinned suite")
    parser.add_argument("--fixture", required=True, help="C++ fixture server executable")
    selection = parser.add_mutually_exclusive_group(required=True)
    selection.add_argument("--scenario", help="Conformance scenario name")
    selection.add_argument("--requirements", help="Run the frozen requirement set of this protocol revision")
    parser.add_argument("--spec-version", help="Protocol revision a single scenario runs at (required with --scenario)")
    parser.add_argument("--results-dir", required=True, help="Directory for the runner's JSON results and logs")
    parser.add_argument("--timeout", type=float, default=180.0, help="Hard timeout in seconds for the suite run")
    args = parser.parse_args()
    if args.scenario is not None and args.spec_version is None:
        parser.error("--scenario requires --spec-version")
    if args.requirements is not None and args.spec_version is not None:
        parser.error("--requirements fixes the protocol revision; omit --spec-version")
    return args


def suite_paths(node_dir: Path) -> tuple[Path, str]:
    package_dir = node_dir / "node_modules" / "@modelcontextprotocol" / "conformance"
    manifest = package_dir / "package.json"
    if not manifest.is_file():
        raise HarnessError(f"conformance suite not installed at {package_dir} (run the npm ci setup test)")
    version = json.loads(manifest.read_text(encoding="utf-8"))["version"]
    return package_dir / "dist" / "index.js", version


def read_scenarios(output_dir: Path) -> list[dict[str, Any]]:
    scenarios: list[dict[str, Any]] = []
    for checks_file in sorted(output_dir.rglob("checks.json")):
        match = RESULT_DIR_PATTERN.match(checks_file.parent.name)
        loaded = json.loads(checks_file.read_text(encoding="utf-8"))
        checks = [item for item in loaded if isinstance(item, dict)] if isinstance(loaded, list) else []
        failed = [check.get("id", "<unnamed>") for check in checks if check.get("status") == "FAILURE"]
        scenarios.append(
            {
                "scenario": match.group("scenario") if match else checks_file.parent.name,
                "result": "fail" if failed or not checks else "pass",
                "failed_checks": failed,
                "checks": checks,
            }
        )
    return scenarios


def source_commit() -> Optional[str]:
    commit = os.environ.get("CI_COMMIT_SHA")
    if commit:
        return commit
    try:
        completed = subprocess.run(
            ["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            timeout=10,
            check=True,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return completed.stdout.strip() or None


def utc_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def node_version(node: str) -> str:
    completed = subprocess.run([node, "--version"], capture_output=True, text=True, timeout=30, check=True)
    return completed.stdout.strip()


def main() -> int:
    for signum in (signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, raise_on_signal)

    args = parse_args()
    results_dir = Path(args.results_dir).resolve()
    results_dir.mkdir(parents=True, exist_ok=True)
    if args.scenario is not None:
        label = args.scenario
        stem = "server-" + args.scenario.replace("/", "__")
        selection = ["--scenario", args.scenario, "--spec-version", args.spec_version]
    else:
        label = f"requirements {args.requirements}"
        stem = f"server-requirements-{args.requirements}"
        selection = ["--requirements", args.requirements]
    result_path = results_dir / f"{stem}.json"
    if result_path.exists():
        result_path.unlink()

    record: dict[str, Any] = {
        "lane": LANE,
        "commit": source_commit(),
        "mode": "server",
        "selection": {"scenario": args.scenario, "spec_version": args.spec_version, "requirements": args.requirements},
        "fixture": Path(args.fixture).name,
        "started_at": utc_now(),
        "result": "error",
    }
    exit_code = 2
    fixture: Optional[ManagedProcess] = None
    output_dir = Path(tempfile.mkdtemp(prefix=f"{stem}-", dir=results_dir))
    started = time.monotonic()
    try:
        cli, suite_version = suite_paths(Path(args.node_dir).resolve())
        record["peer_versions"] = {"@modelcontextprotocol/conformance": suite_version, "node": node_version(args.node)}

        fixture = ManagedProcess([args.fixture, "--port", "0"], results_dir / f"{stem}.fixture.log")
        server_url = fixture.wait_for(LISTEN_PATTERN, FIXTURE_READY_TIMEOUT_SECONDS).group(1)
        record["server_url"] = server_url

        command = [args.node, str(cli), "server", "--url", server_url, *selection, "--output-dir", str(output_dir)]
        with (results_dir / f"{stem}.suite.log").open("w", encoding="utf-8") as suite_log:
            try:
                completed = subprocess.run(
                    command, stdin=subprocess.DEVNULL, stdout=suite_log, stderr=subprocess.STDOUT, timeout=args.timeout, check=False
                )
            except subprocess.TimeoutExpired as error:
                raise HarnessError(f"conformance suite exceeded the {args.timeout:.0f}s timeout") from error

        scenarios = read_scenarios(output_dir)
        record["suite_exit_code"] = completed.returncode
        record["scenarios"] = scenarios
        if not scenarios:
            raise HarnessError("conformance suite produced no checks")
        if args.scenario is not None:
            passed = completed.returncode == 0 and all(item["result"] == "pass" for item in scenarios)
        else:
            passed = completed.returncode == 0
        exit_code = 0 if passed else 1
        record["result"] = "pass" if passed else "fail"
    except HarnessError as error:
        record["error"] = str(error)
        exit_code = 2
    finally:
        if fixture is not None:
            fixture.stop()
            record["fixture_exit_code"] = fixture.process.returncode
        shutil.rmtree(output_dir, ignore_errors=True)
        record["finished_at"] = utc_now()
        record["duration_ms"] = int((time.monotonic() - started) * 1000)
        record["exit_code"] = exit_code
        result_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    print(f"{label}: {record['result']} ({result_path})")
    for scenario in record.get("scenarios", []):
        for check in scenario["checks"]:
            if check.get("status") == "FAILURE":
                print(f"  FAILURE {scenario['scenario']}:{check.get('id')}: {check.get('errorMessage', '')}")
    if "error" in record:
        print(f"  harness error: {record['error']}")
    return exit_code


if __name__ == "__main__":
    sys.exit(main())

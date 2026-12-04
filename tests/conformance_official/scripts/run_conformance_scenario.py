#!/usr/bin/env python3
"""Run the official MCP conformance suite against a C++ fixture.

Server mode (default): the runner starts the C++ fixture server on an
ephemeral port (the fixture binds port 0 and prints its URL), runs
`conformance server` against it, and always stops the fixture. Selections:

  --scenario NAME [--spec-version REV]  one scenario; without --spec-version
                                        the suite picks the revision (2026-07-28
                                        for extension scenarios)
  --requirements REV                    every scenario the frozen requirement set
                                        of REV names, all against one fixture
                                        process (the long-lived server shape)

Client mode (--mode client): `conformance client --command <fixture>
--scenario NAME` starts the suite's mock servers and then the C++ fixture
client itself. The suite appends the mock server URL as the fixture's last
argument and passes MCP_CONFORMANCE_SCENARIO, MCP_CONFORMANCE_PROTOCOL_VERSION
and (when the scenario has credentials) MCP_CONFORMANCE_CONTEXT in the
environment. Without --spec-version the suite runs extension scenarios at
2025-11-25 (initialize handshake); `--spec-version 2026-07-28 --force` runs
them on the stateless wire.

The suite runs in its own process group, which is killed on every exit path,
so a fixture client the suite started never outlives the runner. The runner's
JSON result (outcome plus the suite's checks per scenario) is written to
--results-dir.

Exit status: 0 pass, 1 fail, 2 harness error (fixture did not start, timeout,
no checks). A single scenario passes when the suite exits 0 and reports no
FAILURE and no SKIPPED check (in client mode the suite also fails on WARNING
checks, a client timeout, and a non-zero client exit unless the scenario allows
it); a requirement-set run passes when the suite exits 0, which it does only
when every scored scenario passes.
"""

import argparse
import datetime
import json
import os
import queue
import re
import shlex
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
POLL_INTERVAL_SECONDS = 0.05
LISTEN_PATTERN = re.compile(r"listening on (http://\S+)")
# The suite saves each scenario's checks under server-<scenario>-<ISO timestamp>/
# (server mode) or <scenario>-<ISO timestamp>/ (client mode; client scenario
# names may contain "/", which becomes a subdirectory).
RESULT_DIR_PATTERN = re.compile(r"^(?:server-)?(?P<scenario>.+)-\d{4}-\d{2}-\d{2}T[0-9-]+Z$")
POSIX = os.name == "posix"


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


def process_group_alive(process: subprocess.Popen[Any]) -> bool:
    process.poll()  # reap the group leader so a zombie does not count as alive
    try:
        os.killpg(process.pid, 0)
    except (ProcessLookupError, PermissionError):
        # PermissionError: the id now names another user's group, not ours.
        return False
    return True


def stop_process_group(process: subprocess.Popen[Any]) -> None:
    """Stops the suite and everything it started (SIGTERM, then SIGKILL)."""
    if not POSIX:
        if process.poll() is None:
            process.kill()
        process.wait(timeout=STOP_GRACE_SECONDS)
        return
    for signum in (signal.SIGTERM, signal.SIGKILL):
        if not process_group_alive(process):
            break
        try:
            os.killpg(process.pid, signum)
        except (ProcessLookupError, PermissionError):
            break
        deadline = time.monotonic() + STOP_GRACE_SECONDS
        while time.monotonic() < deadline and process_group_alive(process):
            time.sleep(POLL_INTERVAL_SECONDS)
    process.wait(timeout=STOP_GRACE_SECONDS)


def run_suite(command: list[str], log_path: Path, timeout_seconds: float) -> int:
    with log_path.open("w", encoding="utf-8") as suite_log:
        process = subprocess.Popen(
            command, stdin=subprocess.DEVNULL, stdout=suite_log, stderr=subprocess.STDOUT, start_new_session=POSIX
        )
        try:
            return process.wait(timeout=timeout_seconds)
        except subprocess.TimeoutExpired as error:
            raise HarnessError(f"conformance suite exceeded the {timeout_seconds:.0f}s timeout") from error
        finally:
            stop_process_group(process)


def raise_on_signal(signum: int, _frame: Any) -> None:
    raise SystemExit(128 + signum)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--node", required=True, help="Node.js executable")
    parser.add_argument("--node-dir", required=True, help="Directory holding the npm ci install of the pinned suite")
    parser.add_argument("--mode", choices=("server", "client"), default="server", help="Suite leg to run")
    parser.add_argument("--fixture", required=True, help="C++ fixture executable: a server (server mode) or a client (client mode)")
    selection = parser.add_mutually_exclusive_group(required=True)
    selection.add_argument("--scenario", help="Conformance scenario name")
    selection.add_argument("--requirements", help="Run the frozen requirement set of this protocol revision (server mode)")
    parser.add_argument("--spec-version", help="Protocol revision a single scenario runs at (default: the suite's choice)")
    parser.add_argument("--force", action="store_true", help="Run the scenario even if --spec-version is outside its applicability window")
    parser.add_argument("--results-dir", required=True, help="Directory for the runner's JSON results and logs")
    parser.add_argument("--timeout", type=float, default=180.0, help="Hard timeout in seconds for the suite run")
    parser.add_argument("--client-timeout", type=float, default=60.0, help="Seconds the suite gives the fixture client (client mode)")
    parser.add_argument(
        "--expect-client-output",
        help="Regular expression the fixture client's stdout/stderr must match (client mode), e.g. the reason a client is expected to abort",
    )
    args = parser.parse_args()
    if args.requirements is not None and args.mode != "server":
        parser.error("--requirements is supported in server mode only")
    if args.requirements is not None and (args.spec_version is not None or args.force):
        parser.error("--requirements fixes the protocol revision; omit --spec-version and --force")
    if args.force and args.spec_version is None:
        parser.error("--force needs --spec-version")
    if args.expect_client_output is not None and args.mode != "client":
        parser.error("--expect-client-output is supported in client mode only")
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
        match = RESULT_DIR_PATTERN.match(checks_file.parent.relative_to(output_dir).as_posix())
        loaded = json.loads(checks_file.read_text(encoding="utf-8"))
        checks = [item for item in loaded if isinstance(item, dict)] if isinstance(loaded, list) else []
        failed = [check.get("id", "<unnamed>") for check in checks if check.get("status") == "FAILURE"]
        # A SKIPPED check proves nothing: the suite skips a check when the
        # implementation never reached the behaviour under test (a Skills client
        # that never lists, a server that never declares the extension), and it
        # still exits 0. A single-scenario test must not pass that way.
        skipped = [check.get("id", "<unnamed>") for check in checks if check.get("status") == "SKIPPED"]
        scenarios.append(
            {
                "scenario": match.group("scenario") if match else checks_file.parent.name,
                "result": "fail" if failed or skipped or not checks else "pass",
                "failed_checks": failed,
                "skipped_checks": skipped,
                "checks": checks,
            }
        )
    return scenarios


def collect_client_output(output_dir: Path, log_path: Path) -> str:
    """Keeps the fixture client's stdout and stderr, which the suite saves next to checks.json."""
    parts: list[str] = []
    for stream in ("stdout", "stderr"):
        for captured in sorted(output_dir.rglob(f"{stream}.txt")):
            parts.append(f"--- {stream} ---\n{captured.read_text(encoding='utf-8', errors='replace')}\n")
    text = "".join(parts)
    log_path.write_text(text, encoding="utf-8")
    return text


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
        stem = f"{args.mode}-" + args.scenario.replace("/", "__")
        if args.mode == "client" and args.spec_version is not None:
            stem += f"-at-{args.spec_version}"
        selection = ["--scenario", args.scenario]
        if args.spec_version is not None:
            selection += ["--spec-version", args.spec_version]
        if args.force:
            selection.append("--force")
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
        "mode": args.mode,
        "selection": {
            "scenario": args.scenario,
            "spec_version": args.spec_version,
            "force": args.force,
            "requirements": args.requirements,
        },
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

        if args.mode == "server":
            fixture = ManagedProcess([args.fixture, "--port", "0"], results_dir / f"{stem}.fixture.log")
            server_url = fixture.wait_for(LISTEN_PATTERN, FIXTURE_READY_TIMEOUT_SECONDS).group(1)
            record["server_url"] = server_url
            command = [args.node, str(cli), "server", "--url", server_url, *selection, "--output-dir", str(output_dir)]
        else:
            # The suite runs the command through a shell after splitting it on
            # spaces, so the quoted path survives as one word.
            client_command = shlex.quote(str(Path(args.fixture).resolve()))
            command = [
                args.node,
                str(cli),
                "client",
                "--command",
                client_command,
                *selection,
                "--timeout",
                str(int(args.client_timeout * 1000)),
                "--output-dir",
                str(output_dir),
            ]

        suite_exit_code = run_suite(command, results_dir / f"{stem}.suite.log", args.timeout)
        client_output = collect_client_output(output_dir, results_dir / f"{stem}.client.log") if args.mode == "client" else ""

        scenarios = read_scenarios(output_dir)
        record["suite_exit_code"] = suite_exit_code
        record["scenarios"] = scenarios
        if not scenarios:
            raise HarnessError("conformance suite produced no checks")
        if args.scenario is not None:
            passed = suite_exit_code == 0 and all(item["result"] == "pass" for item in scenarios)
        else:
            passed = suite_exit_code == 0
        if args.expect_client_output is not None:
            matched = re.search(args.expect_client_output, client_output) is not None
            record["expected_client_output"] = {"pattern": args.expect_client_output, "matched": matched}
            passed = passed and matched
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
    reported = {"FAILURE"}
    if args.mode == "client":
        reported.add("WARNING")
    if args.scenario is not None:
        reported.add("SKIPPED")
    for scenario in record.get("scenarios", []):
        for check in scenario["checks"]:
            if check.get("status") in reported:
                print(f"  {check.get('status')} {scenario['scenario']}:{check.get('id')}: {check.get('errorMessage') or check.get('description', '')}")
    if record.get("suite_exit_code") not in (None, 0):
        print(f"  suite exit code {record['suite_exit_code']} (see {stem}.suite.log)")
    expected = record.get("expected_client_output")
    if expected is not None and not expected["matched"]:
        print(f"  client output does not match {expected['pattern']!r} (see {stem}.client.log)")
    if "error" in record:
        print(f"  harness error: {record['error']}")
    return exit_code


if __name__ == "__main__":
    sys.exit(main())

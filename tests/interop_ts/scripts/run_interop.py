#!/usr/bin/env python3
"""L4 interop runner: the pinned TypeScript MCP SDK against C++ fixtures.

Directions:
  ts-client-to-cpp-server         C++ server fixture on an ephemeral port,
                                  TypeScript client lists its tools.
  cpp-client-to-ts-server         TypeScript server on an ephemeral port, C++
                                  client fixture lists its tools.
  skills-ts-client-to-cpp-server  C++ Skills server fixture serving
                                  --skills-dir, TypeScript SkillsClient
                                  (ts_skills_client.mjs) runs --skills-case.
  skills-cpp-client-to-ts-server  TypeScript Skills server (ts_skills_server.mjs)
                                  serving --skills-dir, C++ SkillsClient fixture
                                  runs --skills-case.
  tasks-ts-client-to-cpp-server   C++ tasks server fixture, TypeScript ext-tasks
                                  requester (ts_tasks_client.mjs) runs
                                  --tasks-case on protocol revision 2026-07-28.

Skills directions run on --protocol 2026-07-28 or 2025-11-25 (legacy session).

Servers bind port 0 and print their URL; the runner reads it, runs the client
under a hard timeout, and always stops the server (stdin EOF, SIGTERM,
SIGKILL). A JSON result is written to --results-dir.
Exit status: 0 pass, 1 client failure, 2 harness error.
"""

import argparse
import datetime
import json
import os
import queue
import re
import secrets
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Optional

LANE = "L4-interop-ts"
SERVER_READY_TIMEOUT_SECONDS = 20.0
STOP_GRACE_SECONDS = 5.0
LISTEN_PATTERN = re.compile(r"listening on (http://\S+)")
CPP_SERVER_TOOL = "cpp_modern_echo"
TS_SERVER_NAME = "ts-interop-server"
TS_SERVER_TOOL = "ts_interop_echo"
SKILLS_DIRECTIONS = ("skills-ts-client-to-cpp-server", "skills-cpp-client-to-ts-server")
SKILLS_CASES = {
    "skills-ts-client-to-cpp-server": ("verify", "no-directory-read", "tampered"),
    "skills-cpp-client-to-ts-server": ("verify", "tampered"),
}
TASKS_DIRECTION = "tasks-ts-client-to-cpp-server"
TASKS_CASES = ("lifecycle", "input", "cancel", "failed", "mcp-name", "mcp-name-mismatch", "undeclared", "unknown-task")
# The file the "tampered" C++ server serves with bytes that differ from its manifest.
SKILLS_TAMPERED_URI = "skill://interop-skill/references/GUIDE.md"


class HarnessError(RuntimeError):
    pass


class ManagedProcess:
    """A child process that is always stopped: stdin EOF, then SIGTERM, then SIGKILL."""

    def __init__(self, argv: list[str], log_path: Path, cwd: Optional[Path] = None) -> None:
        self._log = log_path.open("w", encoding="utf-8")
        self._lines: "queue.Queue[Optional[str]]" = queue.Queue()
        self.process = subprocess.Popen(
            argv,
            cwd=cwd,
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
                raise HarnessError(f"server did not report readiness within {timeout_seconds:.0f}s")
            try:
                line = self._lines.get(timeout=remaining)
            except queue.Empty:
                continue
            if line is None:
                raise HarnessError(f"server exited with code {self.process.wait()} before reporting readiness")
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
    parser.add_argument("direction", choices=["ts-client-to-cpp-server", "cpp-client-to-ts-server", *SKILLS_DIRECTIONS, TASKS_DIRECTION])
    parser.add_argument("--node", required=True, help="Node.js executable")
    parser.add_argument("--node-dir", required=True, help="npm ci install holding the TypeScript scripts")
    parser.add_argument("--cpp-server", help="C++ server fixture (ts-client-to-cpp-server, skills-ts-client-to-cpp-server, tasks-ts-client-to-cpp-server)")
    parser.add_argument("--cpp-client", help="C++ client fixture (cpp-client-to-ts-server, skills-cpp-client-to-ts-server)")
    parser.add_argument("--skills-dir", help="Skill fixture tree both sides serve and compare against (Skills directions)")
    parser.add_argument("--skills-case", help="Skills case: verify, no-directory-read (TypeScript client only) or tampered")
    parser.add_argument("--tasks-case", choices=TASKS_CASES, help="Tasks case run by ts_tasks_client.mjs (tasks-ts-client-to-cpp-server)")
    parser.add_argument("--protocol", choices=["2026-07-28", "2025-11-25"], default="2026-07-28", help="Protocol revision of a Skills run")
    parser.add_argument("--results-dir", required=True, help="Directory for the JSON result and logs")
    parser.add_argument("--timeout", type=float, default=120.0, help="Hard timeout in seconds for the client run")
    args = parser.parse_args()
    if args.direction in SKILLS_DIRECTIONS:
        if not args.skills_dir:
            parser.error("--skills-dir is required for the Skills directions")
        if args.skills_case not in SKILLS_CASES[args.direction]:
            parser.error(f"--skills-case must be one of {', '.join(SKILLS_CASES[args.direction])} for {args.direction}")
    if args.direction == TASKS_DIRECTION and args.tasks_case is None:
        parser.error(f"--tasks-case is required for {TASKS_DIRECTION}")
    return args


def result_stem(args: argparse.Namespace) -> str:
    if args.direction in SKILLS_DIRECTIONS:
        return f"{args.direction}-{args.skills_case}-{args.protocol}"
    if args.direction == TASKS_DIRECTION:
        return f"{args.direction}-{args.tasks_case}"
    return args.direction


def package_versions(node_dir: Path) -> dict[str, str]:
    versions: dict[str, str] = {}
    scope = node_dir / "node_modules" / "@modelcontextprotocol"
    for name in ("client", "server", "node", "ext-tasks"):
        manifest = scope / name / "package.json"
        if not manifest.is_file():
            raise HarnessError(f"@modelcontextprotocol/{name} not installed under {node_dir} (run the npm ci setup test)")
        versions[f"@modelcontextprotocol/{name}"] = json.loads(manifest.read_text(encoding="utf-8"))["version"]
    return versions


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


def run_client(argv: list[str], log_path: Path, timeout: float, env: Optional[dict[str, str]] = None, cwd: Optional[Path] = None) -> int:
    with log_path.open("w", encoding="utf-8") as log:
        try:
            completed = subprocess.run(
                argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, timeout=timeout, check=False
            )
        except subprocess.TimeoutExpired as error:
            raise HarnessError(f"client exceeded the {timeout:.0f}s timeout") from error
    return completed.returncode


def main() -> int:
    for signum in (signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, raise_on_signal)

    args = parse_args()
    node_dir = Path(args.node_dir).resolve()
    results_dir = Path(args.results_dir).resolve()
    results_dir.mkdir(parents=True, exist_ok=True)
    stem = result_stem(args)
    result_path = results_dir / f"{stem}.json"
    if result_path.exists():
        result_path.unlink()

    record: dict[str, Any] = {"lane": LANE, "direction": args.direction, "commit": source_commit(), "started_at": utc_now(), "result": "error"}
    if args.direction in SKILLS_DIRECTIONS:
        record["skills_case"] = args.skills_case
        record["protocol"] = args.protocol
    if args.direction == TASKS_DIRECTION:
        record["tasks_case"] = args.tasks_case
        record["protocol"] = "2026-07-28"
    exit_code = 2
    server: Optional[ManagedProcess] = None
    started = time.monotonic()
    try:
        record["peer_versions"] = package_versions(node_dir)
        client_log = results_dir / f"{stem}.client.log"
        if args.direction == "ts-client-to-cpp-server":
            if not args.cpp_server:
                raise HarnessError("--cpp-server is required")
            token = secrets.token_urlsafe(24)
            server = ManagedProcess([args.cpp_server, "--port", "0", "--token", token], results_dir / f"{stem}.server.log")
            url = server.wait_for(LISTEN_PATTERN, SERVER_READY_TIMEOUT_SECONDS).group(1)
            env = dict(os.environ, MCP_INTEROP_BEARER_TOKEN=token)
            client_exit = run_client(
                [args.node, "ts_client_list_tools.mjs", "--url", url, "--expect-tool", CPP_SERVER_TOOL], client_log, args.timeout, env=env, cwd=node_dir
            )
        elif args.direction == "cpp-client-to-ts-server":
            if not args.cpp_client:
                raise HarnessError("--cpp-client is required")
            server = ManagedProcess([args.node, "ts_server.mjs", "--port", "0"], results_dir / f"{stem}.server.log", cwd=node_dir)
            url = server.wait_for(LISTEN_PATTERN, SERVER_READY_TIMEOUT_SECONDS).group(1)
            client_exit = run_client(
                [args.cpp_client, "--endpoint", url, "--expect-tool", TS_SERVER_TOOL, "--expect-server", TS_SERVER_NAME], client_log, args.timeout
            )
        elif args.direction == "skills-ts-client-to-cpp-server":
            if not args.cpp_server:
                raise HarnessError("--cpp-server is required")
            skills_dir = str(Path(args.skills_dir).resolve())
            server_argv = [args.cpp_server, "--port", "0", "--skills-dir", skills_dir]
            if args.skills_case != "no-directory-read":
                server_argv.append("--directory-read")
            if args.skills_case == "tampered":
                server_argv += ["--tamper-uri", SKILLS_TAMPERED_URI]
            server = ManagedProcess(server_argv, results_dir / f"{stem}.server.log")
            url = server.wait_for(LISTEN_PATTERN, SERVER_READY_TIMEOUT_SECONDS).group(1)
            client_exit = run_client(
                [args.node, "ts_skills_client.mjs", "--url", url, "--protocol", args.protocol, "--skills-dir", skills_dir, "--case", args.skills_case],
                client_log,
                args.timeout,
                cwd=node_dir,
            )
        elif args.direction == TASKS_DIRECTION:
            if not args.cpp_server:
                raise HarnessError("--cpp-server is required")
            server = ManagedProcess([args.cpp_server, "--port", "0"], results_dir / f"{stem}.server.log")
            url = server.wait_for(LISTEN_PATTERN, SERVER_READY_TIMEOUT_SECONDS).group(1)
            client_exit = run_client([args.node, "ts_tasks_client.mjs", "--url", url, "--case", args.tasks_case], client_log, args.timeout, cwd=node_dir)
        else:
            if not args.cpp_client:
                raise HarnessError("--cpp-client is required")
            skills_dir = str(Path(args.skills_dir).resolve())
            server = ManagedProcess(
                [args.node, "ts_skills_server.mjs", "--port", "0", "--skills-dir", skills_dir, "--case", args.skills_case],
                results_dir / f"{stem}.server.log",
                cwd=node_dir,
            )
            url = server.wait_for(LISTEN_PATTERN, SERVER_READY_TIMEOUT_SECONDS).group(1)
            client_exit = run_client(
                [args.cpp_client, "--endpoint", url, "--protocol", args.protocol, "--skills-dir", skills_dir, "--case", args.skills_case],
                client_log,
                args.timeout,
            )
        record["server_url"] = url
        record["client_exit_code"] = client_exit
        exit_code = 0 if client_exit == 0 else 1
        record["result"] = "pass" if exit_code == 0 else "fail"
    except HarnessError as error:
        record["error"] = str(error)
        exit_code = 2
    finally:
        if server is not None:
            server.stop()
            record["server_exit_code"] = server.process.returncode
        record["finished_at"] = utc_now()
        record["duration_ms"] = int((time.monotonic() - started) * 1000)
        record["exit_code"] = exit_code
        result_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

    print(f"{stem}: {record['result']} ({result_path})")
    for log_name in (f"{stem}.client.log", f"{stem}.server.log"):
        log_path = results_dir / log_name
        if exit_code != 0 and log_path.is_file():
            print(f"--- {log_name}")
            print(log_path.read_text(encoding="utf-8"))
    if "error" in record:
        print(f"harness error: {record['error']}")
    return exit_code


if __name__ == "__main__":
    sys.exit(main())

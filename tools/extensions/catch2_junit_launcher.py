#!/usr/bin/env python3
"""
CTest test launcher that makes every Catch2 test executable write its own JUnit file.

`ctest --output-junit` reports one result per executable. Scenario evidence needs one
result per Catch2 test case, which only the executable's own JUnit reporter produces.
Catch2 3.x adds a JUnit reporter writing to $XML_OUTPUT_FILE when $BAZEL_TEST is set
(catch_config.cpp, readBazelEnvVars), next to the default console reporter, so no test
arguments change. Executables without Catch2 ignore both variables.

Configure (CMake >= 3.29):
  cmake ... "-DCMAKE_TEST_LAUNCHER=<python3>;<repo>/tools/extensions/catch2_junit_launcher.py"
Run:
  MCP_EXT_JUNIT_DIR=<dir> ctest --test-dir <build> --output-junit <dir>/ctest.xml ...

Without MCP_EXT_JUNIT_DIR the launcher only runs the command. On POSIX the launcher
replaces itself with the test (exec), so CTest timeouts and signals reach the test.
"""

import os
import subprocess
import sys
from pathlib import Path


def junit_environment(command: str, junit_dir: str) -> dict:
    name = Path(command).name
    if name.lower().endswith(".exe"):
        name = name[:-4]
    env = dict(os.environ)
    env["BAZEL_TEST"] = "1"
    env["XML_OUTPUT_FILE"] = str(Path(junit_dir) / f"{name}.xml")
    return env


def main(argv: list) -> int:
    if not argv:
        print("usage: catch2_junit_launcher.py <test executable> [args...]", file=sys.stderr)
        return 2
    junit_dir = os.environ.get("MCP_EXT_JUNIT_DIR")
    if junit_dir:
        Path(junit_dir).mkdir(parents=True, exist_ok=True)
        env = junit_environment(argv[0], junit_dir)
    else:
        env = dict(os.environ)
    if os.name == "posix":
        os.execvpe(argv[0], argv, env)
    return subprocess.run(argv, env=env).returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

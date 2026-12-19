#!/usr/bin/env python3
"""Emit the CTest test names affected by a push's change set.

Modes:
  ALL            a library, contract or build-system path changed (every test
                 executable links mcp::sdk, so every test is affected), or the
                 change set could not be determined (fail-safe).
  <one name/line> the test executables that own the changed test sources.

Paths that affect neither tests nor the build (notes, docs, plans) are ignored;
an empty selection is treated as ALL by the caller (fail-safe). The CI lanes
join the names with "|" into a single `ctest -R` regex.

Change-set base, in order: CI_COMMIT_BEFORE_SHA (branch push), CI_MERGE_REQUEST_
DIFF_BASE_SHA (merge request). A pipeline with neither (the first push of a
branch, a pipeline started through the API, the web or a schedule) has no change
set and runs everything; outside CI the base is HEAD~1 (local dry run).
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# Every test executable links the library, so a change here affects all of them.
LIBRARY_PATHS = ("src/", "include/", "cmake/")
# Build/contract paths: a change here can affect any test (graph, targets, checks, tooling).
CONTRACT_DIRS = ("tools/",)
CONTRACT_FILES = ("CMakeLists.txt", "conanfile.py", "VERSION", ".gitlab-ci.yml")

REGISTRATIONS = (
    # mcp_add_test(<target> <sources...>) — tests/CMakeLists.txt.
    (re.compile(r"mcp_add_test\(\s*(\w+)\s+([^)]*)\)"), None),
    # mcp_add_cm_test(<target> <sources...>) — tests/concurrency/cm_tests.cmake.
    # An include() keeps CMAKE_CURRENT_SOURCE_DIR at the including scope
    # (tests/), so its sources are tests/-relative, not file-relative.
    (re.compile(r"mcp_add_cm_test\(\s*(\w+)\s+([^)]*)\)"), "tests"),
    # add_executable(<target> <sources...>) anywhere under tests/.
    (re.compile(r"add_executable\(\s*(\w+)\s+([^)]*)\)"), None),
)


def _git(*args: str) -> str:
    return subprocess.run(("git", "-C", str(ROOT), *args), capture_output=True, text=True, check=True).stdout


def changed_files() -> list[str] | None:
    base = os.environ.get("CI_COMMIT_BEFORE_SHA", "")
    if base and set(base) != {"0"}:
        return _git("diff", "--name-only", base, "HEAD").splitlines()
    merge_base = os.environ.get("CI_MERGE_REQUEST_DIFF_BASE_SHA", "")
    if merge_base:
        return _git("diff", "--name-only", merge_base, "HEAD").splitlines()
    if os.environ.get("CI"):
        return None
    try:
        return _git("diff", "--name-only", "HEAD~1", "HEAD").splitlines()
    except subprocess.CalledProcessError:
        return None


def registrations() -> list[tuple[str, list[str], Path]]:
    found: list[tuple[str, list[str], Path]] = []
    cmake_files = sorted((ROOT / "tests").rglob("CMakeLists.txt")) + sorted((ROOT / "tests").rglob("*.cmake"))
    for cmake in cmake_files:
        # Included .cmake files keep the including scope's source dir (tests/);
        # plain CMakeLists.txt files use their own directory.
        base = Path("tests") if cmake.suffix == ".cmake" else cmake.parent.relative_to(ROOT)
        text = cmake.read_text(encoding="utf-8")
        for pattern, forced in REGISTRATIONS:
            pattern_base = Path(forced) if forced is not None else base
            for match in pattern.finditer(text):
                target, raw_sources = match.group(1), match.group(2)
                sources = [s for s in re.split(r"[\s]+", raw_sources.strip()) if s.endswith(".cpp")]
                if sources:
                    found.append((target, sources, pattern_base))
    return found


def main() -> int:
    files = changed_files()
    if files is None:
        print("ALL")
        return 0
    for path in files:
        if path.startswith(LIBRARY_PATHS + CONTRACT_DIRS) or path.endswith(CONTRACT_FILES):
            print("ALL")
            return 0
    affected: set[str] = set()
    table = registrations()
    for path in files:
        if not path.startswith("tests/"):
            continue
        for target, sources, base in table:
            for source in sources:
                if (base / source).as_posix() == path or (Path("tests") / source).as_posix() == path:
                    affected.add(target)
    print("\n".join(sorted(affected)) if affected else "ALL")
    return 0


if __name__ == "__main__":
    sys.exit(main())
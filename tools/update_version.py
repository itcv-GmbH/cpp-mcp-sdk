#!/usr/bin/env python3
"""Update all committed release version metadata from one version value."""

import re
import sys
from pathlib import Path


VERSION_PATTERN = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")





def main() -> int:
    if len(sys.argv) != 2:
        print("usage: tools/update_version.py X.Y.Z", file=sys.stderr)
        return 2

    version = sys.argv[1]
    if not VERSION_PATTERN.fullmatch(version):
        print(f"invalid semantic version: {version}", file=sys.stderr)
        return 2

    project_root = Path(__file__).resolve().parent.parent
    (project_root / "VERSION").write_text(f"{version}\n", encoding="utf-8")
    # VERSION is the single version source: CMake reads it directly, and the
    # Conan recipe version comes from CI/release tooling (--version=... or
    # the VERSION file for local `conan create`), so nothing else to rewrite.

    print(f"Updated release metadata to {version}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

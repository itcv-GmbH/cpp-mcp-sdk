#!/usr/bin/env python3
"""Update all committed release version metadata from one version value.

Writes VERSION and every documented reference to the version (see version_references.py).
CHANGELOG.md is not rewritten: its "## [X.Y.Z] - date" section is written by hand, and
tools/checks/check_version_consistency.py fails until it exists.
"""

import sys
from pathlib import Path

import version_references


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: tools/update_version.py X.Y.Z", file=sys.stderr)
        return 2

    version = sys.argv[1]
    if not version_references.VERSION_PATTERN.fullmatch(version):
        print(f"invalid semantic version: {version}", file=sys.stderr)
        return 2

    project_root = Path(__file__).resolve().parent.parent
    # VERSION is the single version source for the build: CMake reads it directly, and the
    # Conan recipe version comes from CI/release tooling (--version=... or the VERSION file
    # for local `conan create`).
    (project_root / "VERSION").write_text(f"{version}\n", encoding="utf-8")

    for name in version_references.REFERENCE_FILES:
        path = project_root / name
        text = path.read_text(encoding="utf-8")
        updated = version_references.rewrite(text, version)
        if updated != text:
            path.write_text(updated, encoding="utf-8")
            print(f"updated {name}")

    print(f"Updated release metadata to {version}")
    if not version_references.has_changelog_section(project_root, version):
        print(f"CHANGELOG.md has no '## [{version}]' section yet: add it before committing")
    return 0


if __name__ == "__main__":
    sys.exit(main())

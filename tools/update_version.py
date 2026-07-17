#!/usr/bin/env python3
"""Update all committed release version metadata from one version value."""

import re
import sys
from pathlib import Path


VERSION_PATTERN = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")


def replace_json_string_field(path: Path, field: str, version: str) -> None:
    text = path.read_text(encoding="utf-8")
    pattern = re.compile(rf'("{re.escape(field)}"\s*:\s*")([^"]+)(")')
    updated, count = pattern.subn(rf"\g<1>{version}\3", text, count=1)
    if count != 1:
        raise RuntimeError(f"Could not update {field!r} in {path}")
    path.write_text(updated, encoding="utf-8")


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
    replace_json_string_field(project_root / "vcpkg.json", "version", version)
    replace_json_string_field(project_root / "vcpkg/ports/mcp-cpp-sdk/vcpkg.json", "version-string", version)

    print(f"Updated release metadata to {version}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

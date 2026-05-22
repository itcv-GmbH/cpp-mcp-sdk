#!/usr/bin/env python3
"""Verify release version metadata is synchronized."""

import json
import re
import sys
from pathlib import Path


VERSION_PATTERN = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")


def read_json(path: Path) -> dict:
    with path.open("r", encoding="utf-8") as handle:
        return json.load(handle)


def main() -> int:
    project_root = Path(__file__).resolve().parent.parent.parent
    version_path = project_root / "VERSION"
    version = version_path.read_text(encoding="utf-8").strip()

    errors = []
    if not VERSION_PATTERN.fullmatch(version):
        errors.append(f"VERSION must contain X.Y.Z, got: {version!r}")

    root_manifest_version = read_json(project_root / "vcpkg.json").get("version")
    if root_manifest_version != version:
        errors.append(f"vcpkg.json version is {root_manifest_version!r}, expected {version!r}")

    port_manifest_version = read_json(project_root / "vcpkg/ports/mcp-cpp-sdk/vcpkg.json").get("version-string")
    if port_manifest_version != version:
        errors.append(f"vcpkg port version-string is {port_manifest_version!r}, expected {version!r}")

    cmake_lists = (project_root / "CMakeLists.txt").read_text(encoding="utf-8")
    if "file(READ \"${CMAKE_CURRENT_SOURCE_DIR}/VERSION\" MCP_CPP_SDK_VERSION)" not in cmake_lists:
        errors.append("CMakeLists.txt must read the canonical VERSION file")
    if "VERSION ${MCP_CPP_SDK_VERSION}" not in cmake_lists:
        errors.append("CMakeLists.txt project() must use MCP_CPP_SDK_VERSION")

    version_header = (project_root / "include/mcp/sdk/version.hpp").read_text(encoding="utf-8")
    if "#include <mcp/sdk/version_config.hpp>" not in version_header:
        errors.append("include/mcp/sdk/version.hpp must include generated version_config.hpp")

    if errors:
        print("VERSION consistency check failed:")
        for error in errors:
            print(f"  - {error}")
        return 1

    print(f"OK: version metadata is synchronized at {version}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

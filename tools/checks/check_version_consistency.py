#!/usr/bin/env python3
"""Verify release version metadata is synchronized."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import version_references  # noqa: E402

VERSION_PATTERN = version_references.VERSION_PATTERN


def main() -> int:
    project_root = Path(__file__).resolve().parent.parent.parent
    version_path = project_root / "VERSION"
    version = version_path.read_text(encoding="utf-8").strip()

    errors = []
    if not VERSION_PATTERN.fullmatch(version):
        errors.append(f"VERSION must contain X.Y.Z, got: {version!r}")
    else:
        # Documentation repeats the version; every such place must name this one.
        for name in version_references.REFERENCE_FILES:
            text = (project_root / name).read_text(encoding="utf-8")
            for number, line in version_references.stale_lines(text, version):
                errors.append(f"{name}:{number} does not match VERSION {version}: {line.strip()}")

        if not version_references.has_changelog_section(project_root, version):
            errors.append(f"{version_references.CHANGELOG_FILE} has no '## [{version}]' section")

    # Conan is the only package-manager surface: the recipe takes its version
    # from CI/release tooling (--version=...) or from VERSION via CMake, so
    # there is no manifest version field to keep in sync beyond VERSION itself.
    recipe = (project_root / "conanfile.py").read_text(encoding="utf-8")
    if 'name = "cpp-mcp-sdk"' not in recipe:
        errors.append("conanfile.py must keep the cpp-mcp-sdk package name")
    if 'exports_sources' not in recipe or '"VERSION"' not in recipe:
        errors.append("conanfile.py must export the canonical VERSION file")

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

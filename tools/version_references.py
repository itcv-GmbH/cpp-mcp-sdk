"""The places outside VERSION that state the SDK's release version.

CMake and the Conan recipe read VERSION. Documentation cannot, so it repeats the version:
in `conan create --version=`, in `git clone --branch v`, in a FetchContent `GIT_TAG v`, and
in the `cpp-mcp-sdk/[>=A.B <C.D]` range consumers are told to require.
tools/update_version.py rewrites them and tools/checks/check_version_consistency.py fails
when one of them is out of step.
"""

import re
from pathlib import Path
from typing import List, Tuple

VERSION_PATTERN = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")

# Files that repeat the version, relative to the repository root.
REFERENCE_FILES = (
    "README.md",
    "conanfile.py",
    "docs/dependencies.md",
    "examples/consumer_find_package/README.md",
)

CHANGELOG_FILE = "CHANGELOG.md"

_EXACT = (
    re.compile(r"(--version=)[0-9]+\.[0-9]+\.[0-9]+"),
    re.compile(r"(--branch v)[0-9]+\.[0-9]+\.[0-9]+"),
    re.compile(r"(GIT_TAG\s+v)[0-9]+\.[0-9]+\.[0-9]+"),
)
_RANGE = re.compile(r"(cpp-mcp-sdk/\[)>=[0-9]+(?:\.[0-9]+)* <[0-9]+(?:\.[0-9]+)*(\])")


def consumer_range(version: str) -> str:
    """The range documented for consumers: this minor line before 1.0, this major line after."""
    major, minor, _patch = (int(part) for part in version.split("."))
    upper = f"0.{minor + 1}" if major == 0 else f"{major + 1}"
    return f">={major}.{minor} <{upper}"


def rewrite(text: str, version: str) -> str:
    """`text` with every version reference set to `version`."""
    for pattern in _EXACT:
        text = pattern.sub(lambda match: match.group(1) + version, text)
    return _RANGE.sub(lambda match: match.group(1) + consumer_range(version) + match.group(2), text)


def stale_lines(text: str, version: str) -> List[Tuple[int, str]]:
    """(line number, line) of every line whose version reference is not `version`."""
    return [(number, line) for number, line in enumerate(text.splitlines(), start=1) if rewrite(line, version) != line]


def has_changelog_section(project_root: Path, version: str) -> bool:
    changelog = (project_root / CHANGELOG_FILE).read_text(encoding="utf-8")
    return re.search(rf"^## \[{re.escape(version)}\]", changelog, flags=re.MULTILINE) is not None

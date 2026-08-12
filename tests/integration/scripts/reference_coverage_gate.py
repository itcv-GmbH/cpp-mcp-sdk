#!/usr/bin/env python3
"""
Coverage gate for MCP protocol surface items, per protocol mode.

This script parses COVERAGE.md and verifies that every protocol surface item
in a mode's gated tables (Requests / Notifications / Headers / Errors / Meta /
Caching / Tasks, including rows listed under "### Pending Surface") is mapped
to at least one test in that mode's Test Mapping section.

The 100%-mapped-surface semantics are unchanged from the original single-mode
gate; this extension scopes the check per mode so the legacy (initialize/
session) surface and the stateless (2026-07-28) surface are each verified
independently. This gate is distinct from numeric line coverage.

Supported formats:
- New: one "## <mode>" section per mode, each with its own gated tables and
  "### Test Mapping (<mode>)" section.
- Legacy flat format (no "##" sections): treated as a single "legacy" mode.
"""

import argparse
import re
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

#: Headings whose item tables are gated (first column = protocol item).
#: Pending Surface rows are gated too: a listed surface item must always be
#: mapped to a test, regardless of its status column ("Pending" marks the
#: product/test status, never an escape hatch from the mapping duty).
GATED_HEADINGS = frozenset({"requests", "notifications", "headers", "errors", "meta", "caching", "tasks"})

#: First-column cells that are table chrome, not protocol items.
TABLE_CHROME_CELLS = frozenset({"protocol item", "test coverage", "coverage", "status"})


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Verify per-mode protocol surface coverage for MCP SDK tests"
    )
    parser.add_argument(
        "--coverage-file",
        required=True,
        help="Path to the COVERAGE.md file",
    )
    return parser.parse_args()


def parse_item_table(lines: List[str]) -> List[str]:
    """Parse a markdown table's first column into protocol item names."""
    items: List[str] = []
    for line in lines:
        match = re.match(r"^\|\s*`?([^`|\n]+)`?\s*\|", line)
        if not match:
            continue
        item = match.group(1).strip()
        if not item or re.match(r"^-+$", item):
            continue  # separator row
        if item.lower() in TABLE_CHROME_CELLS:
            continue  # header row
        items.append(item)
    return items


def parse_mode_section(section: str) -> Tuple[str, List[Tuple[str, List[str]]], Dict[str, List[str]]]:
    """Parse one mode section into (name, gated tables, test mapping)."""
    lines = section.splitlines()
    name = lines[0].lstrip("#").strip() if lines else "legacy"

    gated_tables: List[Tuple[str, List[str]]] = []
    mapping: Dict[str, List[str]] = {}

    current_heading: Optional[str] = None
    current_rows: List[str] = []

    def flush_table() -> None:
        nonlocal current_heading, current_rows
        if current_heading is not None and current_rows:
            items = parse_item_table(current_rows)
            if current_heading in GATED_HEADINGS or current_heading.startswith("pending"):
                gated_tables.append((current_heading, items))
        current_heading = None
        current_rows = []

    for line in lines[1:]:
        stripped = line.strip()
        if stripped.startswith("### "):
            flush_table()
            heading = stripped[4:].strip().lower()
            if heading.startswith("test mapping"):
                current_heading = None
            else:
                # Gated headings and Pending Surface headings both collect item
                # rows; Pending rows are gated and carry a status column only.
                current_heading = heading
            continue
        if stripped.startswith("## "):
            # Start of the next mode section; stop parsing this one.
            break
        if not stripped:
            continue
        if stripped.startswith("|"):
            if current_heading is not None:
                current_rows.append(line)
            continue
        # Test Mapping lines ("test_name: item1, item2, ...") sit under the
        # "### Test Mapping" heading, where current_heading is None.
        match = re.match(r"^([^:\s]+):\s*(.+)$", line)
        if match:
            test_name = match.group(1).strip()
            items = [item.strip() for item in match.group(2).split(",") if item.strip()]
            mapping[test_name] = items
            continue

    flush_table()
    return name, gated_tables, mapping


def extract_modes(content: str) -> List[Tuple[str, List[Tuple[str, List[str]]], Dict[str, List[str]]]]:
    """Split content into per-mode sections. Flat files become one legacy mode."""
    modes: List[Tuple[str, List[Tuple[str, List[str]]], Dict[str, List[str]]]] = []

    if "## " not in content:
        name, gated, mapping = parse_mode_section("## legacy\n" + content)
        return [(name, gated, mapping)]

    for section in re.split(r"(?m)^(?=## )", content):
        stripped = section.strip()
        if not stripped or not stripped.startswith("## "):
            continue  # preamble before the first mode heading
        modes.append(parse_mode_section(stripped))
    return modes


def check_mode(name: str, gated_tables: List[Tuple[str, List[str]]], mapping: Dict[str, List[str]]) -> Tuple[bool, List[Tuple[str, str]]]:
    """Return (all_covered, uncovered_items) where uncovered items are (heading, item)."""
    covered: set[str] = set()
    for items in mapping.values():
        covered.update(items)

    uncovered: List[Tuple[str, str]] = []
    for heading, items in gated_tables:
        for item in items:
            if item not in covered:
                uncovered.append((heading, item))
    return len(uncovered) == 0, uncovered


def main() -> int:
    args = parse_args()
    coverage_file = Path(args.coverage_file)

    if not coverage_file.is_file():
        print(f"Error: Coverage file not found: {coverage_file}", file=sys.stderr)
        return 1

    content = coverage_file.read_text(encoding="utf-8")
    modes = extract_modes(content)

    if not modes:
        print("Error: Could not find any mode sections in coverage file", file=sys.stderr)
        return 1

    failures: List[Tuple[str, List[Tuple[str, str]]]] = []
    for name, gated_tables, mapping in modes:
        if not gated_tables and not mapping:
            print(f"Warning: mode '{name}' has no gated tables or test mapping", file=sys.stderr)
            continue
        all_covered, uncovered = check_mode(name, gated_tables, mapping)
        if not all_covered:
            failures.append((name, uncovered))

    if not failures:
        print("All protocol surface items are covered by tests (all modes).")
        return 0

    for name, uncovered in failures:
        print(f"ERROR: mode '{name}' has uncovered protocol surface items:")
        for heading, item in sorted(uncovered):
            print(f"  - [{heading}] {item}")
        print()
    total_uncovered = sum(len(items) for _, items in failures)
    print(f"Total uncovered: {total_uncovered}")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""
Gate for the extension scenario registry (plan section 4).

Inputs, relative to the repository root:
- tests/extensions/registry/*.json: one file per package,
  {"package": "TSK", "scenarios": [{"id": "TSK-P-001", "polarity": "positive",
  "rows": ["TSK-01"], "lane": "L1", "test": "<ctest name>", "case": "<Catch2 title>"}]}
  with an optional "state": absent (active: the test exists and must pass), "prefix"
  (the test exists, asserts the fixed behaviour and does not pass yet) or "planned"
  (the id is reserved; there is no test yet, so "test" and "case" are optional).
  An active scenario may carry "not_applicable": {"<record lane>": "<reason>"} for
  the record lanes (e.g. "L1-unit-windows") on which its test skips itself because the
  platform cannot run it; every other lane of the scenario must still pass. A scenario of a
  lane that runs at milestone gates, not per push (L8 and L9, plan
  .mydocs/plans/plan-concurrency-model.md section 9.1), carries "lane_kind": "milestone".
- tests/extensions/rows.json: every requirement row, {"rows": [{"id": "TSK-01",
  "package": "TSK", "required": false, "polarity": "both"}]}
- tests/**/*.cpp: Catch2 test cases carrying the scenario id as a tag, e.g. [TSK-P-001];
  the case of a "prefix" scenario also carries [cm-prefix].

Fails (exit 1, one line per problem) when:
- a registry file or scenario is malformed, or a scenario id is malformed or duplicated;
- "lane_kind" is not "milestone", is set on a lane other than L8 or L9, or an L8 or L9
  scenario that is not planned lacks it;
- an L1/L2/L6 scenario that is not planned has its tag on no Catch2 test case, the case
  title differs from the registry, or its CTest name is not declared under tests/;
- the test case bound to a prefix scenario lacks [cm-prefix], the case of an active
  scenario carries it, or a case carries it without any scenario id tag;
- the tag of a planned scenario appears in tests/**/*.cpp;
- a tag that looks like a scenario id appears in tests/**/*.cpp but in no registry file;
- a required row has no active positive or no active negative scenario (a
  "negative-only" row needs only a negative one); prefix and planned scenarios do
  not count;
- with --evidence DIR --commit SHA: an active scenario has no "pass" result in the
  evidence records of that commit, or any non-pass result there other than "skipped"
  on a lane its "not_applicable" names; it passes on such a lane (the declaration is
  stale); a prefix scenario has a "pass" result; a planned scenario has any result.
  A milestone scenario needs its pass only when a record of its lane exists for the
  commit; without one it is reported as a notice (not run), neither a pass nor a problem.
  With --require-prefix-evidence, also when a prefix scenario has no "fail", "crash"
  or "timeout" result for that commit.

Only the standard library is used: the lint job runs it on a bare Python image.
"""

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Dict, Iterable, List, NamedTuple, Optional, Set, Tuple

PACKAGE_RE = re.compile(r"^[A-Z][A-Z0-9]{1,4}$")
SCENARIO_ID_RE = re.compile(r"^(?P<pkg>[A-Z][A-Z0-9]{1,4})-(?P<pol>[PN])-(?P<num>\d{3})$")
ROW_ID_RE = re.compile(r"^(?P<pkg>[A-Z][A-Z0-9]{1,4})-\d{2}$")
# Deliberately looser than SCENARIO_ID_RE so that near-miss tags ([TSK-P-12]) are reported.
TAG_CANDIDATE_RE = re.compile(r"\[([A-Z][A-Z0-9]{1,4}-[PN]-\d+)\]")
LANE_RE = re.compile(r"^L[1-9]$")
COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")
# Lanes whose scenarios are Catch2 cases: the unit lanes and the sanitizer lane, which runs the same suites.
CATCH2_LANES = {"L1", "L2", "L6"}
STATES = ("prefix", "planned")
LANE_KINDS = ("milestone",)
# Lanes that run at milestone gates, not per push (plan section 9.1).
MILESTONE_LANES = ("L8", "L9")
PREFIX_TAG = "cm-prefix"
# Results that show a prefix scenario's defect; "not-run" and "skipped" show nothing.
PREFIX_FAILURE_RESULTS = {"fail", "crash", "timeout"}
POLARITIES = {"P": "positive", "N": "negative"}
ROW_POLARITIES = {"both", "negative-only"}
CASE_MACROS = {
    "TEST_CASE": "plain",
    "CATCH_TEST_CASE": "plain",
    "TEST_CASE_METHOD": "plain",
    "CATCH_TEST_CASE_METHOD": "plain",
    "METHOD_AS_TEST_CASE": "plain",
    "TEMPLATE_TEST_CASE": "plain",
    "TEMPLATE_TEST_CASE_SIG": "plain",
    "TEMPLATE_PRODUCT_TEST_CASE": "plain",
    "TEMPLATE_LIST_TEST_CASE": "plain",
    "TEMPLATE_TEST_CASE_METHOD": "plain",
    "SCENARIO": "scenario",
    "CATCH_SCENARIO": "scenario",
}
CASE_MACRO_RE = re.compile(r"\b(" + "|".join(sorted(CASE_MACROS, key=len, reverse=True)) + r")\s*\(")
ESCAPES = {"n": "\n", "t": "\t", "\\": "\\", '"': '"', "'": "'", "0": "\0"}


class Scenario(NamedTuple):
    id: str
    polarity: str
    rows: Tuple[str, ...]
    lane: str
    test: str
    case: Optional[str]
    source: str
    state: Optional[str] = None
    not_applicable: Tuple[Tuple[str, str], ...] = ()
    lane_kind: Optional[str] = None


class Row(NamedTuple):
    id: str
    package: str
    required: bool
    polarity: str


class TestCase(NamedTuple):
    title: str
    tags: Tuple[str, ...]
    path: str
    line: int


class TestIndex(NamedTuple):
    cases: Tuple[TestCase, ...]
    tag_locations: Dict[str, List[Tuple[str, int]]]
    ctest_tokens: Set[str]


# --------------------------------------------------------------------------- loading


def display_path(path: Path, root: Optional[Path]) -> str:
    if root is not None:
        try:
            return path.resolve().relative_to(root).as_posix()
        except ValueError:
            pass
    return path.as_posix()


def load_json(path: Path, problems: List[str], label: str) -> Optional[object]:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        problems.append(f"{label}: cannot read JSON: {exc}")
        return None


def load_rows(path: Path, problems: List[str], root: Optional[Path] = None) -> Dict[str, Row]:
    rows: Dict[str, Row] = {}
    label = display_path(path, root)
    if not path.is_file():
        problems.append(f"{label}: missing requirement row list")
        return rows
    data = load_json(path, problems, label)
    if data is None:
        return rows
    if not isinstance(data, dict) or not isinstance(data.get("rows"), list):
        problems.append(f'{label}: expected an object with a "rows" array')
        return rows
    for index, entry in enumerate(data["rows"]):
        where = f"{label}: rows[{index}]"
        if not isinstance(entry, dict):
            problems.append(f"{where}: not an object")
            continue
        row_id = entry.get("id")
        match = ROW_ID_RE.match(row_id) if isinstance(row_id, str) else None
        if match is None:
            problems.append(f"{where}: malformed row id {row_id!r}")
            continue
        package = entry.get("package")
        if package != match.group("pkg"):
            problems.append(f"{where}: row {row_id} has package {package!r}, expected {match.group('pkg')!r}")
            continue
        required = entry.get("required")
        if not isinstance(required, bool):
            problems.append(f'{where}: row {row_id} needs a boolean "required"')
            continue
        polarity = entry.get("polarity", "both")
        if polarity not in ROW_POLARITIES:
            problems.append(f"{where}: row {row_id} has unknown polarity {polarity!r}")
            continue
        if row_id in rows:
            problems.append(f"{where}: duplicate row id {row_id}")
            continue
        rows[row_id] = Row(row_id, package, required, polarity)
    return rows


def load_registry(registry_dir: Path, problems: List[str], root: Optional[Path] = None) -> List[Scenario]:
    scenarios: List[Scenario] = []
    if not registry_dir.is_dir():
        return scenarios
    for path in sorted(registry_dir.glob("*.json")):
        label = display_path(path, root)
        data = load_json(path, problems, label)
        if data is None:
            continue
        if not isinstance(data, dict):
            problems.append(f"{label}: expected an object")
            continue
        package = data.get("package")
        if not isinstance(package, str) or PACKAGE_RE.match(package) is None:
            problems.append(f"{label}: malformed package {package!r}")
            continue
        entries = data.get("scenarios")
        if not isinstance(entries, list):
            problems.append(f'{label}: expected a "scenarios" array')
            continue
        for index, entry in enumerate(entries):
            scenario = parse_scenario(entry, package, f"{label}: scenarios[{index}]", problems)
            if scenario is not None:
                scenarios.append(scenario)
    return scenarios


def parse_scenario(entry: object, package: str, where: str, problems: List[str]) -> Optional[Scenario]:
    if not isinstance(entry, dict):
        problems.append(f"{where}: not an object")
        return None
    scenario_id = entry.get("id")
    match = SCENARIO_ID_RE.match(scenario_id) if isinstance(scenario_id, str) else None
    if match is None:
        problems.append(f"{where}: malformed scenario id {scenario_id!r} (expected <PKG>-P-nnn or <PKG>-N-nnn)")
        return None
    ok = True
    if match.group("pkg") != package:
        problems.append(f"{where}: {scenario_id} is filed under package {package}")
        ok = False
    polarity = entry.get("polarity")
    if polarity != POLARITIES[match.group("pol")]:
        problems.append(f"{where}: {scenario_id} has polarity {polarity!r}, the id says {POLARITIES[match.group('pol')]!r}")
        ok = False
    rows = entry.get("rows")
    if not isinstance(rows, list) or not rows or not all(isinstance(row, str) for row in rows):
        problems.append(f'{where}: {scenario_id} needs a non-empty "rows" array of row ids')
        ok = False
    lane = entry.get("lane")
    if not isinstance(lane, str) or LANE_RE.match(lane) is None:
        problems.append(f"{where}: {scenario_id} has malformed lane {lane!r} (expected L1..L9)")
        ok = False
    state = entry.get("state")
    if "state" in entry and state not in STATES:
        problems.append(f'{where}: {scenario_id} has unknown state {state!r} (expected "prefix", "planned" or no "state")')
        ok = False
    planned = state == "planned"
    # A planned scenario has no test yet: "test" and "case" are optional, and "" stands for no test.
    test = entry.get("test", "" if planned else None)
    if not (planned and "test" not in entry) and (not isinstance(test, str) or not test.strip()):
        problems.append(f'{where}: {scenario_id} needs a "test" name')
        ok = False
    case = entry.get("case")
    if case is not None and (not isinstance(case, str) or not case.strip()):
        problems.append(f'{where}: {scenario_id} has an empty or non-string "case"')
        ok = False
    if lane in CATCH2_LANES and case is None and not planned:
        problems.append(f'{where}: {scenario_id} is on lane {lane} and needs the Catch2 "case" title')
        ok = False
    not_applicable = entry.get("not_applicable", {})
    if not isinstance(not_applicable, dict) or not all(isinstance(reason, str) and reason.strip() for reason in not_applicable.values()):
        problems.append(f'{where}: {scenario_id} has a malformed "not_applicable" (expected {{"<record lane>": "<reason>"}})')
        not_applicable = {}
        ok = False
    if not_applicable and state is not None:
        problems.append(f'{where}: {scenario_id} is {state} and cannot declare "not_applicable" lanes')
        ok = False
    for record_lane in not_applicable:
        if isinstance(lane, str) and not record_lane.startswith(lane + "-"):
            problems.append(f'{where}: {scenario_id} names {record_lane!r} in "not_applicable", which is not a record lane of {lane} (expected {lane}-<name>)')
            ok = False
    lane_kind = entry.get("lane_kind")
    if "lane_kind" in entry and lane_kind not in LANE_KINDS:
        problems.append(f'{where}: {scenario_id} has unknown lane_kind {lane_kind!r} (expected "milestone" or no "lane_kind")')
        ok = False
    elif lane_kind is not None and lane not in MILESTONE_LANES:
        problems.append(f'{where}: {scenario_id} has lane_kind {lane_kind!r} but lane {lane}; only {" and ".join(MILESTONE_LANES)} run at milestone gates')
        ok = False
    elif lane in MILESTONE_LANES and not planned and lane_kind is None:
        problems.append(f'{where}: {scenario_id} is on lane {lane}, which runs at milestone gates: it needs "lane_kind": "milestone"')
        ok = False
    if not ok:
        return None
    return Scenario(scenario_id, polarity, tuple(rows), lane, test, case, where, state, tuple(sorted(not_applicable.items())), lane_kind)


# --------------------------------------------------------------------------- C++ test scan


def blank_comments(text: str) -> str:
    """Replace C++ comments with spaces (newlines kept) without touching string literals."""
    out: List[str] = []
    i = 0
    length = len(text)
    while i < length:
        ch = text[i]
        if ch == "/" and i + 1 < length and text[i + 1] == "/":
            end = text.find("\n", i)
            end = length if end < 0 else end
            out.append(" " * (end - i))
            i = end
        elif ch == "/" and i + 1 < length and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            end = length if end < 0 else end + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:end]))
            i = end
        elif ch == "R" and i + 1 < length and text[i + 1] == '"' and not _ident_char_before(text, i):
            end = _raw_string_end(text, i + 1)
            out.append(text[i:end])
            i = end
        elif ch in "\"'":
            end = _quoted_end(text, i)
            out.append(text[i:end])
            i = end
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def _ident_char_before(text: str, index: int) -> bool:
    return index > 0 and (text[index - 1].isalnum() or text[index - 1] == "_")


def _quoted_end(text: str, start: int) -> int:
    quote = text[start]
    i = start + 1
    while i < len(text):
        if text[i] == "\\":
            i += 2
            continue
        if text[i] == quote or text[i] == "\n":
            return i + 1
        i += 1
    return len(text)


def _raw_string_end(text: str, quote_index: int) -> int:
    paren = text.find("(", quote_index)
    if paren < 0:
        return len(text)
    delimiter = text[quote_index + 1 : paren]
    end = text.find(")" + delimiter + '"', paren)
    return len(text) if end < 0 else end + len(delimiter) + 2


def _unescape(body: str) -> str:
    out: List[str] = []
    i = 0
    while i < len(body):
        if body[i] == "\\" and i + 1 < len(body):
            out.append(ESCAPES.get(body[i + 1], body[i : i + 2]))
            i += 2
        else:
            out.append(body[i])
            i += 1
    return "".join(out)


def _split_arguments(text: str, open_paren: int) -> Optional[List[str]]:
    """Top-level macro arguments starting after `open_paren`; None if unbalanced."""
    args: List[str] = []
    depth = 0
    current: List[str] = []
    i = open_paren + 1
    while i < len(text):
        ch = text[i]
        if ch == "R" and i + 1 < len(text) and text[i + 1] == '"' and not _ident_char_before(text, i):
            end = _raw_string_end(text, i + 1)
            current.append(text[i:end])
            i = end
            continue
        if ch in "\"'":
            end = _quoted_end(text, i)
            current.append(text[i:end])
            i = end
            continue
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                args.append("".join(current).strip())
                return args
            depth -= 1
        elif ch == "," and depth == 0:
            args.append("".join(current).strip())
            current = []
            i += 1
            continue
        current.append(ch)
        i += 1
    return None


STRING_PIECE_RE = re.compile(r'\s*(?:(?:u8|u|U|L)?"((?:[^"\\\n]|\\.)*)"|(?:u8|u|U|L)?R"([^(\s]*)\((.*?)\)\2")', re.S)


def string_value(argument: str) -> Optional[str]:
    """Value of an argument made only of (adjacent) string literals, else None."""
    pos = 0
    pieces: List[str] = []
    while pos < len(argument):
        match = STRING_PIECE_RE.match(argument, pos)
        if match is None:
            return None
        pieces.append(_unescape(match.group(1)) if match.group(1) is not None else match.group(3))
        pos = match.end()
        while pos < len(argument) and argument[pos].isspace():
            pos += 1
    return "".join(pieces) if pieces else None


def parse_test_cases(text: str, path: str) -> List[TestCase]:
    code = blank_comments(text)
    cases: List[TestCase] = []
    for match in CASE_MACRO_RE.finditer(code):
        if _ident_char_before(code, match.start()):
            continue
        args = _split_arguments(code, match.end() - 1)
        if args is None:
            continue
        strings = [value for value in (string_value(arg) for arg in args) if value is not None]
        if not strings:
            continue
        title = strings[0]
        if CASE_MACROS[match.group(1)] == "scenario":
            title = "Scenario: " + title
        tags = tuple(re.findall(r"\[([^\]]*)\]", strings[1])) if len(strings) > 1 else ()
        line = code.count("\n", 0, match.start()) + 1
        cases.append(TestCase(title, tags, path, line))
    return cases


def scan_tests(root: Path) -> TestIndex:
    tests_dir = root / "tests"
    cases: List[TestCase] = []
    tag_locations: Dict[str, List[Tuple[str, int]]] = {}
    ctest_tokens: Set[str] = set()
    if tests_dir.is_dir():
        for path in sorted(tests_dir.rglob("*.cpp")):
            rel = path.relative_to(root).as_posix()
            text = path.read_text(encoding="utf-8", errors="replace")
            cases.extend(parse_test_cases(text, rel))
            code = blank_comments(text)
            for match in TAG_CANDIDATE_RE.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                tag_locations.setdefault(match.group(1), []).append((rel, line))
        cmake_files = list(tests_dir.rglob("CMakeLists.txt")) + list(tests_dir.rglob("*.cmake"))
        for path in cmake_files:
            ctest_tokens.update(re.findall(r"[A-Za-z0-9_.+-]+", path.read_text(encoding="utf-8", errors="replace")))
    return TestIndex(tuple(cases), tag_locations, ctest_tokens)


# --------------------------------------------------------------------------- checks


def check_registry(scenarios: List[Scenario], rows: Dict[str, Row], index: TestIndex) -> List[str]:
    problems: List[str] = []
    seen: Dict[str, Scenario] = {}
    for scenario in scenarios:
        first = seen.get(scenario.id)
        if first is not None:
            problems.append(f"{scenario.source}: duplicate scenario id {scenario.id} (first in {first.source})")
            continue
        seen[scenario.id] = scenario
    known_packages = {row.package for row in rows.values()}
    cases_by_tag: Dict[str, List[TestCase]] = {}
    for case in index.cases:
        for tag in case.tags:
            cases_by_tag.setdefault(tag, []).append(case)

    for scenario in seen.values():
        package = scenario.id.split("-", 1)[0]
        if rows and package not in known_packages:
            problems.append(f"{scenario.source}: {scenario.id} belongs to unknown package {package}")
        for row in scenario.rows:
            if row not in rows:
                problems.append(f"{scenario.source}: {scenario.id} names unknown requirement row {row!r}")
        tagged = cases_by_tag.get(scenario.id, [])
        if scenario.state == "planned":
            raw = index.tag_locations.get(scenario.id)
            if raw:
                where = ", ".join(f"{path}:{line}" for path, line in raw)
                problems.append(f"{scenario.id}: tag [{scenario.id}] is in tests ({where}); remove state planned once the test exists")
            continue
        if scenario.lane not in CATCH2_LANES:
            # A scenario of another lane may still be a Catch2 case (the sanitizer lanes run the same suites):
            # when its tag is on one case, the registry title and the [cm-prefix] rule hold for it too.
            if len(tagged) == 1:
                if scenario.case is not None and tagged[0].title != scenario.case:
                    case = tagged[0]
                    problems.append(
                        f"{scenario.id}: registry case {scenario.case!r} differs from the tagged test case {case.title!r} ({case.path}:{case.line})"
                    )
                problems.extend(prefix_tag_problems(scenario, tagged[0]))
            continue
        if not tagged:
            raw = index.tag_locations.get(scenario.id)
            if raw:
                where = ", ".join(f"{path}:{line}" for path, line in raw)
                problems.append(f"{scenario.id}: tag [{scenario.id}] is not on a Catch2 test case declaration ({where})")
            else:
                problems.append(f"{scenario.id}: no Catch2 test case in tests/**/*.cpp carries the tag [{scenario.id}]")
        elif len(tagged) > 1:
            where = ", ".join(f"{case.path}:{case.line}" for case in tagged)
            problems.append(f"{scenario.id}: tag [{scenario.id}] is on {len(tagged)} test cases ({where}); a scenario binds one case")
        else:
            if tagged[0].title != scenario.case:
                case = tagged[0]
                problems.append(
                    f"{scenario.id}: registry case {scenario.case!r} differs from the tagged test case {case.title!r} ({case.path}:{case.line})"
                )
            problems.extend(prefix_tag_problems(scenario, tagged[0]))
        if scenario.test not in index.ctest_tokens:
            problems.append(f"{scenario.id}: CTest name {scenario.test!r} is not declared in any tests/**/CMakeLists.txt")

    for case in index.cases:
        if PREFIX_TAG in case.tags and not any(TAG_CANDIDATE_RE.fullmatch(f"[{tag}]") for tag in case.tags):
            problems.append(f"test case {case.title!r} ({case.path}:{case.line}) carries [{PREFIX_TAG}] but no scenario id tag")

    for tag in sorted(index.tag_locations):
        if tag in seen:
            continue
        where = ", ".join(f"{path}:{line}" for path, line in index.tag_locations[tag])
        if SCENARIO_ID_RE.match(tag) is None:
            problems.append(f"malformed scenario tag [{tag}] in tests ({where})")
        else:
            problems.append(f"orphan tag [{tag}] in tests ({where}) has no registry entry")

    covered: Dict[str, Set[str]] = {}
    pending: Dict[str, Set[str]] = {}
    for scenario in seen.values():
        for row in scenario.rows:
            (covered if scenario.state is None else pending).setdefault(row, set()).add(scenario.polarity)
    for row in sorted(rows.values()):
        if not row.required:
            continue
        have = covered.get(row.id, set())
        waiting = pending.get(row.id, set())
        if row.polarity == "both" and "positive" not in have:
            problems.append(f"required row {row.id} has no positive scenario" + _pending_note("positive", waiting))
        if "negative" not in have:
            problems.append(f"required row {row.id} has no negative scenario" + _pending_note("negative", waiting))
    return problems


def _pending_note(polarity: str, waiting: Set[str]) -> str:
    return f" (its {polarity} scenarios are prefix or planned, which do not count)" if polarity in waiting else ""


def prefix_tag_problems(scenario: Scenario, case: TestCase) -> List[str]:
    """[cm-prefix] is on the bound test case exactly when the scenario's state is prefix."""
    has_tag = PREFIX_TAG in case.tags
    if scenario.state == "prefix" and not has_tag:
        return [f"{scenario.id}: state prefix needs the tag [{PREFIX_TAG}] on its test case ({case.path}:{case.line})"]
    if scenario.state is None and has_tag:
        return [f"{scenario.id}: test case carries [{PREFIX_TAG}] but the scenario has no state prefix ({case.path}:{case.line})"]
    return []


def lane_matches(record_lane: str, scenario_lane: str) -> bool:
    return record_lane == scenario_lane or record_lane.startswith(scenario_lane + "-")


def load_evidence(evidence_dir: Path, commit: str, problems: List[str], root: Optional[Path] = None) -> List[Tuple[str, dict]]:
    records: List[Tuple[str, dict]] = []
    if not evidence_dir.is_dir():
        problems.append(f"{display_path(evidence_dir, root)}: evidence directory does not exist")
        return records
    for path in sorted(evidence_dir.rglob("*.json")):
        label = display_path(path, root)
        data = load_json(path, problems, label)
        if data is None:
            continue
        if not isinstance(data, dict) or not isinstance(data.get("scenarios"), list):
            problems.append(f'{label}: not an evidence record (needs "commit", "lane", "scenarios")')
            continue
        record_commit = data.get("commit")
        if not isinstance(record_commit, str) or COMMIT_RE.match(record_commit) is None:
            problems.append(f"{label}: malformed commit {record_commit!r}")
            continue
        if not isinstance(data.get("lane"), str):
            problems.append(f'{label}: missing "lane"')
            continue
        if record_commit == commit:
            records.append((label, data))
    if not records:
        problems.append(f"{display_path(evidence_dir, root)}: no evidence record for commit {commit}")
    return records


def check_evidence(
    scenarios: Iterable[Scenario],
    records: List[Tuple[str, dict]],
    commit: str,
    require_prefix_evidence: bool = False,
    notices: Optional[List[str]] = None,
) -> List[str]:
    """The problems of the records of one commit; milestone lanes without a record go to notices."""
    problems: List[str] = []
    registry = {scenario.id: scenario for scenario in scenarios}
    passes: Set[str] = set()
    prefix_failures: Set[str] = set()
    for label, record in records:
        lane = record["lane"]
        for index, entry in enumerate(record["scenarios"]):
            if not isinstance(entry, dict) or not isinstance(entry.get("id"), str):
                problems.append(f"{label}: scenarios[{index}] is malformed")
                continue
            scenario = registry.get(entry["id"])
            if scenario is None:
                problems.append(f"{label}: scenario {entry['id']} is not in the registry")
                continue
            result = entry.get("result")
            if scenario.state == "planned":
                problems.append(f"{label}: {scenario.id} is planned and has no test, but the record reports {result!r}")
                continue
            if not lane_matches(lane, scenario.lane):
                problems.append(f"{label}: {scenario.id} belongs to lane {scenario.lane}, record lane is {lane}")
                continue
            if scenario.state == "prefix":
                if result == "pass":
                    problems.append(
                        f"{label}: {scenario.id} passes before its fix: drop state prefix and the {PREFIX_TAG} tag, "
                        "or the test does not reach the defect"
                    )
                elif result in PREFIX_FAILURE_RESULTS:
                    prefix_failures.add(scenario.id)
                continue
            declared_not_applicable = any(record_lane == lane for record_lane, _ in scenario.not_applicable)
            if result == "pass":
                passes.add(scenario.id)
                if declared_not_applicable:
                    problems.append(f'{label}: {scenario.id} passes on lane {lane}, which its "not_applicable" names: drop the declaration')
            elif not (declared_not_applicable and result == "skipped"):
                problems.append(f"{label}: {scenario.id} result is {result!r} for commit {commit}")
    record_lanes = {record["lane"] for _, record in records}
    not_run: Dict[str, List[str]] = {}
    for scenario_id in sorted(registry):
        scenario = registry[scenario_id]
        if scenario.state is None and scenario_id not in passes:
            if scenario.lane_kind == "milestone" and not any(lane_matches(lane, scenario.lane) for lane in record_lanes):
                not_run.setdefault(scenario.lane, []).append(scenario_id)
            else:
                problems.append(f"{scenario_id}: no pass result in the evidence for commit {commit}")
        elif scenario.state == "prefix" and require_prefix_evidence and scenario_id not in prefix_failures:
            problems.append(f"{scenario_id}: state prefix has no fail, crash or timeout result in the evidence for commit {commit}")
    if notices is not None:
        for lane, ids in sorted(not_run.items()):
            notices.append(f"lane {lane} runs at milestone gates and has no record for commit {commit}: {', '.join(ids)} not verified (not run, neither a pass nor a failure)")
    return problems


def run(
    root: Path,
    evidence: Optional[Path] = None,
    commit: Optional[str] = None,
    require_prefix_evidence: bool = False,
    notices: Optional[List[str]] = None,
) -> List[str]:
    root = root.resolve()
    problems: List[str] = []
    rows = load_rows(root / "tests" / "extensions" / "rows.json", problems, root)
    scenarios = load_registry(root / "tests" / "extensions" / "registry", problems, root)
    problems.extend(check_registry(scenarios, rows, scan_tests(root)))
    if evidence is not None:
        if commit is None or COMMIT_RE.match(commit) is None:
            problems.append(f"--commit must be a full 40-character lowercase commit SHA, got {commit!r}")
        else:
            records = load_evidence(evidence, commit, problems, root)
            problems.extend(check_evidence(scenarios, records, commit, require_prefix_evidence, notices))
    return problems


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Check the extension scenario registry against tests and evidence.")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent.parent, help="repository root")
    parser.add_argument("--evidence", type=Path, help="directory of evidence records (*.json, searched recursively)")
    parser.add_argument("--commit", help="commit under review (required with --evidence)")
    parser.add_argument(
        "--require-prefix-evidence",
        action="store_true",
        help='every prefix scenario needs a "fail", "crash" or "timeout" result for the commit',
    )
    args = parser.parse_args(argv)
    if args.commit is not None and args.evidence is None:
        parser.error("--commit needs --evidence")
    if args.require_prefix_evidence and args.evidence is None:
        parser.error("--require-prefix-evidence needs --evidence")

    notices: List[str] = []
    problems = run(args.root.resolve(), args.evidence, args.commit, args.require_prefix_evidence, notices)
    for notice in notices:
        print(f"NOTICE: {notice}")
    if problems:
        for problem in problems:
            print(problem)
        return 1
    print("OK: extension scenario registry is consistent with tests" + (" and evidence" if args.evidence else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())

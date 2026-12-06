#!/usr/bin/env python3
"""
Concurrency policy check (plan .mydocs/plans/plan-concurrency-model.md, section 6.9 and Appendix B).

Scans every *.cpp and *.hpp under <root>/src/ for concurrency constructs and compares the
count per (file, pattern) with tools/checks/concurrency_allowlist.json. Comments, string and
character literals and #include header names are blanked before matching; line numbers stay
those of the source file.

Patterns (regular expressions, therefore heuristic; see PATTERNS for the exact expressions):
  thread              thread creation: std::thread, std::jthread, boost::thread and boost::thread_group objects (not
                      std::thread::id or other ::members), std::async( and an unqualified async(, pthread_create,
                      _beginthread, _beginthreadex, CreateThread
  detach              .detach() (a ->detach() call is not counted: today's two are methods of SDK classes, and a
                      thread that is detached through a pointer is already counted where it is created)
  thread_pool         thread_pool (boost::asio::thread_pool)
  mutex               std::mutex, recursive_mutex, shared_mutex, timed_mutex, recursive_timed_mutex,
                      shared_timed_mutex (every mention, including template arguments)
  condition_variable  std::condition_variable, std::condition_variable_any
  thread_local        thread_local
  thread_id           std::this_thread::get_id()
  future_wait         .get() / .wait() / .wait_for() / .wait_until() through . or -> on a name
                      containing "future"/"Future", also after a call, a subscript or a closing paren
  lock_ref_param      std::unique_lock<std::...mutex>& (not &&)
  manual_unlock       <name containing lock/Lock>.unlock() (also ->)
  this_capture        a lambda capture list that starts with [this or contains ", this"
  promise             std::promise< (information only, never enforced)

Allow-list: {"$comment": "...", "entries": [{"file": "src/x.cpp", "pattern": "mutex", "allowed": 2,
"justification": "...", "removed_by": "RTR"}]}, sorted by file then pattern, one entry per line.
An entry may carry "approved_by" (owner approval record for a new or raised entry).

Modes:
  (default)          check; exit 1 with one line per problem, followed by "file:line: pattern" for
                     every site of an offending (file, pattern)
  --against OLD      check, and also fail when an entry is new or raised against the allow-list OLD,
                     unless it carries an approved_by that OLD's entry did not carry
  --list             print every match as "file:line: pattern: <source line>"
  --json [PATH]      write the policy record (counts per pattern and file) to PATH or stdout
  --generate         rewrite the allow-list from the current tree, keeping existing metadata

Only the standard library is used: the lint job runs it on a bare Python image.
"""

import argparse
import json
import os
import re
import sys
from bisect import bisect_right
from pathlib import Path
from typing import Dict, List, NamedTuple, Optional, Pattern, Tuple

ALLOWLIST_REL = Path("tools") / "checks" / "concurrency_allowlist.json"
ALLOWLIST_COMMENT = (
    "Concurrency policy allow-list checked by tools/checks/check_concurrency_policy.py (plan section 6.9). "
    "One entry per (file, pattern); allowed is the exact match count. Lower or delete an entry in the commit that removes sites. "
    "A new or raised entry needs owner approval recorded in approved_by. Regenerate with --generate."
)
NEW_JUSTIFICATION = "baseline at T0"
ENTRY_KEYS = ("file", "pattern", "allowed", "justification", "removed_by", "approved_by")
REMOVED_BY_RE = re.compile(r"^(keep|[A-Z][A-Z0-9]{1,4})$")
SOURCE_SUFFIXES = (".cpp", ".hpp")

# First match wins; a path ending in "/" is a directory prefix, anything else an exact file.
REMOVED_BY_TABLE = (
    ("src/runtime/", "keep"),
    ("src/detail/async_scope.cpp", "keep"),
    ("src/detail/cancel_source.cpp", "keep"),
    ("src/jsonrpc/", "RTR"),
    ("src/client/stdio_client_transport.cpp", "STD"),
    ("src/client/", "CLI"),
    ("src/lifecycle/", "CLI"),
    ("src/transport/stdio.cpp", "STD"),
    ("src/transport/streamable_http_client_transport.cpp", "HCL"),
    ("src/transport/http/client.cpp", "HCL"),
    ("src/transport/http/http_client_runtime.cpp", "HCL"),
    ("src/transport/http/runtime.cpp", "HSV"),
    ("src/transport/http/", "HSV"),
    ("src/server/stdio_runner.cpp", "STD"),
    ("src/server/streamable_http_runner.cpp", "HSV"),
    ("src/server/combined_runner.cpp", "HSV"),
    ("src/server/", "SRV"),
    ("src/util/tasks.cpp", "SRV"),
    ("src/detail/inbound_loop.cpp", "STD"),
    ("src/auth/", "AUX"),
)
DEFAULT_REMOVED_BY = "AUX"


class PolicyPattern(NamedTuple):
    name: str
    regex: Pattern
    enforced: bool


_MUTEX = r"std\s*::\s*(?:recursive_timed_|shared_timed_|recursive_|shared_|timed_)?mutex\b"
_FUTURE_CALL_SUFFIX = r"(?:\s*(?:\((?:[^()]|\([^()]*\))*\)|\[[^\[\]]*\]))*\s*\)?"
PATTERNS = (
    PolicyPattern(
        "thread",
        re.compile(
            r"\b(?:std|boost)\s*::\s*j?thread(?:_group)?\b(?!\s*::)"
            r"|(?:\bstd\s*::\s*|(?<![\w.>:]))async\s*\("
            r"|\b(?:pthread_create|_beginthreadex|_beginthread|CreateThread)\b"
        ),
        True,
    ),
    PolicyPattern("detach", re.compile(r"\.\s*detach\s*\(\s*\)"), True),
    PolicyPattern("thread_pool", re.compile(r"\bthread_pool\b"), True),
    PolicyPattern("mutex", re.compile(r"\b" + _MUTEX), True),
    PolicyPattern("condition_variable", re.compile(r"\bstd\s*::\s*condition_variable(?:_any)?\b"), True),
    PolicyPattern("thread_local", re.compile(r"\bthread_local\b"), True),
    PolicyPattern("thread_id", re.compile(r"(?:\bstd\s*::\s*|(?<![\w:]))this_thread\s*::\s*get_id\s*\(\s*\)"), True),
    PolicyPattern(
        "future_wait",
        re.compile(r"\b\w*[Ff]uture\w*" + _FUTURE_CALL_SUFFIX + r"\s*(?:\.|->)\s*(?:get|wait|wait_for|wait_until)\s*\("),
        True,
    ),
    PolicyPattern("lock_ref_param", re.compile(r"\bstd\s*::\s*unique_lock\s*<\s*" + _MUTEX + r"\s*>\s*&(?!&)"), True),
    PolicyPattern("manual_unlock", re.compile(r"\b\w*[lL]ock\w*\s*(?:\.|->)\s*unlock\s*\(\s*\)"), True),
    PolicyPattern("this_capture", re.compile(r"\[\s*this\s*[,\]]|\[[^\[\]{};]*?,\s*this\s*[,\]]"), True),
    PolicyPattern("promise", re.compile(r"\bstd\s*::\s*promise\s*<"), False),
)
ENFORCED = tuple(pattern.name for pattern in PATTERNS if pattern.enforced)
INCLUDE_HEADER_RE = re.compile(r"^([ \t]*#[ \t]*include[ \t]*)(<[^>\n]*>)", re.M)
RAW_STRING_PREFIXES = {"R", "u8R", "uR", "UR", "LR"}


class Match(NamedTuple):
    file: str
    line: int
    pattern: str
    source: str


Key = Tuple[str, str]


# --------------------------------------------------------------------------- blanking


def _blank(segment: str) -> str:
    return "".join("\n" if ch == "\n" else " " for ch in segment)


def _token_before(text: str, index: int) -> str:
    start = index
    while start > 0 and (text[start - 1].isalnum() or text[start - 1] in "_'."):
        start -= 1
    return text[start:index]


def _line_comment_end(text: str, start: int) -> int:
    end = start
    while True:
        end = text.find("\n", end)
        if end < 0:
            return len(text)
        if text[end - 1] != "\\":
            return end
        end += 1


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


def blank_code(text: str) -> str:
    """Replace comments, string and character literals and #include header names with spaces.

    Newlines are kept, so offsets map to the same line numbers as in the source.
    """
    out: List[str] = []
    i = 0
    length = len(text)
    while i < length:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < length else ""
        if ch == "/" and nxt == "/":
            end = _line_comment_end(text, i)
        elif ch == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            end = length if end < 0 else end + 2
        elif ch == '"':
            word = _token_before(text, i)
            end = _raw_string_end(text, i) if word in RAW_STRING_PREFIXES else _quoted_end(text, i)
        elif ch == "'":
            word = _token_before(text, i)
            if word[:1].isdigit():  # digit separator: 1'000'000
                out.append(ch)
                i += 1
                continue
            end = _quoted_end(text, i)
        else:
            out.append(ch)
            i += 1
            continue
        out.append(_blank(text[i:end]))
        i = end
    return INCLUDE_HEADER_RE.sub(lambda m: m.group(1) + _blank(m.group(2)), "".join(out))


# --------------------------------------------------------------------------- scanning


def source_files(root: Path) -> List[Path]:
    src = root / "src"
    found: List[Path] = []
    for directory, subdirs, names in os.walk(src):
        subdirs.sort()
        for name in sorted(names):
            if name.endswith(SOURCE_SUFFIXES):
                found.append(Path(directory) / name)
    return sorted(found, key=lambda path: path.relative_to(root).as_posix())


def scan_text(text: str, rel: str) -> List[Match]:
    code = blank_code(text)
    line_starts = [0] + [m.end() for m in re.finditer("\n", code)]
    lines = text.split("\n")
    matches: List[Match] = []
    for pattern in PATTERNS:
        for found in pattern.regex.finditer(code):
            line = bisect_right(line_starts, found.start())
            matches.append(Match(rel, line, pattern.name, lines[line - 1].strip()))
    return sorted(matches, key=lambda m: (m.line, m.pattern))


def scan(root: Path) -> List[Match]:
    matches: List[Match] = []
    for path in source_files(root):
        rel = path.relative_to(root).as_posix()
        matches.extend(scan_text(path.read_text(encoding="utf-8", errors="replace"), rel))
    return sorted(matches, key=lambda m: (m.file, m.line, m.pattern))


def enforced_sites(matches: List[Match]) -> Dict[Key, List[Match]]:
    sites: Dict[Key, List[Match]] = {}
    for match in matches:
        if match.pattern in ENFORCED:
            sites.setdefault((match.file, match.pattern), []).append(match)
    return sites


# --------------------------------------------------------------------------- allow-list


def display_path(path: Path, root: Path) -> str:
    try:
        return path.resolve().relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()


def _valid_source_path(value: object) -> bool:
    if not isinstance(value, str) or not value.startswith("src/") or not value.endswith(SOURCE_SUFFIXES) or "\\" in value:
        return False
    return all(part not in ("", ".", "..") for part in value.split("/"))


def _nonempty_string(value: object) -> bool:
    return isinstance(value, str) and value.strip() != ""


def load_allowlist(path: Path, label: str, problems: List[str], strict: bool = True) -> Optional[Dict[Key, dict]]:
    """Entries keyed by (file, pattern), or None when the file cannot be used at all.

    strict=False accepts any entry with a string file and pattern and an integer allowed
    (used for an older allow-list and for --generate, which repairs order and metadata).
    """
    if not path.is_file():
        problems.append(f"{label}: allow-list does not exist (create it with --generate)")
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        problems.append(f"{label}: cannot read allow-list: {error}")
        return None
    if not isinstance(data, dict) or not isinstance(data.get("entries"), list):
        problems.append(f'{label}: malformed allow-list: expected an object with an "entries" list')
        return None
    if strict:
        unknown = sorted(set(data) - {"$comment", "entries"})
        if unknown:
            problems.append(f"{label}: malformed allow-list: unknown top-level keys {unknown}")
        if "$comment" in data and not isinstance(data["$comment"], str):
            problems.append(f'{label}: malformed allow-list: "$comment" must be a string')

    entries: Dict[Key, dict] = {}
    order: List[Key] = []
    for index, entry in enumerate(data["entries"], start=1):
        where = f"{label}: entry {index}"
        if not isinstance(entry, dict):
            problems.append(f"{where}: malformed entry: expected an object")
            continue
        allowed = entry.get("allowed")
        if not isinstance(entry.get("file"), str) or not isinstance(entry.get("pattern"), str):
            problems.append(f'{where}: malformed entry: "file" and "pattern" must be strings')
            continue
        if not isinstance(allowed, int) or isinstance(allowed, bool) or allowed < 0:
            problems.append(f'{where}: malformed entry: "allowed" must be a non-negative integer')
            continue
        key = (entry["file"], entry["pattern"])
        where = f"{label}: entry {index} ({key[0]}: {key[1]})"
        if strict:
            errors = []
            unknown = sorted(set(entry) - set(ENTRY_KEYS))
            if unknown:
                errors.append(f"unknown keys {unknown}")
            if not _valid_source_path(entry["file"]):
                errors.append('"file" must be a relative src/... path to a .cpp or .hpp file')
            if entry["pattern"] not in ENFORCED:
                errors.append(f'"pattern" must be one of {", ".join(ENFORCED)}')
            if not _nonempty_string(entry.get("justification")):
                errors.append('"justification" must be a non-empty string')
            if not isinstance(entry.get("removed_by"), str) or REMOVED_BY_RE.match(entry["removed_by"]) is None:
                errors.append('"removed_by" must be "keep" or a package name such as "RTR"')
            if "approved_by" in entry and not _nonempty_string(entry["approved_by"]):
                errors.append('"approved_by" must be a non-empty string when present')
            if errors:
                problems.append(f"{where}: malformed entry: " + "; ".join(errors))
                continue
        if key in entries:
            problems.append(f"{where}: duplicate entry")
            continue
        entries[key] = entry
        order.append(key)
    if strict and order != sorted(order):
        problems.append(f"{label}: entries are not sorted by file then pattern (rewrite with --generate)")
    return entries


def removed_by_for(file: str) -> str:
    for prefix, package in REMOVED_BY_TABLE:
        if (prefix.endswith("/") and file.startswith(prefix)) or file == prefix:
            return package
    return DEFAULT_REMOVED_BY


def generate_entries(matches: List[Match], existing: Dict[Key, dict]) -> List[dict]:
    entries: List[dict] = []
    for key, sites in sorted(enforced_sites(matches).items()):
        old = existing.get(key, {})
        entry = {
            "file": key[0],
            "pattern": key[1],
            "allowed": len(sites),
            "justification": old["justification"] if _nonempty_string(old.get("justification")) else NEW_JUSTIFICATION,
            "removed_by": old["removed_by"] if _nonempty_string(old.get("removed_by")) else removed_by_for(key[0]),
        }
        if _nonempty_string(old.get("approved_by")):
            entry["approved_by"] = old["approved_by"]
        entries.append(entry)
    return entries


def render_allowlist(entries: List[dict]) -> str:
    lines = ["{", f'  "$comment": {json.dumps(ALLOWLIST_COMMENT)},', '  "entries": [']
    for index, entry in enumerate(entries):
        lines.append("    " + json.dumps(entry, ensure_ascii=False) + ("," if index + 1 < len(entries) else ""))
    lines.extend(["  ]", "}"])
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------- checks


def compare(root: Path, sites: Dict[Key, List[Match]], entries: Dict[Key, dict]) -> List[str]:
    out: List[str] = []
    for key in sorted(set(sites) | set(entries)):
        file, pattern = key
        found = sites.get(key, [])
        count = len(found)
        entry = entries.get(key)
        problems: List[str] = []
        if entry is None:
            problems.append(f"{file}: {pattern}: {count} matches and no allow-list entry (adding an entry needs owner approval)")
        else:
            allowed = entry["allowed"]
            if allowed == 0:
                problems.append(f"{file}: {pattern}: allowed is 0: delete the entry instead")
                if count > 0:
                    problems.append(f"{file}: {pattern}: {count} matches, allowed 0 (raising an entry needs owner approval)")
            elif not (root / file).is_file():
                problems.append(f"{file}: {pattern}: allowed {allowed} but the file does not exist: delete the entry in the same commit")
            elif count > allowed:
                problems.append(f"{file}: {pattern}: {count} matches, allowed {allowed} (raising an entry needs owner approval)")
            elif count < allowed:
                fix = "delete the entry" if count == 0 else f"lower the entry to {count}"
                problems.append(f"{file}: {pattern}: {count} matches, allowed {allowed}: {fix} in the same commit")
        if problems:
            out.extend(problems)
            out.extend(f"{site.file}:{site.line}: {site.pattern}" for site in found)
    return out


def compare_against(entries: Dict[Key, dict], old: Dict[Key, dict], old_label: str) -> List[str]:
    problems: List[str] = []
    for key in sorted(entries):
        entry = entries[key]
        before = old.get(key)
        approval = entry.get("approved_by")
        if before is None:
            if not _nonempty_string(approval):
                problems.append(f'{key[0]}: {key[1]}: entry is new against {old_label} and has no "approved_by" owner approval')
        elif entry["allowed"] > before["allowed"]:
            if not _nonempty_string(approval):
                problems.append(
                    f'{key[0]}: {key[1]}: allowed raised from {before["allowed"]} to {entry["allowed"]} against {old_label} '
                    'without "approved_by" owner approval'
                )
            elif approval == before.get("approved_by"):
                problems.append(
                    f'{key[0]}: {key[1]}: allowed raised from {before["allowed"]} to {entry["allowed"]} against {old_label} '
                    'but "approved_by" is unchanged: record the approval of this raise'
                )
    return problems


def run_check(root: Path, allowlist: Path, against: Optional[Path] = None) -> Tuple[List[str], List[Match], Dict[Key, dict]]:
    root = root.resolve()
    problems: List[str] = []
    if not (root / "src").is_dir():
        return [f"{root.as_posix()}: no src/ directory to scan"], [], {}
    matches = scan(root)
    entries = load_allowlist(allowlist, display_path(allowlist, root), problems)
    if entries is None:
        return problems, matches, {}
    problems.extend(compare(root, enforced_sites(matches), entries))
    if against is not None:
        old_label = display_path(against, root)
        old = load_allowlist(against, old_label, problems, strict=False)
        if old is not None:
            problems.extend(compare_against(entries, old, old_label))
    return problems, matches, entries


def policy_record(matches: List[Match]) -> dict:
    patterns: Dict[str, dict] = {}
    for pattern in PATTERNS:
        files: Dict[str, int] = {}
        for match in matches:
            if match.pattern == pattern.name:
                files[match.file] = files.get(match.file, 0) + 1
        patterns[pattern.name] = {"total": sum(files.values()), "enforced": pattern.enforced, "files": dict(sorted(files.items()))}
    total_enforced = sum(record["total"] for record in patterns.values() if record["enforced"])
    return {"patterns": patterns, "total_enforced": total_enforced}


def format_record(record: dict) -> str:
    return json.dumps(record, indent=2, sort_keys=True) + "\n"


# --------------------------------------------------------------------------- command line


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Check src/ against the concurrency policy allow-list (plan section 6.9).")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent.parent, help="repository root")
    parser.add_argument("--allowlist", type=Path, help=f"allow-list (default: <root>/{ALLOWLIST_REL.as_posix()})")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true", help="print every match as file:line: pattern: source line")
    mode.add_argument("--json", nargs="?", const="-", metavar="PATH", help="write the policy record to PATH (default: stdout)")
    mode.add_argument("--generate", action="store_true", help="rewrite the allow-list from the current tree")
    parser.add_argument("--against", type=Path, metavar="OLD_ALLOWLIST", help="also fail on entries new or raised against OLD_ALLOWLIST")
    args = parser.parse_args(argv)
    if args.against is not None and (args.list or args.json is not None or args.generate):
        parser.error("--against works only in check mode")

    root = args.root.resolve()
    allowlist = args.allowlist if args.allowlist is not None else root / ALLOWLIST_REL

    if args.list or args.json is not None or args.generate:
        if not (root / "src").is_dir():
            print(f"{root.as_posix()}: no src/ directory to scan")
            return 1
        matches = scan(root)
        if args.list:
            for match in matches:
                print(f"{match.file}:{match.line}: {match.pattern}: {match.source}")
            return 0
        if args.json is not None:
            text = format_record(policy_record(matches))
            if args.json == "-":
                sys.stdout.write(text)
            else:
                Path(args.json).write_text(text, encoding="utf-8")
            return 0
        problems: List[str] = []
        existing: Dict[Key, dict] = {}
        if allowlist.exists():
            loaded = load_allowlist(allowlist, display_path(allowlist, root), problems, strict=False)
            if loaded is None or problems:
                for problem in problems:
                    print(problem)
                return 1
            existing = loaded
        entries = generate_entries(matches, existing)
        allowlist.parent.mkdir(parents=True, exist_ok=True)
        allowlist.write_text(render_allowlist(entries), encoding="utf-8")
        print(f"wrote {len(entries)} entries to {display_path(allowlist, root)}")
        return 0

    problems, matches, entries = run_check(root, allowlist, args.against)
    if problems:
        for problem in problems:
            print(problem)
        return 1
    total = sum(1 for match in matches if match.pattern in ENFORCED)
    print(f"OK: concurrency policy: {total} enforced matches agree with {len(entries)} allow-list entries")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Reduces a case of mcp_sdk_schema_fuzz that crashes to a small one that still crashes.

usage: schema_fuzz_minimize.py <mcp_sdk_schema_fuzz> <case.json> <out.json>

Greedy structural reduction: removes or replaces one value at a time (by {}, true or 1)
and keeps the change while `mcp_sdk_schema_fuzz replay` still ends with a signal, a
sanitizer report (exit status 1) or a hang (60 s).
"""

import copy
import json
import os
import subprocess
import sys
import tempfile


def main() -> None:
    binary, path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    with open(path, encoding="utf-8") as source:
        case = json.load(source)
    handle, scratch = tempfile.mkstemp(suffix=".json")
    os.close(handle)

    def crashes(candidate) -> bool:
        with open(scratch, "w", encoding="utf-8") as target:
            json.dump(candidate, target)
        try:
            status = subprocess.run([binary, "replay", scratch], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60, check=False).returncode
        except subprocess.TimeoutExpired:
            return True
        return status < 0 or status == 1 or status >= 128

    if not crashes(case):
        sys.exit("the case does not crash")

    def paths(value, prefix=()):
        yield prefix
        if isinstance(value, dict):
            for key in list(value.keys()):
                yield from paths(value[key], prefix + (key,))
        elif isinstance(value, list):
            for index in range(len(value)):
                yield from paths(value[index], prefix + (index,))

    def get(value, location):
        for step in location:
            value = value[step]
        return value

    def removed(value, location):
        result = copy.deepcopy(value)
        del get(result, location[:-1])[location[-1]]
        return result

    def replaced(value, location, replacement):
        result = copy.deepcopy(value)
        get(result, location[:-1])[location[-1]] = replacement
        return result

    changed = True
    while changed:
        changed = False
        for top in ("external", "schema", "instance"):
            if top not in case:
                continue
            for location in sorted(paths(case[top], (top,)), key=len):
                if len(location) < 2:
                    continue
                try:
                    get(case, location)
                except (KeyError, IndexError, TypeError):
                    continue
                for candidate in (lambda: removed(case, location), lambda: replaced(case, location, {}), lambda: replaced(case, location, True), lambda: replaced(case, location, 1)):
                    try:
                        smaller = candidate()
                    except (KeyError, IndexError, TypeError):
                        continue
                    if smaller != case and len(json.dumps(smaller)) < len(json.dumps(case)) and crashes(smaller):
                        case = smaller
                        changed = True
                        break
        for instance in (1, {}, [], {"p": 1}, [1]):
            if case.get("instance") != instance:
                smaller = dict(case, instance=instance)
                if len(json.dumps(smaller)) <= len(json.dumps(case)) and crashes(smaller):
                    case = smaller
                    changed = True
        for key, simple in (("modern", False), ("rootUri", "")):
            if case.get(key) != simple:
                smaller = dict(case, **{key: simple})
                if crashes(smaller):
                    case = smaller
                    changed = True

    os.remove(scratch)
    with open(out_path, "w", encoding="utf-8") as target:
        json.dump(case, target)
    print(json.dumps({key: case[key] for key in case if key != "seed"}))


if __name__ == "__main__":
    main()

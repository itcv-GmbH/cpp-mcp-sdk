#!/usr/bin/env python3
"""MCP SDK per-mode code coverage: collect, report, gate.

Measures line coverage of the library sources (``src/`` + ``include/mcp/``)
per protocol mode (legacy / stateless, see the profiles file), merges
per-mode data, writes a machine-readable summary and a human-readable text
report, and optionally enforces a deterministic per-mode threshold.

Backends (selected automatically from the build directory unless
``--backend``):
    llvm  AppleClang / Clang -> -fprofile-instr-generate .profraw files:
          llvm-profdata merge, then ONE combined `llvm-cov export` over every
          test binary of the mode PLUS the mcp_sdk library objects (archive
          members or shared library), so source objects no test binary pulls
          remain in the denominator with zero counts. Per-file line coverage
          comes from llvm-cov's own merged summaries (gap/column aware).
          Data is isolated per mode through LLVM_PROFILE_FILE.
    lcov  GNU -> --coverage .gcda/.gcno files:
          once per run, before any test: wipe stale .gcda and capture
          `lcov --capture --initial` (all .gcno, zero counts - keeps
          never-executed objects in the denominator); per mode: wipe stale
          .gcda, run the mode's tests, capture, and merge the capture with
          the initial tracefile into the mode's trace. lcov 2.0 and newer
          capture with --parallel <available CPUs>. Every lcov step and every
          mode's test run prints its duration.

Determinism:
    * fresh coverage data per invocation - no reuse of stale artifacts;
    * sorted iteration and merging everywhere; no timestamps in outputs;
    * zero-test or zero-data modes are hard failures, never vacuous passes;
    * no blanket exclusions: every product file excluded from the gate must
      be listed in the exemption manifest (tools/coverage/coverage_exemptions.json).

Commands:
    report   collect per-mode coverage and write reports (never gates).
    gate     same pipeline, then fail (exit 1) when any mode is below the
             threshold or produced no coverage data.
    baseline same pipeline, then write coverage_baseline_<mode>.json files
             into the baseline directory (default: <repo>/tools/coverage/baseline).
    compare  same pipeline, then print per-module deltas against baselines.

Mode selection: every mode of the profiles file by default; one or more
``--mode <id>`` options restrict the run (and the gate) to those modes. Each
selected mode keeps its own threshold.

Exit codes: 0 on success, 1 on any technical failure or gate failure.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from fnmatch import fnmatch
from pathlib import Path

SCHEMA_VERSION = 1
PRODUCT_PREFIXES = ("src/", "include/mcp/")
NON_PRODUCT_RE = re.compile(r"(^|/)(vcpkg_installed|third_party|\.vcpkg|\.git|build)/")


class CoverageError(Exception):
    """Technical failure (not a threshold miss)."""


# --------------------------------------------------------------------------
# Pure helpers (kept importable and unit-testable)
# --------------------------------------------------------------------------

def normalize_rel(path, repo_root):
    """Forward-slash path relative to repo_root, or None when outside."""
    p = os.path.abspath(str(path))
    root = os.path.abspath(str(repo_root))
    try:
        rel = os.path.relpath(p, root)
    except ValueError:  # different drives on Windows
        return None
    if rel.startswith(".."):
        return None
    return rel.replace("\\", "/")


def is_product_rel(rel):
    """True for library source files (src/ and include/mcp/)."""
    if not rel:
        return False
    return rel.startswith(PRODUCT_PREFIXES)


def module_for_rel(rel):
    """Per-module grouping: first path component of src/ or include/mcp/.

    Files directly under src/ or include/mcp/ (export.hpp, errors.hpp, ...)
    are grouped as module "core".
    """
    parts = rel.split("/")
    if len(parts) >= 3 and parts[0] == "src":
        return parts[1]
    if rel.startswith("include/mcp/") and len(parts) >= 4:
        return parts[2]
    if rel.startswith("src/") or rel.startswith("include/mcp/"):
        return "core"
    return None


def compute_percent(covered, total):
    """Two-decimal percentage, None when total is zero."""
    if total <= 0:
        return None
    return round(covered * 10000.0 / total) / 100.0


# --- llvm-cov export parsing ---------------------------------------------

def llvm_segments_to_lines(segments):
    """Reduce llvm-cov export segments to (covered_lines, total_lines).

    Segments are [line, col, count, ...]; a region spans from its own start
    to the next segment start, so lines between consecutive segment starts
    inherit the earlier count. Used only by the per-binary fallback path
    (the primary path consumes llvm-cov's own merged per-file summaries).
    """
    covered = set()
    total = set()
    points = [(seg[0], seg[2]) for seg in segments
              if len(seg) >= 3 and seg[0] > 0 and seg[2] >= 0]
    if not points:
        return covered, total
    prev_line, prev_count = points[0]
    for line, count in points[1:]:
        if line < prev_line:
            continue
        for lineno in range(prev_line, line + 1):
            total.add(lineno)
            if prev_count > 0:
                covered.add(lineno)
        prev_line, prev_count = line, count
    total.add(prev_line)
    if prev_count > 0:
        covered.add(prev_line)
    return covered, total


def parse_llvm_export(export_obj):
    """Map filename -> (covered_SET, total_SET) from ONE per-binary export.

    Used only by the per-binary fallback path: segment-inferred line sets so
    merges across binaries stay type-correct (set unions). The primary path
    consumes llvm-cov's own merged summaries via parse_llvm_combined().
    """
    result = {}
    for data_set in export_obj.get("data", []):
        for file_obj in data_set.get("files", []):
            filename = file_obj.get("filename")
            if not filename:
                continue
            covered, total = llvm_segments_to_lines(file_obj.get("segments", []))
            prev = result.setdefault(filename, (set(), set()))
            result[filename] = (prev[0] | covered, prev[1] | total)
    return result


def merge_llvm_exports(per_binary_results):
    """Union (covered, total) LINE SETS per file across test binaries.

    Fallback path only: unions at line granularity so shared static-library
    code is not double-counted in the denominator.
    """
    merged = {}
    for result in per_binary_results:
        for filename, (covered, total) in result.items():
            prev = merged.setdefault(filename, (set(), set()))
            merged[filename] = (prev[0] | set(covered), prev[1] | set(total))
    return merged


def parse_llvm_combined(export_obj):
    """Map filename -> (covered_lines, total_lines) from ONE combined export.

    The combined export (all mode binaries + library objects in one
    llvm-cov invocation) is already merged by llvm-cov with correct
    gap/column semantics; its per-file summary is authoritative.
    """
    result = {}
    for data_set in export_obj.get("data", []):
        for file_obj in data_set.get("files", []):
            filename = file_obj.get("filename")
            if not filename:
                continue
            summary = file_obj.get("summary", {}).get("lines", {})
            total = summary.get("count")
            covered = summary.get("covered")
            if total is None or covered is None:
                continue
            result[filename] = (int(covered), int(total))
    return result


def parse_lcov_tracefile(text):
    """Map filename -> {line: count} from lcov .info text."""
    files = {}
    current = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("SF:"):
            current = line[3:]
            files.setdefault(current, {})
        elif line.startswith("DA:") and current is not None:
            try:
                lineno_str, count_str = line[3:].split(",", 1)
                files[current][int(lineno_str)] = int(count_str)
            except ValueError:
                continue
        elif line == "end_of_record":
            current = None
    return files


def lines_to_counts(line_counts):
    """{line: count} -> (covered_lines, total_lines)."""
    covered = sum(1 for count in line_counts.values() if count > 0)
    return covered, len(line_counts)


def mode_test_env(mode, extra_env):
    """Environment for one mode's test run: profile env + per-run extras.

    ``extra_env`` (e.g. LLVM_PROFILE_FILE) wins on key conflicts; the mode
    profile's env (e.g. MCP_SDK_PROTOCOL_MODE) is what makes the per-mode
    runs execute distinct protocol-era behavior.
    """
    env = dict(mode.get("env", {}))
    env.update(extra_env)
    return env


def select_modes(modes, wanted):
    """Profile modes restricted to the ids in ``wanted``, in profile order.

    ``wanted`` empty or None selects every mode. An id the profiles do not
    define is a technical failure: a typo must not gate nothing.
    """
    if not wanted:
        return list(modes)
    known = [mode.get("id") for mode in modes]
    unknown = sorted(set(wanted) - set(known))
    if unknown:
        raise CoverageError("unknown mode(s) %s; the profiles define: %s"
                            % (", ".join(unknown), ", ".join(str(mode_id) for mode_id in known)))
    return [mode for mode in modes if mode.get("id") in wanted]


def parse_lcov_version(text):
    """(major, minor) from `lcov --version` output, None when absent."""
    match = re.search(r"LCOV version (\d+)\.(\d+)", text or "")
    if not match:
        return None
    return int(match.group(1)), int(match.group(2))


def available_cpu_count():
    """CPUs this process may run on (its affinity mask where the OS has one)."""
    if hasattr(os, "sched_getaffinity"):
        return len(os.sched_getaffinity(0))
    return os.cpu_count() or 1


def load_json(path, what):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except OSError as exc:
        raise CoverageError("cannot read %s %s: %s" % (what, path, exc))
    except json.JSONDecodeError as exc:
        raise CoverageError("invalid JSON in %s %s: %s" % (what, path, exc))


def load_exemptions(path):
    """Load and validate the file-exemption manifest.

    Manifest entries apply at file level with a mandatory reason; they are
    removed from both numerator and denominator. No blanket exclusions are
    allowed: every excluded product file must be listed here.
    """
    if not path:
        return []
    manifest = load_json(path, "exemption manifest")
    if manifest.get("schema_version", 1) != SCHEMA_VERSION:
        raise CoverageError("unsupported exemption manifest schema in %s" % path)
    entries = []
    for entry in manifest.get("exempt_files", []):
        pattern = entry.get("path")
        reason = entry.get("reason")
        if not pattern or not reason:
            raise CoverageError("exemption entry must have 'path' and 'reason': %r" % entry)
        if not is_product_rel(pattern):
            raise CoverageError(
                "exemption path outside product scope: %r (must start with src/ or include/mcp/)"
                % pattern)
        entries.append((pattern, reason))
    return entries


def apply_exemptions(file_lines, exemptions, notes):
    """Split per-file (covered, total) counts into kept and exempted.

    file_lines: {rel_path: (covered:int, total:int)}
    """
    kept = {}
    exempted = []
    for rel_path, (covered, total) in sorted(file_lines.items()):
        reason = None
        for pattern, entry_reason in exemptions:
            if fnmatch(rel_path, pattern):
                reason = entry_reason
                break
        if reason is None:
            kept[rel_path] = (covered, total)
        else:
            exempted.append({"path": rel_path, "reason": reason})
    for pattern, _ in exemptions:
        if not any(fnmatch(rel_path, pattern) for rel_path in file_lines):
            notes.append("exemption pattern matched no measured file: %s" % pattern)
    return kept, exempted


def compute_mode_metrics(file_lines, exemptions):
    """Full per-mode metrics: overall, per-module, per-file, exempted list."""
    notes = []
    kept, exempted = apply_exemptions(file_lines, exemptions, notes)
    modules = {}
    overall_total = 0
    overall_covered = 0
    files = {}
    for rel_path, (covered, total) in sorted(kept.items()):
        files[rel_path] = {
            "covered_lines": covered,
            "total_lines": total,
            "percent": compute_percent(covered, total),
        }
        module = module_for_rel(rel_path) or "unknown"
        acc = modules.setdefault(module, {"total_lines": 0, "covered_lines": 0})
        acc["total_lines"] += total
        acc["covered_lines"] += covered
        overall_total += total
        overall_covered += covered
    return {
        "overall": {
            "total_lines": overall_total,
            "covered_lines": overall_covered,
            "percent": compute_percent(overall_covered, overall_total),
        },
        "modules": {
            module: {
                "total_lines": acc["total_lines"],
                "covered_lines": acc["covered_lines"],
                "percent": compute_percent(acc["covered_lines"], acc["total_lines"]),
            }
            for module, acc in sorted(modules.items())
        },
        "files": files,
        "exempted_files": exempted,
        "notes": notes,
    }


def gate_decision(metrics_by_mode, threshold, mode_thresholds=None):
    """Per-mode gate; a mode without coverage data fails (never vacuum-passes).

    `mode_thresholds` optionally overrides `threshold` per mode id (values are
    validated 0-100 numbers). It is sourced from the profiles file's per-mode
    `threshold_percent` key; the numeric `threshold` remains the default for
    modes that do not override it.
    """
    failures = []
    mode_results = {}
    for mode_id, metrics in sorted(metrics_by_mode.items()):
        mode_threshold = (mode_thresholds or {}).get(mode_id, threshold)
        if not isinstance(mode_threshold, (int, float)) or not 0 <= mode_threshold <= 100:
            raise CoverageError("per-mode threshold for %r must be in [0, 100], got %r"
                                % (mode_id, mode_threshold))
        overall = metrics["overall"]
        percent = overall.get("percent")
        if percent is None or overall["total_lines"] == 0:
            message = "no coverage data produced for mode"
            failed = True
        else:
            message = None
            failed = percent + 1e-9 < mode_threshold
        mode_results[mode_id] = {"percent": percent, "pass": not failed,
                                 "threshold": mode_threshold, "reason": message}
        if failed:
            failures.append({"mode": mode_id, "percent": percent,
                             "threshold": mode_threshold, "reason": message})
    return {"pass": not failures, "modes": mode_results, "failures": failures}


# --------------------------------------------------------------------------
# Environment / tool discovery
# --------------------------------------------------------------------------

def find_tool(names, xcrun_lookup=False):
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    if xcrun_lookup and sys.platform == "darwin":
        for name in names:
            try:
                proc = subprocess.run(["xcrun", "--find", name], capture_output=True, text=True)
            except OSError:
                continue
            if proc.returncode == 0 and proc.stdout.strip():
                return proc.stdout.strip()
    return None


def read_cmake_cache(build_dir):
    """Raw CMakeCache.txt entries as a dict."""
    cache_file = os.path.join(str(build_dir), "CMakeCache.txt")
    cache = {}
    try:
        with open(cache_file, "r", encoding="utf-8", errors="replace") as handle:
            for raw_line in handle:
                line = raw_line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                key, _, value = line.partition("=")
                cache[key.strip()] = value.strip()
    except OSError as exc:
        raise CoverageError("cannot read build cache %s: %s" % (cache_file, exc))
    return cache


def detect_compiler_id(build_dir):
    """Compiler family from CMakeCache.txt, else CMakeFiles/*/CMakeCXXCompiler.cmake.

    CMAKE_CXX_COMPILER_ID is not a CMake cache entry; it is set in
    <build>/CMakeFiles/<ver>/CMakeCXXCompiler.cmake. Both locations are
    consulted so the backend can be auto-detected for direct CLI/CI runs.
    """
    compiler_id = read_cmake_cache(build_dir).get("CMAKE_CXX_COMPILER_ID", "")
    if compiler_id:
        return compiler_id
    for compiler_file in sorted(Path(str(build_dir)).glob("CMakeFiles/*/CMakeCXXCompiler.cmake")):
        try:
            text = compiler_file.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        match = re.search(r'set\(CMAKE_CXX_COMPILER_ID "([^"]+)"\)', text)
        if match:
            return match.group(1)
    return ""


def ctest_version_at_least(ctest_exe, minimum):
    try:
        proc = subprocess.run([ctest_exe, "--version"], capture_output=True, text=True)
    except OSError:
        return False
    if proc.returncode != 0:
        return False
    match = re.search(r"ctest version (\d+)\.(\d+)", proc.stdout)
    if not match:
        return False
    return (int(match.group(1)), int(match.group(2))) >= minimum


# --------------------------------------------------------------------------
# Coverage pipeline
# --------------------------------------------------------------------------

class Runner:
    """Runs the per-mode pipeline against one build directory."""

    def __init__(self, args):
        self.repo_root = Path(args.repo_root).resolve()
        self.build_dir = Path(args.build_dir).resolve()
        compiler_id = detect_compiler_id(self.build_dir)
        backend = args.backend
        if backend == "auto":
            if compiler_id in ("AppleClang", "Clang"):
                backend = "llvm"
            elif compiler_id == "GNU":
                backend = "lcov"
            elif not compiler_id:
                raise CoverageError("cannot detect compiler from build directory; pass --backend")
            else:
                raise CoverageError(
                    "compiler %r has no coverage backend; supported: AppleClang/Clang (llvm), "
                    "GNU (lcov)" % compiler_id)
        self.backend = backend
        self.ctest = args.ctest or find_tool(["ctest"]) or "ctest"
        self.llvm_profdata = args.llvm_profdata or find_tool(["llvm-profdata"], xcrun_lookup=True)
        self.llvm_cov = args.llvm_cov or find_tool(["llvm-cov"], xcrun_lookup=True)
        self.lcov = args.lcov or find_tool(["lcov"])
        self.genhtml = args.genhtml or find_tool(["genhtml"])
        self.library = args.library or ""
        self.threshold = args.threshold
        if not (0 <= self.threshold <= 100):
            raise CoverageError("threshold must be in [0, 100], got %r" % self.threshold)
        self.verbose = args.verbose
        self.out_dir = Path(args.out_dir).resolve()
        self.data_dir = self.out_dir / "data"
        self._collected = None
        self._library_objects_cache = None
        self._lcov_initial_file = None
        self._lcov_parallel_args = None
        self._gate_enabled = getattr(args, "gate", False)
        self._record_baseline = getattr(args, "record_baseline", False)
        self._compare_baseline = getattr(args, "compare_baseline", False)

    # -- process plumbing ------------------------------------------------

    def _run(self, argv, env=None, cwd=None):
        label = " ".join(str(part) for part in argv)
        if self.verbose:
            print("[coverage] %s" % label, flush=True)
        merged_env = dict(os.environ)
        if env:
            merged_env.update(env)
        proc = subprocess.run([str(part) for part in argv], env=merged_env,
                              cwd=str(cwd or self.repo_root), capture_output=True, text=True)
        if proc.returncode != 0:
            # Both streams: ctest names the failed tests and prints their output
            # on stdout, and only "Errors while running CTest" on stderr.
            tail = "\n".join(text.strip()[-6000:] for text in (proc.stdout, proc.stderr) if text and text.strip())
            raise CoverageError("command failed (%d): %s\n%s" % (proc.returncode, label, tail))
        return proc

    def _run_timed(self, step, argv, env=None, cwd=None):
        """``_run`` that prints the step's duration, also when it fails."""
        started = time.monotonic()
        try:
            return self._run(argv, env=env, cwd=cwd)
        finally:
            print("[coverage] %s: %.1f s" % (step, time.monotonic() - started), flush=True)

    def _selected_tests(self, mode):
        """Test binaries ctest will run for this mode (deduped, sorted)."""
        argv = [self.ctest, "--test-dir", str(self.build_dir), "--show-only=json-v1"]
        argv += list(mode.get("ctest_args", []))
        proc = self._run(argv)
        try:
            payload = json.loads(proc.stdout)
        except json.JSONDecodeError as exc:
            raise CoverageError("ctest --show-only returned invalid JSON: %s" % exc)
        binaries = []
        seen = set()
        for test in payload.get("tests", []):
            command = test.get("command") or []
            if not command:
                continue
            binary = command[0]
            if binary not in seen:
                seen.add(binary)
                binaries.append(binary)
        return sorted(binaries)

    def _run_tests(self, mode, extra_env):
        selected = self._selected_tests(mode)
        if not selected:
            raise CoverageError(
                "mode %r selected zero tests (ctest_args=%r); refusing to report "
                "vacuous coverage" % (mode["id"], mode.get("ctest_args", [])))
        argv = [self.ctest, "--test-dir", str(self.build_dir), "--output-on-failure"]
        if ctest_version_at_least(self.ctest, (3, 17)):
            argv.append("--no-tests=error")
        argv += list(mode.get("ctest_args", []))
        env = mode_test_env(mode, extra_env)
        try:
            self._run_timed("mode %r tests" % mode["id"], argv, env=env, cwd=self.repo_root)
        except CoverageError as exc:
            raise CoverageError("test run failed for mode %r (coverage data discarded): %s"
                                % (mode["id"], exc))

    def _normalize_file_lines(self, file_lines):
        """Drop non-product/non-project files; key by repo-relative path.

        Values are (covered:int, total:int); duplicate spellings of the same
        file (e.g. symlink vs real path) merge conservatively by maximum.
        """
        normalized = {}
        for filename, (covered, total) in file_lines.items():
            rel = normalize_rel(filename, self.repo_root)
            if rel is None or not is_product_rel(rel):
                continue
            prev = normalized.get(rel)
            if prev is None:
                normalized[rel] = (covered, total)
            else:
                normalized[rel] = (max(prev[0], covered), max(prev[1], total))
        return normalized

    # -- mcp_sdk library objects (denominator completeness) ----------------

    def _resolve_library(self):
        """Locate the mcp_sdk library artifact (archive or shared library).

        Static archives are extracted so every compiled source object is
        reported - including objects no test binary links (they must stay in
        the denominator with zero counts, never silently excluded).
        """
        candidates = []
        if self.library:
            candidates.append(Path(self.library))
        if self.backend == "llvm":
            for pattern in ("libmcp_sdk.a", "libmcp_sdk.dylib", "libmcp_sdk.so", "mcp_sdk.lib"):
                candidates.extend(sorted(self.build_dir.glob("**/" + pattern)))
        seen = set()
        resolved = None
        for candidate in candidates:
            candidate = candidate.resolve()
            if candidate.exists() and str(candidate) not in seen:
                seen.add(str(candidate))
                resolved = candidate
                break
        return resolved

    def _library_objects(self):
        """Extracted .o members (static lib) or the shared library path.

        The mcp_sdk library artifact is REQUIRED for the llvm backend: source
        objects no test binary links would otherwise vanish from the
        denominator (a wholesale exclusion the gate must prevent). Resolution
        or extraction failures are hard errors with an actionable message.
        """
        if self._library_objects_cache is not None:
            return self._library_objects_cache
        library = self._resolve_library()
        if library is None:
            raise CoverageError(
                "mcp_sdk library artifact not found under %s; pass --library "
                "<path to libmcp_sdk.a/dylib/so> so unlinked library objects "
                "stay in the coverage denominator" % self.build_dir)
        if library.suffix == ".a" or library.suffix == ".lib":
            dest = self.data_dir / "library-objects"
            if dest.exists():
                shutil.rmtree(str(dest))
            dest.mkdir(parents=True, exist_ok=True)
            try:
                listing = subprocess.run(["ar", "t", str(library)],
                                         capture_output=True, text=True, check=True)
            except (OSError, subprocess.CalledProcessError) as exc:
                raise CoverageError("cannot list archive %s: %s" % (library, exc))
            objects = []
            for name in sorted(listing.stdout.splitlines()):
                if not (name.endswith(".o") or name.endswith(".obj")):
                    continue
                member = dest / Path(name).name
                try:
                    subprocess.run(["ar", "x", str(library), str(Path(name).name)],
                                   cwd=str(dest), capture_output=True, text=True, check=True)
                except (OSError, subprocess.CalledProcessError) as exc:
                    raise CoverageError("cannot extract %s from %s: %s" % (name, library, exc))
                if member.exists():
                    objects.append(str(member))
            if not objects:
                raise CoverageError("archive %s contains no object members" % library)
            self._library_objects_cache = sorted(objects)
        else:
            self._library_objects_cache = [str(library)]
        return self._library_objects_cache

    # -- backends ----------------------------------------------------------

    def collect_mode(self, mode):
        """Return {rel_path: (covered:int, total:int)} for one mode run."""
        mode_id = mode["id"]
        if self.backend == "llvm":
            return self._collect_llvm(mode, mode_id)
        return self._collect_lcov(mode, mode_id)

    def _collect_llvm(self, mode, mode_id):
        profraw_dir = self.data_dir / ("profraw-" + mode_id)
        if profraw_dir.exists():
            shutil.rmtree(str(profraw_dir))
        profraw_dir.mkdir(parents=True, exist_ok=True)
        profile_file = profraw_dir / "run-%p.profraw"
        if not self.llvm_profdata:
            raise CoverageError("llvm-profdata not found; install LLVM tooling or pass --llvm-profdata")
        if not self.llvm_cov:
            raise CoverageError("llvm-cov not found; install LLVM tooling or pass --llvm-cov")

        self._run_tests(mode, {"LLVM_PROFILE_FILE": str(profile_file)})

        profraws = sorted(profraw_dir.glob("*.profraw"))
        if not profraws:
            raise CoverageError("mode %r ran but produced no .profraw coverage data" % mode_id)
        profdata = self.data_dir / ("mode-" + mode_id + ".profdata")
        self._run([self.llvm_profdata, "merge", "-sparse", "-o", str(profdata)] + profraws)

        library_objects = self._library_objects()

        # Primary path: ONE combined llvm-cov export over every mode binary
        # plus the library objects. llvm-cov merges natively (gap/column
        # aware) and reports never-executed objects with zero counts, so the
        # denominator is complete.
        objects = self._selected_tests(mode) + library_objects
        combined = self._export_combined(objects, profdata)
        if combined is not None:
            return self._normalize_file_lines(combined), []

        # Fallback: per-binary exports with line-set union. Kept for exotic
        # object/format failures of the combined invocation.
        print("[coverage] WARNING: combined llvm-cov export failed; falling back to "
              "per-binary exports (denominator may omit unlinked objects)", flush=True)
        per_binary = []
        missing = []
        for binary in self._selected_tests(mode):
            try:
                proc = self._run([self.llvm_cov, "export", binary,
                                  "-instr-profile", str(profdata), "-format=text",
                                  "--ignore-filename-regex", NON_PRODUCT_RE.pattern])
            except CoverageError:
                missing.append(binary)
                continue
            try:
                parsed = json.loads(proc.stdout)
            except json.JSONDecodeError as exc:
                raise CoverageError("llvm-cov export produced invalid JSON for %s: %s" % (binary, exc))
            per_binary.append(parse_llvm_export(parsed))
        if not per_binary:
            raise CoverageError("no llvm-cov export data for mode %r" % mode_id)
        merged_sets = merge_llvm_exports(per_binary)
        merged_counts = {filename: (len(covered), len(total))
                         for filename, (covered, total) in merged_sets.items()}
        return self._normalize_file_lines(merged_counts), missing

    def _export_combined(self, objects, profdata):
        """One llvm-cov export over all objects; None on failure."""
        if not objects:
            return None
        argv = [self.llvm_cov, "export", str(objects[0])]
        for obj in objects[1:]:
            argv += ["-object", str(obj)]
        argv += ["-instr-profile", str(profdata), "-format=text",
                 "--ignore-filename-regex", NON_PRODUCT_RE.pattern]
        try:
            proc = self._run(argv)
        except CoverageError:
            return None
        try:
            parsed = json.loads(proc.stdout)
        except json.JSONDecodeError:
            return None
        return parse_llvm_combined(parsed)

    def _collect_lcov(self, mode, mode_id):
        if not self.lcov:
            raise CoverageError("lcov not found; install lcov or pass --lcov")

        # Fresh per-mode capture: wipe all .gcda so this mode's tracefile
        # reflects exactly this mode's runs.
        removed = 0
        for gcda in self.build_dir.rglob("*.gcda"):
            gcda.unlink()
            removed += 1
        if self.verbose and removed:
            print("[coverage] removed %d stale .gcda files" % removed, flush=True)

        initial_file = self._lcov_initial_trace()

        self._run_tests(mode, {})

        raw_file = self.data_dir / ("mode-" + mode_id + "-raw.info")
        self._run_timed("mode %r lcov capture" % mode_id,
                        [self.lcov, "--capture", "--directory", str(self.build_dir),
                         "--quiet", "--ignore-errors", "mismatch"]
                        + self._lcov_capture_parallelism()
                        + ["--output-file", str(raw_file)])

        info_file = self.data_dir / ("mode-" + mode_id + ".info")
        self._run_timed("mode %r lcov merge" % mode_id,
                        [self.lcov, "--add-tracefile", str(initial_file),
                         "--add-tracefile", str(raw_file),
                         "--output-file", str(info_file),
                         "--quiet", "--ignore-errors", "mismatch"])
        try:
            raw = info_file.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            raise CoverageError("cannot read lcov output %s: %s" % (info_file, exc))
        file_lines = {}
        for filename, line_counts in parse_lcov_tracefile(raw).items():
            file_lines[filename] = lines_to_counts(line_counts)
        if not file_lines:
            raise CoverageError("mode %r ran but produced no lcov coverage data" % mode_id)
        return self._normalize_file_lines(file_lines), []

    def _lcov_initial_trace(self):
        """Zero-count baseline of every instrumented line, captured once per run.

        Objects no test binary executes produce no .gcda and would vanish
        from a mode's trace (a wholesale exclusion); `--initial` reports
        every instrumented line of every .gcno with count 0, and merging it
        into each mode's capture keeps the denominator complete. The first
        mode calls this after wiping the .gcda files and before its tests,
        so the baseline is the same for every mode and is reused.
        """
        if self._lcov_initial_file is None:
            initial_file = self.data_dir / "initial.info"
            self._run_timed("lcov capture --initial",
                            [self.lcov, "--capture", "--initial", "--directory", str(self.build_dir),
                             "--quiet", "--ignore-errors", "mismatch"]
                            + self._lcov_capture_parallelism()
                            + ["--output-file", str(initial_file)])
            self._lcov_initial_file = initial_file
        return self._lcov_initial_file

    def _lcov_capture_parallelism(self):
        """`--parallel <CPUs>` for lcov 2.0 and newer; older lcov has no such option.

        lcov 2.x captures on one process unless told otherwise; with the
        option it forks up to that many children to process .gcda/.gcno files.
        """
        if self._lcov_parallel_args is None:
            output = self._run([self.lcov, "--version"]).stdout
            version = parse_lcov_version(output)
            if version is not None and version >= (2, 0):
                self._lcov_parallel_args = ["--parallel", str(available_cpu_count())]
            else:
                self._lcov_parallel_args = []
            print("[coverage] %s; capture options: %s"
                  % (output.strip() or "lcov version unknown",
                     " ".join(self._lcov_parallel_args) or "single process"), flush=True)
        return self._lcov_parallel_args

    # -- pipeline -----------------------------------------------------------

    def collect_all_modes(self, modes):
        """Run the given modes; returns {mode_id: {"mode": ..., "metrics": ...}}."""
        self.data_dir.mkdir(parents=True, exist_ok=True)
        results = {}
        for mode in modes:
            mode_id = mode.get("id")
            if not mode_id:
                raise CoverageError("profiles contain a mode without 'id'")
            print("[coverage] collecting mode %r (%s)"
                  % (mode_id, mode.get("label", mode_id)), flush=True)
            file_lines, missing = self.collect_mode(mode)
            metrics = compute_mode_metrics(file_lines, self.exemptions)
            metrics["notes"].extend(
                "no coverage data for test binary (not executed in this mode?): %s" % binary
                for binary in missing)
            results[mode_id] = {"mode": mode, "metrics": metrics}
        self._collected = results
        return results

    # -- report / gate / baseline --------------------------------------------

    def run(self, args):
        profiles = load_json(args.profiles, "profiles file")
        if profiles.get("schema_version", 1) != SCHEMA_VERSION:
            raise CoverageError("unsupported profiles schema in %s" % args.profiles)
        modes = profiles.get("modes")
        if not modes:
            raise CoverageError("profiles file %s defines no modes" % args.profiles)
        modes = select_modes(modes, args.modes)
        self.exemptions = load_exemptions(args.exemptions)
        mode_thresholds = {}
        for mode in modes:
            override = mode.get("threshold_percent")
            if override is not None:
                mode_thresholds[mode["id"]] = override

        collected = self.collect_all_modes(modes)
        metrics_by_mode = {mode_id: item["metrics"] for mode_id, item in collected.items()}
        decision = gate_decision(metrics_by_mode, self.threshold, mode_thresholds)
        summary = self._build_summary(profiles, decision, args)
        self._write_summary(summary, args)
        self._write_report(summary, args)
        self._render_human_html(metrics_by_mode)

        if self._record_baseline:
            self._record_baselines(metrics_by_mode, args)
        if self._compare_baseline:
            summary["baseline"] = self._compare_baselines(metrics_by_mode, args)
            self._write_summary(summary, args)
        self._print_human(metrics_by_mode, decision, args)

        if self._gate_enabled and not decision["pass"]:
            for failure in decision["failures"]:
                print("[coverage] GATE FAIL: mode %r %.2f%% < %.2f%%%s" % (
                    failure["mode"], failure["percent"] or 0.0, failure["threshold"],
                    (" (%s)" % failure["reason"]) if failure["reason"] else ""))
            return 1
        return 0

    def _build_summary(self, profiles, decision, args):
        modes_out = {}
        for mode_id, item in sorted(self._collected.items()):
            modes_out[mode_id] = {
                "label": item["mode"].get("label", mode_id),
                "overall": item["metrics"]["overall"],
                "modules": item["metrics"]["modules"],
                "exempted_files": item["metrics"]["exempted_files"],
                "notes": item["metrics"]["notes"],
            }
        return {
            "schema_version": SCHEMA_VERSION,
            "generator": "mcp_coverage.py",
            "backend": self.backend,
            "threshold_percent": self.threshold,
            "profiles_file": str(args.profiles),
            "modes": modes_out,
            "gate": decision,
        }

    def _write_summary(self, summary, args):
        out_path = self.out_dir / "coverage_summary.json"
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print("[coverage] wrote %s" % out_path, flush=True)
        if self._gate_enabled:
            gate_path = self.out_dir / "coverage_gate.json"
            gate_path.write_text(json.dumps(summary["gate"], indent=2, sort_keys=True) + "\n",
                                 encoding="utf-8")
            print("[coverage] wrote %s" % gate_path, flush=True)

    def _write_report(self, summary, args):
        lines = []
        lines.append("MCP SDK coverage report (library sources: src/ + include/mcp/)")
        lines.append("backend: %s | threshold: %.2f%% | modes: %s"
                     % (self.backend, self.threshold, ", ".join(sorted(summary["modes"]))))
        lines.append("")
        for mode_id, data in sorted(summary["modes"].items()):
            overall = data["overall"]
            lines.append("== mode %s (%s) ==" % (mode_id, data["label"]))
            lines.append("overall: %d/%d lines (%.2f%%)"
                         % (overall["covered_lines"], overall["total_lines"],
                            overall["percent"] if overall["percent"] is not None else 0.0))
            lines.append("per module:")
            for module, module_data in sorted(data["modules"].items()):
                lines.append("  %-12s %6d/%6d lines (%6.2f%%)"
                             % (module, module_data["covered_lines"], module_data["total_lines"],
                                module_data["percent"] if module_data["percent"] is not None else 0.0))
            if data["exempted_files"]:
                lines.append("exempted files (reason manifest):")
                for entry in data["exempted_files"]:
                    lines.append("  %s -- %s" % (entry["path"], entry["reason"]))
            if data["notes"]:
                lines.append("notes:")
                for note in data["notes"]:
                    lines.append("  %s" % note)
            lines.append("")
        report_path = self.out_dir / "coverage_report.txt"
        report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        print("[coverage] wrote %s" % report_path, flush=True)

    def _print_human(self, metrics_by_mode, decision, args):
        print("", flush=True)
        for mode_id, metrics in sorted(metrics_by_mode.items()):
            overall = metrics["overall"]
            print("[coverage] mode %-10s %6.2f%%  (%d/%d lines)"
                  % (mode_id, overall["percent"] if overall["percent"] is not None else 0.0,
                     overall["covered_lines"], overall["total_lines"]), flush=True)
            for module, module_data in sorted(metrics["modules"].items()):
                print("[coverage]   module %-12s %6.2f%%" % (module, module_data["percent"] or 0.0),
                      flush=True)
        if self._gate_enabled:
            for mode_id, result in sorted(decision["modes"].items()):
                print("[coverage]   gate %-10s %s (>= %.2f%%)"
                      % (mode_id, "PASS" if result["pass"] else "FAIL", result["threshold"]), flush=True)
            print("[coverage] gate: %s" % ("PASS" if decision["pass"] else "FAIL"), flush=True)

    def _render_human_html(self, metrics_by_mode):
        """Human-readable HTML per mode when genhtml is available (lcov only)."""
        if self.backend != "lcov" or not self.genhtml:
            return
        for mode_id in sorted(metrics_by_mode):
            info_file = self.data_dir / ("mode-" + mode_id + ".info")
            if not info_file.exists():
                continue
            html_dir = self.out_dir / ("coverage-html-" + mode_id)
            try:
                self._run_timed("mode %r genhtml" % mode_id,
                                [self.genhtml, str(info_file), "-o", str(html_dir),
                                 "--quiet", "--ignore-errors", "mismatch"])
                print("[coverage] wrote %s" % (html_dir / "index.html"), flush=True)
            except CoverageError as exc:
                print("[coverage] genhtml skipped for mode %r: %s" % (mode_id, exc), flush=True)

    def _record_baselines(self, metrics_by_mode, args):
        baseline_dir = Path(args.baseline_dir)
        baseline_dir.mkdir(parents=True, exist_ok=True)
        for mode_id, metrics in sorted(metrics_by_mode.items()):
            payload = {
                "schema_version": SCHEMA_VERSION,
                "mode": mode_id,
                "overall": metrics["overall"],
                "modules": metrics["modules"],
            }
            (baseline_dir / ("coverage_baseline_%s.json" % mode_id)).write_text(
                json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print("[coverage] wrote baselines to %s" % baseline_dir, flush=True)

    def _compare_baselines(self, metrics_by_mode, args):
        baseline_dir = Path(args.baseline_dir)
        comparison = {}
        for mode_id, metrics in sorted(metrics_by_mode.items()):
            baseline_file = baseline_dir / ("coverage_baseline_%s.json" % mode_id)
            if not baseline_file.exists():
                print("[coverage] no baseline for mode %r (missing %s)"
                      % (mode_id, baseline_file), flush=True)
                continue
            baseline = load_json(baseline_file, "baseline")
            overall = metrics["overall"]
            base_percent = baseline.get("overall", {}).get("percent")
            delta = None
            if base_percent is not None and overall["percent"] is not None:
                delta = round(overall["percent"] - base_percent, 2)
            comparison[mode_id] = {
                "baseline_percent": base_percent,
                "current_percent": overall["percent"],
                "delta_percent": delta,
            }
            print("[coverage] mode %-10s baseline %6.2f%% -> current %6.2f%% (delta %+.2f%%)"
                  % (mode_id, base_percent or 0.0, overall["percent"] or 0.0, delta or 0.0),
                  flush=True)
        return comparison


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def build_arg_parser():
    parser = argparse.ArgumentParser(
        prog="mcp_coverage.py",
        description="MCP SDK per-mode code coverage collection, reporting and gating.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["report", "gate", "baseline", "compare"],
                        help="report: collect+report (no gate); gate: same + enforce "
                             "threshold; baseline: report + record baselines; "
                             "compare: report + compare against baselines")
    parser.add_argument("--build-dir", required=True,
                        help="CMake build directory (must be configured)")
    parser.add_argument("--repo-root", default=str(Path(__file__).resolve().parents[2]),
                        help="repository root (default: repo root of this script)")
    parser.add_argument("--profiles", default=None,
                        help="mode profiles JSON (default: "
                             "<repo>/tools/coverage/coverage_profiles.json)")
    parser.add_argument("--mode", dest="modes", action="append", default=None, metavar="ID",
                        help="collect and gate only this mode of the profiles file "
                             "(repeatable; default: every mode)")
    parser.add_argument("--exemptions", default=None,
                        help="exemption manifest JSON (default: "
                             "<repo>/tools/coverage/coverage_exemptions.json)")
    parser.add_argument("--threshold", type=float, default=80.0,
                        help="per-mode gate threshold in percent (default 80)")
    parser.add_argument("--out-dir", default=None,
                        help="report output directory (default: <build-dir>/coverage-report)")
    parser.add_argument("--baseline-dir", default=None,
                        help="baseline directory (default: <repo>/tools/coverage/baseline; "
                             "used by 'baseline' and 'compare')")
    parser.add_argument("--backend", choices=["auto", "llvm", "lcov"], default="auto",
                        help="coverage backend (default: detect from build directory)")
    parser.add_argument("--library", default=None,
                        help="mcp_sdk library artifact path (archive or shared library); "
                             "default: auto-detected under --build-dir")
    parser.add_argument("--ctest", default=None, help="ctest executable (default: PATH)")
    parser.add_argument("--llvm-profdata", default=None, help="llvm-profdata executable")
    parser.add_argument("--llvm-cov", default=None, help="llvm-cov executable")
    parser.add_argument("--lcov", default=None, help="lcov executable")
    parser.add_argument("--genhtml", default=None, help="genhtml executable (lcov HTML reports)")
    parser.add_argument("-v", "--verbose", action="store_true", help="print executed commands")
    return parser


def main(argv=None):
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    if args.profiles is None:
        args.profiles = str(repo_root / "tools" / "coverage" / "coverage_profiles.json")
    if args.exemptions is None:
        args.exemptions = str(repo_root / "tools" / "coverage" / "coverage_exemptions.json")
    if args.out_dir is None:
        args.out_dir = str(Path(args.build_dir).resolve() / "coverage-report")
    if args.baseline_dir is None:
        args.baseline_dir = str(repo_root / "tools" / "coverage" / "baseline")
    args.gate = args.command == "gate"
    args.record_baseline = args.command == "baseline"
    args.compare_baseline = args.command == "compare"

    runner = Runner(args)
    try:
        return runner.run(args)
    except CoverageError as exc:
        print("[coverage] ERROR: %s" % exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

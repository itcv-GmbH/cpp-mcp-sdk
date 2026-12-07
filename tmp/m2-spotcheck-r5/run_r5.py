#!/usr/bin/env python3
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, "/Users/ben/Development/ordis/mcp/tmp/m2-spotcheck")
import run_adversarial as ra

ROOT = pathlib.Path("/Users/ben/Development/ordis/mcp")
WT = ROOT / ".worktrees/rt"
R5_DIR = WT / "tmp/m2-spotcheck-r5"

TAGS = [
    "[r5-1a-execute-fence-drop-deadlock]",
    "[r5-1c-execute-fence-minimal-deadlock]",
    "[r5-1b-concurrent-shutdown-execute-strand-timer]",
    "[r5-2a-try-complete-inline-races]",
    "[r5-2b-inv3-queued-cb-after-stop]",
    "[r5-2c-stop-races-shutdown-mid-batch]",
    "[r5-3a-post-stop-delivery]",
    "[r5-3c-post-stop-threaded-trapped-uaf]",
    "[r5-4-post-shutdown-gates]",
    "[r5-5-invoke-sync-core-ptr]",
]

CONFIGS = [
    ("Release", str(WT / "build/cm"), str(R5_DIR / "r5_adv_release")),
    ("ASan+UBSan", str(WT / "build/cm-asan"), str(R5_DIR / "r5_adv_asan")),
    ("TSan", str(WT / "build/cm-tsan"), str(R5_DIR / "r5_adv_tsan")),
]


def run_case_strict(bin_path: str, tag: str, timeout_s: int = 35):
    env = os.environ.copy()
    env["TSAN_OPTIONS"] = "abort_on_error=0:halt_on_error=1"
    env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=0:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    try:
        proc = subprocess.run(
            [bin_path, tag],
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout_s,
        )
        return proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return -999, out, err


def cleanup(paths):
    for p in paths:
        for f in (p, p + ".o"):
            if os.path.exists(f):
                os.remove(f)


def main() -> None:
    for old_log in R5_DIR.glob("diag_*.log"):
        old_log.unlink()
    built = []
    try:
        for name, bdir, bin_path in CONFIGS:
            ra.build_binary(bdir, str(R5_DIR / "adversarial_r5.cpp"), bin_path, link_catch2=True)
            built.append(bin_path)

        for tag in TAGS:
            print(f"\n=== {tag} ===", flush=True)
            for name, _, bin_path in CONFIGS:
                rc, out, err = run_case_strict(bin_path, tag, timeout_s=35)
                has_tsan = "WARNING: ThreadSanitizer" in (out + err) or "SUMMARY: ThreadSanitizer" in (out + err)
                has_asan = "ERROR: AddressSanitizer" in (out + err) or "ERROR: UndefinedBehaviorSanitizer" in (out + err)
                status = "PASS" if (rc == 0 and not has_tsan and not has_asan) else ("TIMEOUT" if rc == -999 else f"FAIL(rc={rc})")
                info_lines = [l for l in (out + "\n" + err).splitlines() if "[INFO" in l]
                info_str = (" | " + "; ".join(info_lines)) if info_lines else ""
                print(f"  [{name:10s}] {status}{info_str}", flush=True)
                if status != "PASS":
                    diag = R5_DIR / f"diag_{name.lower().replace('+', '_')}_{tag.strip('[]')}.log"
                    diag.write_text(f"rc={rc}\n--- STDOUT ---\n{out}\n--- STDERR ---\n{err}\n")
                    lines = [l for l in (out + "\n" + err).splitlines() if l.strip()]
                    for l in lines[:12]:
                        print(f"    | {l}", flush=True)
                    if len(lines) > 12:
                        print(f"    | ... ({len(lines) - 12} more lines in {diag.name})", flush=True)
    finally:
        cleanup(built)


if __name__ == "__main__":
    main()

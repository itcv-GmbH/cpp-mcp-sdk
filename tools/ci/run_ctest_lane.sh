#!/usr/bin/env bash
# Run one CI ctest lane over the tests the push actually affected.
#
# usage: run_ctest_lane.sh --config <Release|Debug> --junit <path> [--parallel N] [-- <extra ctest args>]
#        run_ctest_lane.sh --dry-run ...   (print the ctest command, run nothing)
#
# The selection comes from tools/ci/select_tests.py: ALL keeps the full suite,
# a name list becomes one `ctest -R` regex. An empty selection is treated as
# ALL (fail-safe). TEST_WRAPPER prefixes the command (sanitizer lanes).
set -euo pipefail

cd "$(dirname "$0")/../.."

CONFIG=""
JUNIT=""
PARALLEL=""
DRY_RUN=0
EXTRA=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --config) CONFIG="$2"; shift 2 ;;
    --junit) JUNIT="$2"; shift 2 ;;
    --parallel) PARALLEL="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    --) shift; EXTRA=("$@"); break ;;
    *) echo "run_ctest_lane: unknown argument $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$CONFIG" || -z "$JUNIT" ]]; then
  echo "run_ctest_lane: --config and --junit are required" >&2
  exit 2
fi

SELECTION="$(python3 tools/ci/select_tests.py)" || { echo "run_ctest_lane: selection failed; running the full suite"; SELECTION="ALL"; }
FILTER=()
if [[ "$SELECTION" != "ALL" && -n "$SELECTION" ]]; then
  FILTER=(-R "$(paste -sd'|' <<<"$SELECTION")")
  echo "run_ctest_lane: selected tests: $(paste -sd',' <<<"$SELECTION")"
else
  echo "run_ctest_lane: full suite (selection: ${SELECTION:-empty})"
fi

CMD=(ctest --test-dir build/ci -C "$CONFIG" --output-on-failure --no-tests=error)
if [[ -n "$PARALLEL" ]]; then
  CMD+=(--parallel "$PARALLEL")
fi
CMD+=(--output-junit "$JUNIT" "${FILTER[@]}" ${EXTRA[@]+"${EXTRA[@]}"})

if [[ $DRY_RUN -eq 1 ]]; then
  printf '%q ' "${TEST_WRAPPER:+$TEST_WRAPPER}" "${CMD[@]}"
  echo
  exit 0
fi
exec ${TEST_WRAPPER:+$TEST_WRAPPER} "${CMD[@]}"
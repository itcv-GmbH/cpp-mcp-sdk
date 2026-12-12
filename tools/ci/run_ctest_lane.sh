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
  FILTER=(-R "${SELECTION//$'\n'/|}")
  echo "run_ctest_lane: selected tests: ${SELECTION//$'\n'/,}"
else
  echo "run_ctest_lane: full suite (selection: ${SELECTION:-empty})"
fi

# A lane's configuration may not register every selected test (auth-off does not build
# the auth-enabled test binaries), and an empty match would fail the lane on
# --no-tests=error. Keep the selection to the tests this build directory registers;
# run nothing when none of them exist here.
if [[ -n "${FILTER[*]:-}" ]]; then
  SELECTED_LIST="$(mktemp)"
  REGISTERED_LIST="$(mktemp)"
  KEPT_LIST="$(mktemp)"
  printf '%s\n' "$SELECTION" > "$SELECTED_LIST"
  ctest --test-dir build/ci -C "$CONFIG" -N 2>/dev/null \
    | sed -n 's/^[[:space:]]*Test[[:space:]]*#[0-9]*:[[:space:]]*//p' > "$REGISTERED_LIST" || true
  if [[ -s "$REGISTERED_LIST" ]]; then
    grep -F -x -f "$REGISTERED_LIST" "$SELECTED_LIST" > "$KEPT_LIST" || true
    if [[ ! -s "$KEPT_LIST" ]]; then
      echo "run_ctest_lane: none of the selected tests exist in this configuration; nothing to run"
      rm -f "$SELECTED_LIST" "$REGISTERED_LIST" "$KEPT_LIST"
      exit 0
    fi
    SELECTION="$(tr '\n' '|' < "$KEPT_LIST")"
    SELECTION="${SELECTION%|}"
    FILTER=(-R "$SELECTION")
    echo "run_ctest_lane: selected tests: $(tr '\n' ',' < "$KEPT_LIST" | sed 's/,$//')"
  fi
  rm -f "$SELECTED_LIST" "$REGISTERED_LIST" "$KEPT_LIST"
fi

CMD=(ctest --test-dir build/ci -C "$CONFIG" --output-on-failure --no-tests=error)
if [[ -n "$PARALLEL" ]]; then
  CMD+=(--parallel "$PARALLEL")
fi
CMD+=(--output-junit "$JUNIT" ${FILTER[@]+"${FILTER[@]}"} ${EXTRA[@]+"${EXTRA[@]}"})

if [[ $DRY_RUN -eq 1 ]]; then
  printf '%q ' "${TEST_WRAPPER:+$TEST_WRAPPER}" "${CMD[@]}"
  echo
  exit 0
fi
exec ${TEST_WRAPPER:+$TEST_WRAPPER} "${CMD[@]}"
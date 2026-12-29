#!/usr/bin/env bash
# Usage: scripts/test.sh [blood test args]
# SWITCHBLADE_TEST_SHARD=2/4 runs every fourth file of the full suite, starting at the second.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  echo "test.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
ensure_std_store
DB="${BLOOD_DB:-$ROOT/.blood/store}"

START_MS="$(($(date +%s) * 1000))"
log_run() {
  local rc="$1"
  local end_ms elapsed kind
  end_ms="$(($(date +%s) * 1000))"
  elapsed=$((end_ms - START_MS))
  if [ "$rc" -ne 0 ]; then
    kind="refusal"
  elif [ "$elapsed" -ge 5000 ]; then
    kind="slow"
  else
    kind="run"
  fi
  "$ROOT/scripts/blood-feedback.sh" log "$kind" "$elapsed" "test.sh (exit=$rc)" >/dev/null 2>&1 || true
}
trap 'rc=$?; log_run "$rc"' EXIT
if [ "$#" -gt 0 ]; then
  "$BLOOD" --db "$DB" --format=tty test "$@"
else
  # Every test file the workspace owns: the app's and the shared ui toolkit's.
  TESTS=()
  while IFS= read -r f; do
    TESTS+=("$f")
  done < <(find src -name '*_tests.blood' -type f | sort)
  TESTS+=(libs/ui{,_*}/*_tests.blood libs/plugin{,-*}/*_tests.blood)
  if [ -n "${SWITCHBLADE_TEST_SHARD:-}" ]; then
    if ! [[ "$SWITCHBLADE_TEST_SHARD" =~ ^([1-9][0-9]*)/([1-9][0-9]*)$ ]] ||
      [ "${BASH_REMATCH[1]}" -gt "${BASH_REMATCH[2]}" ] || [ "${BASH_REMATCH[2]}" -gt "${#TESTS[@]}" ]; then
      echo "test.sh: SWITCHBLADE_TEST_SHARD must be INDEX/COUNT, such as 2/4 (got '$SWITCHBLADE_TEST_SHARD')." >&2
      exit 2
    fi
    SHARD=()
    for ((i = BASH_REMATCH[1] - 1; i < ${#TESTS[@]}; i += BASH_REMATCH[2])); do
      SHARD+=("${TESTS[i]}")
    done
    echo "test.sh: shard $SWITCHBLADE_TEST_SHARD, ${#SHARD[@]} of ${#TESTS[@]} test files"
    TESTS=("${SHARD[@]}")
  fi
  "$BLOOD" --db "$DB" --format=tty test "${TESTS[@]}"
fi

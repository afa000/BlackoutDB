#!/usr/bin/env bash
# Build and test. With no arguments, runs every preset at the same time.
#   scripts/test.sh          all presets
#   scripts/test.sh debug    one preset
set -uo pipefail
cd "$(dirname "$0")/.."

run_preset() {
  cmake --preset "$1" && cmake --build --preset "$1" && ctest --preset "$1"
}

if [ $# -gt 0 ]; then
  run_preset "$1"
  exit
fi

logs=$(mktemp -d)
trap 'rm -rf "$logs"' EXIT
declare -A pids
for preset in debug clang thread release; do
  run_preset "$preset" >"$logs/$preset" 2>&1 &
  pids[$preset]=$!
done

failed=0
for preset in debug clang thread release; do
  if wait "${pids[$preset]}"; then
    echo "PASS $preset: $(grep 'tests passed' "$logs/$preset")"
  else
    echo "FAIL $preset"
    cat "$logs/$preset"
    failed=1
  fi
done
exit $failed

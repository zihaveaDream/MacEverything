#!/bin/bash
# Link exactly the same test driver to both Debug libraries.
# Usage: bash scripts/run-search-presentation-tests.sh BASELINE_ROOT CANDIDATE_ROOT
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ $# -ne 2 || "$(uname -s)" != Darwin ]]; then
  echo "Usage on macOS: $0 BASELINE_ROOT CANDIDATE_ROOT" >&2
  exit 2
fi
root="$PWD"
baseline="$(cd "$1" && pwd)"
candidate="$(cd "$2" && pwd)"
deps="${RE2_DEPENDENCY_ROOT:-$root/third_party/re2}"
test -r "$deps/include/re2/re2.h"
mkdir -p "$root/.tmp/ui"
work="$(mktemp -d "$root/.tmp/ui/abba.XXXXXX")"
echo "$work"
export TMPDIR="$work"
build_side() {
  local side="$1" project="$2" derived="$work/$1"
  git -C "$project" rev-parse HEAD > "$work/$side.revision"
  git -C "$project" status --short -- MacEverything >> "$work/$side.revision"
  if ! xcodebuild -jobs 3 -project "$project/MacEverything.xcodeproj" -scheme MacEverything \
        -configuration Debug -derivedDataPath "$derived" RE2_DEPENDENCY_ROOT="$deps" \
        ENABLE_TESTABILITY=YES ENABLE_DEBUG_DYLIB=YES CODE_SIGN_STYLE=Manual \
        CODE_SIGN_IDENTITY=- DEVELOPMENT_TEAM= build > "$work/$side.log" 2>&1; then
    tail -60 "$work/$side.log" >&2
    exit 1
  fi
  local products="$derived/Build/Products/Debug"
  local binaries="$products/MacEverything.app/Contents/MacOS"
  xcrun swiftc -parse-as-library -I "$products" -Xcc -I"$project/MacEverything/Bridge" \
    "$binaries/MacEverything.debug.dylib" -Xlinker -rpath -Xlinker "$binaries" \
    -Xlinker -rpath -Xlinker "$products/MacEverything.app/Contents/Frameworks" \
    tests/test_search_presentation.swift -o "$work/presentation-$side"
}
build_side A "$baseline"
build_side B "$candidate"
sample() {
  local phase="$1" index="$2" side="$3" label="$1-$2-$3"
  local profile="$work/$label"
  mkdir "$profile"
  echo "$label"
  { uptime; pmset -g batt; } > "$work/$label.host"
  CFFIXED_USER_HOME="$profile" "$work/presentation-$side" > "$work/$label.log" 2>&1
  grep '^Presentation checks passed' "$work/$label.log" >/dev/null
  grep '^ids=' "$work/$label.log" > "$work/$label.ids"
  cmp "$work/warmup-1-A.ids" "$work/$label.ids"
  printf '%s %s %s %s\n' "$phase" "$index" "$side" "$(grep '^first_page_ms=' "$work/$label.log")" |
    tee -a "$work/samples.txt"
}
for i in 1 2 3; do
  sample warmup "$i" A
  sample warmup "$i" B
done
for i in 1 2 3 4 5; do
  sample measured "${i}1" A
  sample measured "${i}2" B
  sample measured "${i}3" B
  sample measured "${i}4" A
done

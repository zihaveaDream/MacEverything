#!/bin/zsh
# Use the same independent driver against two Core source trees.
# zsh scripts/run-index-regression.sh .tmp/perf53/trees/v1.5.52 . 1800
set -eu
setopt pipefail
cd "${0:A:h:h}"
if (( $# < 2 || $# > 3 )); then
  echo "usage: $0 BASELINE_ROOT CANDIDATE_ROOT [SOAK_SECONDS]" >&2
  exit 2
fi
export RE2_DEPENDENCY_ROOT="${RE2_DEPENDENCY_ROOT:-/opt/homebrew}"
[[ -r "$RE2_DEPENDENCY_ROOT/include/re2/re2.h" ]]
mkdir -p .tmp/qa
run="$(mktemp -d "$PWD/.tmp/qa/regression.XXXXXX")"
echo "QA evidence $run"
export TMPDIR="$run"
python3 - <<'PY' > "$run/queries.tsv"
import json
with open("benchmarks/test_queries.json", encoding="utf-8") as f:
    for category in json.load(f)["categories"]:
        for query in category["queries"]:
            print(query.get("trigram", "1"), query["q"], sep="\t")
PY

build_driver() {
  local core="${1:A}/MacEverything/Core"
  local output="$run/$2"
  mkdir -p "$output"
  git -C "$1" rev-parse HEAD > "$output/revision.txt"
  git -C "$1" status --short --untracked-files=no >> "$output/revision.txt"
  local -a flags=(-std=c++20 -O2 -pthread -fblocks -fobjc-arc
                  -I"$core" -I"$RE2_DEPENDENCY_ROOT/include")
  printf '%s\0' "$core"/*.cpp "$core"/VolumeIndexManager.mm |
    xargs -0 -P 2 -n 1 /bin/zsh -ec '
      dest=$1
      shift
      source_file=$argv[-1]
      clang++ "$@" -c -o "$dest/${source_file:t:r}.o"
    ' zsh "$output" "${flags[@]}"
  clang++ "${flags[@]}" -fno-access-control tests/test_index_regression.cpp "$output"/*.o \
    -L"$RE2_DEPENDENCY_ROOT/lib" -Wl,-rpath,"$RE2_DEPENDENCY_ROOT/lib" -lre2 \
    -framework Foundation -framework CoreServices -o "$output/driver"
}
build_driver "$1" A
build_driver "$2" B
{
  "$run/A/driver" exercise A
  "$run/B/driver" exercise B
  "$run/B/driver" reopen A
  "$run/A/driver" reopen B
  cmp "$run/A/results.tsv" "$run/B/results.tsv"
  echo "exact result order and identities match"
  "$run/A/driver" boundaries A
  "$run/B/driver" boundaries B
  "$run/B/driver" unicode B
  "$run/B/driver" scope B
  if [[ "${3:-0}" != 0 ]]; then
    "$run/B/driver" soak B "$3"
  fi
} |& tee "$run/regression.log"

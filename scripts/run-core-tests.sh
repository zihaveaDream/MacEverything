#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
if [[ "$(uname -s)" != Darwin ]]; then
  if [[ $# -gt 0 && "$*" != "--fast" ]]; then
    echo "Full Core/FSEvents suites require macOS. Use make test-portable on Linux." >&2
    exit 2
  fi
  exec make test-portable
fi
re2_dir="${RE2_DEPENDENCY_ROOT:-$project_dir/third_party/re2}"
if [[ ! -f "$re2_dir/include/re2/re2.h" ]]; then
  scripts/prepare-re2-deps.sh "$re2_dir"
fi
mkdir -p build/tests
clang++ -std=c++20 -O2 -pthread -fblocks -fobjc-arc \
  -I"$project_dir" -I"$re2_dir/include" -L"$re2_dir/lib" -Wl,-rpath,"$re2_dir/lib" -lre2 \
  -framework Foundation -framework CoreServices \
  MacEverything/Core/*.cpp MacEverything/Core/VolumeIndexManager.mm test_all.cpp \
  -o build/tests/test_all
if [[ $# -eq 0 ]]; then
  set -- --fast
fi
exec build/tests/test_all "$@"

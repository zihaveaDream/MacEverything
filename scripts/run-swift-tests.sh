#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
swift_compiler="${SWIFTC:-swiftc}"
mkdir -p build/tests/portable
"$swift_compiler" -o build/tests/portable/search-input \
  MacEverything/App/SearchInput.swift MacEverything/App/SearchHistoryStore.swift tests/test_search_input.swift
build/tests/portable/search-input
"$swift_compiler" -o build/tests/portable/refresh-throttle \
  MacEverything/App/IndexRefreshThrottle.swift tests/test_index_refresh_throttle.swift
build/tests/portable/refresh-throttle
"$swift_compiler" -o build/tests/portable/disk-access \
  MacEverything/App/DiskAccessProbe.swift tests/test_disk_access.swift
build/tests/portable/disk-access

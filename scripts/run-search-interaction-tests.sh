#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
if [[ "$(uname -s)" != Darwin ]]; then
  echo "Search interaction tests require macOS and Xcode." >&2
  exit 2
fi
derived_data="$project_dir/build/SearchInteractionTests"
test_dir="$project_dir/build/tests"
mkdir -p "$test_dir"
build_log="$test_dir/search-interactions-build.log"
if ! xcodebuild -project MacEverything.xcodeproj -scheme MacEverything \
    -configuration Debug -derivedDataPath "$derived_data" \
    RE2_DEPENDENCY_ROOT="${RE2_DEPENDENCY_ROOT:-$project_dir/third_party/re2}" \
    ENABLE_TESTABILITY=YES ENABLE_DEBUG_DYLIB=YES \
    CODE_SIGN_STYLE=Manual CODE_SIGN_IDENTITY=- DEVELOPMENT_TEAM= build > "$build_log" 2>&1; then
  tail -80 "$build_log" >&2
  exit 1
fi
# Link the production Debug library to a separate test executable. Its own
# defaults domain and injected query bridge keep user settings/indices intact.
products="$derived_data/Build/Products/Debug"
app_binary_dir="$products/MacEverything.app/Contents/MacOS"
xcrun swiftc -parse-as-library -I "$products" -Xcc -I"$project_dir/MacEverything/Bridge" \
  "$app_binary_dir/MacEverything.debug.dylib" \
  -Xlinker -rpath -Xlinker "$app_binary_dir" \
  -Xlinker -rpath -Xlinker "$products/MacEverything.app/Contents/Frameworks" \
  tests/test_search_interactions.swift -o "$test_dir/search-interactions"
"$test_dir/search-interactions"

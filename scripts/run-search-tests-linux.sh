#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
: "${SWIFT_TOOLCHAIN_ROOT:?Set SWIFT_TOOLCHAIN_ROOT to the Linux Swift toolchain}"
swift_lib="$SWIFT_TOOLCHAIN_ROOT/usr/lib/swift"
mkdir -p build/tests/portable
flags=(-std=c++20 -O2 -pthread -fblocks -isystem "$swift_lib")
if [[ "${SANITIZE:-}" == 1 ]]; then
  flags+=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-clang++}" "${flags[@]}" tests/portable_search.cpp \
  MacEverything/Core/SearchEngine*.cpp MacEverything/Core/StringUtils.cpp \
  MacEverything/Core/QueryParser.cpp MacEverything/Core/ContentIndex.cpp \
  MacEverything/Core/IndexWAL.cpp MacEverything/Core/Logger.cpp \
  MacEverything/Core/FlatIndexWriter.cpp MacEverything/Core/HttpServer.cpp \
  -L"$swift_lib/linux" -Wl,-rpath,"$swift_lib/linux" -lFoundation -ldispatch -lBlocksRuntime -lre2 \
  -o build/tests/portable/search
build/tests/portable/search

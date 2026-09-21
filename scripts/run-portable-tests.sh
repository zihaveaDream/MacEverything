#!/usr/bin/env bash
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
mkdir -p build/tests/portable
compiler="${CXX:-clang++}"
flags=(-std=c++20 -O2 -pthread -fblocks -I"$project_dir")
libs=()
case "$(uname -s)" in
  Darwin) libs+=(-framework CoreFoundation) ;;
  Linux)
    if [[ -z "${SWIFT_TOOLCHAIN_ROOT:-}" ]]; then
      swiftc_path="$(command -v swiftc || true)"
      if [[ -z "$swiftc_path" ]]; then
        echo "Set SWIFT_TOOLCHAIN_ROOT to a Linux Swift toolchain (its usr/lib/swift includes CoreFoundation)." >&2
        exit 2
      fi
      SWIFT_TOOLCHAIN_ROOT="$(cd "$(dirname "$(readlink -f "$swiftc_path")")/../.." && pwd)"
    fi
    swift_lib="$SWIFT_TOOLCHAIN_ROOT/usr/lib/swift"
    flags+=(-isystem "$swift_lib")
    libs+=(-L"$swift_lib/linux" -Wl,-rpath,"$swift_lib/linux" -lFoundation -ldispatch -lBlocksRuntime)
    ;;
  *) echo "Unsupported platform" >&2; exit 2 ;;
esac
if [[ "${SANITIZE:-}" == "1" ]]; then
  flags+=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"$compiler" "${flags[@]}" tests/portable_core.cpp MacEverything/Core/QueryParser.cpp \
  MacEverything/Core/StringUtils.cpp "${libs[@]}" -o build/tests/portable/core
build/tests/portable/core

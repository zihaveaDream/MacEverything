#!/usr/bin/env bash
# Compile-time checking only: Linux executes the compilers, shared macOS SDK
# files are read as inputs. This neither links nor runs a macOS application.
set -euo pipefail
project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_dir"
: "${MACOS_SDK:?Set MACOS_SDK to a readable macOS SDK directory}"
: "${MACOS_SWIFT_LIB:?Set MACOS_SWIFT_LIB to the matching macOS toolchain usr/lib/swift}"
swift_compiler="${SWIFTC:-swiftc}"
"$swift_compiler" -typecheck -swift-version 5 -target arm64-apple-macos14.0 \
  -sdk "$MACOS_SDK" -resource-dir "$MACOS_SWIFT_LIB" \
  -module-cache-path "${TMPDIR:-/tmp}/maceverything-macos-modules" \
  -I MacEverything/Bridge -import-objc-header MacEverything/MacEverything-Bridging-Header.h \
  MacEverything/App/*.swift
"${CXX:-clang++}" -fsyntax-only -std=c++20 -fblocks -fobjc-arc \
  -target arm64-apple-macos14.0 -isysroot "$MACOS_SDK" -stdlib=libc++ \
  -nostdinc++ -isystem "$MACOS_SDK/usr/include/c++/v1" \
  -I . -I MacEverything/Core -I MacEverything/Bridge -I third_party/re2/include \
  MacEverything/Core/*.cpp MacEverything/Core/*.mm MacEverything/Bridge/*.mm test_all.cpp
echo "macOS-target Swift, C++ and Objective-C++ source checks passed (no link/run)."

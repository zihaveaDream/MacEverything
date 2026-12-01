#!/usr/bin/env bash
# Build a macOS 14 RE2 + Abseil prefix for one architecture.
set -euo pipefail
arch="${1:?usage: build-release-deps.sh arm64|x86_64}"
case "$arch" in arm64|x86_64) ;; *) echo "Unsupported architecture: $arch" >&2; exit 64 ;; esac
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/build/release-deps"
prefix="$root/$arch"
work="$root/cmake/$arch"
cmake="${CMAKE:-cmake}"
if ! command -v "$cmake" >/dev/null; then
  echo "Source builds require CMake. Install cmake or provide a compatible RE2_DEPENDENCY_ROOT." >&2
  exit 69
fi

mkdir -p "$root/downloads" "$work"
# curl does not automatically use the macOS network proxy configuration.
proxy="$(scutil --proxy | awk '
  $1 == "HTTPSEnable" { https = $3 } $1 == "HTTPSProxy" { shost = $3 } $1 == "HTTPSPort" { sport = $3 }
  $1 == "HTTPEnable" { http = $3 } $1 == "HTTPProxy" { host = $3 } $1 == "HTTPPort" { port = $3 }
  $1 == "SOCKSEnable" { socks = $3 } $1 == "SOCKSProxy" { khost = $3 } $1 == "SOCKSPort" { kport = $3 }
  END {
    if (https && shost && sport) print "http://" shost ":" sport
    else if (http && host && port) print "http://" host ":" port
    else if (socks && khost && kport) print "socks5h://" khost ":" kport
  }')"

prepare_source() {
  local name="$1" url="$2" sha="$3"
  local archive="$root/downloads/$name.tar.gz" source="$work/$name"
  if [[ ! -f "$archive" ]] || [[ "$(shasum -a 256 "$archive" | cut -d' ' -f1)" != "$sha" ]]; then
    local download
    download="$(mktemp "$root/downloads/$name.XXXXXX")"
    if ! curl --fail --location --retry 3 ${proxy:+--proxy "$proxy"} -o "$download" "$url" ||
       [[ "$(shasum -a 256 "$download" | cut -d' ' -f1)" != "$sha" ]]; then
      rm -f "$download"
      echo "Download or checksum failed for $name" >&2
      exit 65
    fi
    mv -f "$download" "$archive"
  fi
  if [[ ! -d "$source" ]]; then
    local staging
    staging="$(mktemp -d "$work/extract.XXXXXX")"
    tar -xzf "$archive" -C "$staging" --strip-components=1
    mv "$staging" "$source"
  fi
}

abseil=abseil-20260107.1
re2=re2-2025-11-05
prepare_source "$abseil" "https://github.com/abseil/abseil-cpp/archive/refs/tags/20260107.1.tar.gz" \
  4314e2a7cbac89cac25a2f2322870f343d81579756ceff7f431803c2c9090195
prepare_source "$re2" "https://github.com/google/re2/releases/download/2025-11-05/$re2.tar.gz" \
  87f6029d2f6de8aa023654240a03ada90e876ce9a4676e258dd01ea4c26ffd67
sdk="$(xcrun --sdk macosx --show-sdk-path)"

build_dependency() {
  local name="$1"
  shift
  "$cmake" -S "$work/$name" -B "$work/build-$name" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 -DCMAKE_CXX_STANDARD_REQUIRED=ON -DCMAKE_OSX_SYSROOT="$sdk" \
    -DCMAKE_OSX_ARCHITECTURES="$arch" -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
    -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_NAME_DIR="$prefix/lib" "$@"
  "$cmake" --build "$work/build-$name" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(sysctl -n hw.logicalcpu)}"
  "$cmake" --install "$work/build-$name"
}
build_dependency "$abseil" -DABSL_PROPAGATE_CXX_STD=ON -DABSL_ENABLE_INSTALL=ON -DABSL_BUILD_TESTING=OFF
build_dependency "$re2" -DCMAKE_PREFIX_PATH="$prefix" -Dabsl_DIR="$prefix/lib/cmake/absl" -DRE2_BUILD_TESTING=OFF

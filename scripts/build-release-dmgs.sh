#!/usr/bin/env bash
set -euo pipefail

root_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
artifact_dir="${ARTIFACT_DIR:-$root_dir/artifacts}"
build_root="${RELEASE_BUILD_ROOT:-$root_dir/build}"
configuration="${CONFIGURATION:-Release}"
scheme="${SCHEME:-MacEverything}"
volume_name="${VOLUME_NAME:-MacEverything}"

if (($# > 0)); then
  archs=("$@")
else
  archs=(arm64 x86_64)
fi

mkdir -p "$artifact_dir" "$build_root"
artifact_dir="$(cd "$artifact_dir" && pwd)"
build_root="$(cd "$build_root" && pwd)"

brew_prefix_for_arch() {
  case "$1" in
    arm64) echo "${ARM64_BREW_PREFIX:-/opt/homebrew}" ;;
    x86_64) echo "${X86_64_BREW_PREFIX:-/usr/local}" ;;
    *) echo "error: unsupported architecture: $1" >&2; exit 64 ;;
  esac
}

verify_prefix() {
  python3 "$root_dir/scripts/verify-release-binaries.py" "$1" --deps "$2"
}

prepare_re2_for_arch() {
  local arch="$1" explicit candidate brew_prefix staged
  brew_prefix="$(brew_prefix_for_arch "$arch")" || return 1
  case "$arch" in
    arm64) explicit="${ARM64_RE2_DEPENDENCY_ROOT:-${RE2_DEPENDENCY_ROOT:-}}" ;;
    x86_64) explicit="${X86_64_RE2_DEPENDENCY_ROOT:-${RE2_DEPENDENCY_ROOT:-}}" ;;
  esac
  if [[ -n "$explicit" ]]; then
    verify_prefix "$arch" "$explicit" || return 1
    (cd "$explicit" && pwd)
    return
  fi

  for candidate in "$root_dir/build/release-deps/$arch" "$root_dir/third_party/re2"; do
    if [[ -f "$candidate/lib/libre2.dylib" ]] && verify_prefix "$arch" "$candidate"; then
      printf '%s\n' "$candidate"
      return
    fi
  done

  if [[ -d "$brew_prefix/opt/re2" && -d "$brew_prefix/opt/abseil" ]]; then
    staged="$build_root/deps/re2-$arch"
    if RE2_PREFIX="$brew_prefix/opt/re2" ABSEIL_PREFIX="$brew_prefix/opt/abseil" \
        "$root_dir/scripts/prepare-re2-deps.sh" "$staged" >&2 && verify_prefix "$arch" "$staged"; then
      (cd "$staged" && pwd)
      return
    fi
  fi

  "$root_dir/scripts/build-release-deps.sh" "$arch" >&2 || return 1
  candidate="$root_dir/build/release-deps/$arch"
  verify_prefix "$arch" "$candidate" || return 1
  printf '%s\n' "$candidate"
}

build_arch() {
  local arch="$1"
  local dep_root="$2"
  local symroot="$build_root/$arch"
  local derived_data="$build_root/DerivedData-$arch"
  local app_path="$symroot/$configuration/MacEverything.app"
  local dmg_path="$artifact_dir/MacEverything-$arch.dmg"

  # Start the package with a clean bundle so previous libraries cannot leak in.
  rm -rf "$app_path"

  xcodebuild \
    -project "$root_dir/MacEverything.xcodeproj" \
    -scheme "$scheme" \
    -configuration "$configuration" \
    -derivedDataPath "$derived_data" \
    SYMROOT="$symroot" \
    ARCHS="$arch" \
    MACOSX_DEPLOYMENT_TARGET=14.0 \
    ONLY_ACTIVE_ARCH=NO \
    RE2_DEPENDENCY_ROOT="$dep_root" \
    CODE_SIGN_STYLE=Manual \
    CODE_SIGN_IDENTITY="-" \
    DEVELOPMENT_TEAM="" \
    build

  python3 "$root_dir/scripts/verify-release-binaries.py" "$arch" --app "$app_path"
  codesign --verify --deep --strict "$app_path"
  "$root_dir/scripts/create-dmg.sh" "$app_path" "$dmg_path" "$volume_name"
  hdiutil verify "$dmg_path"
  echo "Built $dmg_path"
}

for arch in "${archs[@]}"; do
  echo "==> Building $arch DMG"
  dep_root="$(prepare_re2_for_arch "$arch")"
  build_arch "$arch" "$dep_root"
done

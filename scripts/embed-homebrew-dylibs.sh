#!/usr/bin/env bash
set -euo pipefail

app="${1:?usage: embed-homebrew-dylibs.sh /path/to/app [binary-name ...]}"
shift
[[ $# -gt 0 ]] || set -- MacEverything
macos="$app/Contents/MacOS"
frameworks="$app/Contents/Frameworks"
[[ -d "$macos" ]] || { echo "Missing app bundle: $app" >&2; exit 66; }
mkdir -p "$frameworks"

# Prefer the prefix used by the linker. A plain Xcode build can still use
# Homebrew when it has no prepared third_party/re2 directory.
libroot="${RE2_DEPENDENCY_ROOT:-${SRCROOT:-.}/third_party/re2}/lib"
brew_fallback=false
if [[ ! -f "$libroot/libre2.dylib" ]]; then
  brew_fallback=true
fi

dependencies() {
  otool -L "$1" | sed -E '1d; s/^[[:space:]]+//; s/[[:space:]]+\(compatibility version.*$//'
}

dependency_source() {
  local dep="$1" name="${1##*/}"
  if [[ -f "$libroot/$name" ]]; then
    printf '%s\n' "$libroot/$name"
  elif $brew_fallback && [[ "$dep" == /* && -f "$dep" ]]; then
    printf '%s\n' "$dep"
  else
    echo "Missing $name in $libroot (referenced as $dep)" >&2
    return 1
  fi
}

# Discover the closure from what was actually linked, including Xcode's Debug
# dylib. Resolve @rpath children in the same prefix as libre2.
queue=()
for name in "$@"; do
  [[ -f "$macos/$name" ]] || { echo "Missing executable: $macos/$name" >&2; exit 66; }
  queue+=("$macos/$name")
done
for dylib in "$macos"/*.dylib; do
  [[ ! -f "$dylib" ]] || queue+=("$dylib")
done

copied=$'\n'
index=0
while ((index < ${#queue[@]})); do
  binary="${queue[$index]}"
  index=$((index + 1))
  deps="$(dependencies "$binary")"
  while IFS= read -r dep; do
    name="${dep##*/}"
    case "$name" in libre2*.dylib|libabsl*.dylib) ;; *) continue ;; esac
    if [[ "$copied" != *$'\n'"$name"$'\n'* ]]; then
      source="$(dependency_source "$dep")"
      cp -fL "$source" "$frameworks/$name"
      chmod u+w "$frameworks/$name"
      install_name_tool -id "@rpath/$name" "$frameworks/$name"
      queue+=("$frameworks/$name")
      copied+="$name"$'\n'
    fi
    if [[ "$dep" != "@rpath/$name" ]]; then
      install_name_tool -change "$dep" "@rpath/$name" "$binary"
    fi
  done <<< "$deps"
done

# Xcode can put the Debug implementation and preview shim beside the launcher.
# Sign from the leaves inwards, then let Xcode sign the app with its entitlements.
for dylib in "$frameworks"/*.dylib "$macos"/*.dylib; do
  [[ ! -f "$dylib" ]] || codesign --force --sign - "$dylib" >/dev/null
done
for binary in "$@"; do
  [[ "$binary" == "$1" ]] || codesign --force --sign - "$macos/$binary" >/dev/null
done

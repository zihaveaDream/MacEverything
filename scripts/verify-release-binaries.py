#!/usr/bin/env python3
"""Check the selected Mach-O slice and its runtime requirements before packaging."""
import argparse
from pathlib import Path
import re
import subprocess
import sys


def load_commands(binary, arch):
    output = subprocess.check_output(
        ["otool", "-arch", arch, "-l", str(binary)], text=True, stderr=subprocess.STDOUT
    )
    commands = re.split(r"^Load command \d+\s*$", output, flags=re.MULTILINE)[1:]
    for block in commands:
        fields = {}
        for line in block.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2:
                fields[parts[0]] = parts[1]
        # An LC_BUILD_VERSION also contains a linker "version" field.
        if fields.get("cmd") == "LC_BUILD_VERSION":
            if fields.get("platform") not in ("1", "MACOS"):
                raise ValueError(f"{binary}: expected a macOS slice for {arch}")
            minimum = fields["minos"]
            break
        if fields.get("cmd") == "LC_VERSION_MIN_MACOSX":
            minimum = fields["version"]
            break
    else:
        raise ValueError(f"{binary}: missing macOS deployment target for {arch}")
    version = tuple(map(int, minimum.split(".")))
    if version + (0,) * (3 - len(version)) > (14, 0, 0):
        raise ValueError(f"{binary}: {arch} requires macOS {minimum}, release supports 14.0")
    return commands


def check_dependencies(binary, commands, bundle):
    for block in commands:
        name = re.search(r"^\s*name (.*?) \(offset \d+\)$", block, re.MULTILINE)
        if not name or "LC_ID_DYLIB" in block:
            continue
        path = name[1]
        if path.startswith(("/System/Library/", "/usr/lib/")):
            continue
        for token, base in (("@rpath/", bundle / "Contents/Frameworks"),
                            ("@loader_path/", binary.parent),
                            ("@executable_path/", bundle / "Contents/MacOS")):
            if path.startswith(token):
                target = (base / path[len(token):]).resolve()
                if bundle in target.parents and target.is_file():
                    break
        else:
            raise ValueError(f"{binary}: unresolved external dependency: {path}")


def verify(args):
    root = (args.deps or args.app).resolve()
    if args.deps:
        for file in ("include/re2/re2.h", "include/absl/base/config.h", "lib/libre2.dylib"):
            if not (root / file).is_file():
                raise ValueError(f"{root}: missing {file}")
        abseil = list((root / "lib").glob("libabsl*.dylib"))
        if not abseil:
            raise ValueError(f"{root}: missing Abseil dylibs")
        binaries = [root / "lib/libre2.dylib", *abseil]
    else:
        frameworks = root / "Contents/Frameworks"
        if not any(frameworks.glob("libre2*.dylib")):
            raise ValueError(f"{root}: missing embedded RE2")
        binaries = [root / "Contents/MacOS/MacEverything", root / "Contents/MacOS/MacEverythingMCP",
                    *frameworks.rglob("*.dylib"), *(root / "Contents/MacOS").glob("*.dylib")]
    for binary in sorted({p.resolve() for p in binaries}):
        commands = load_commands(binary, args.arch)
        if args.app:
            check_dependencies(binary, commands, root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=["arm64", "x86_64"])
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--deps", type=Path, help="prefix containing RE2 and Abseil")
    group.add_argument("--app", type=Path, help="finished app bundle")
    try:
        verify(parser.parse_args())
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"error: {error}")

#!/usr/bin/env python3
"""Check localization parity, format arguments and Xcode Swift source membership."""
from collections import Counter
from pathlib import Path
import plistlib
import re
import sys

root = Path(__file__).resolve().parent.parent
errors = []
string_line = re.compile(r'^\s*"((?:\\.|[^"\\])*)"\s*=\s*"((?:\\.|[^"\\])*)"\s*;', re.M)
format_arg = re.compile(r'%(?:\d+\$)?[-+0 #]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|ll|h|l|z|t|j)?([@a-zA-Z%])')
source_keys = set()
sources = list((root / 'MacEverything/App').glob('*.swift'))
for source in sources:
    source_keys.update(re.findall(r'L10n\.tr\("((?:\\.|[^"\\])*)"', source.read_text()))
for language in ('en', 'zh-Hans'):
    path = root / f'MacEverything/{language}.lproj/Localizable.strings'
    pairs = string_line.findall(path.read_text())
    keys = Counter(key for key, _ in pairs)
    errors.extend(f'{language}: duplicate {key}' for key, count in keys.items() if count > 1)
    errors.extend(f'{language}: missing {key}' for key in sorted(source_keys - keys.keys()))
    for key, value in pairs:
        args = lambda text: Counter(x for x in format_arg.findall(text) if x != '%')
        if args(key) != args(value): errors.append(f'{language}: format arguments differ for {key}')

project = (root / 'MacEverything.xcodeproj/project.pbxproj').read_text()
definitions = re.findall(r'^\s*([A-Z0-9]+) /\*.*?\*/ = \{', project, re.M)
errors.extend(f'Xcode: duplicate identifier {key}' for key, count in Counter(definitions).items() if count > 1)
for source in sources:
    match = re.search(r'([A-Z0-9]+) /\* ' + re.escape(source.name) + r' \*/ = \{isa = PBXFileReference;', project)
    if not match or not re.search(r'isa = PBXBuildFile; fileRef = ' + match[1] + r';', project):
        errors.append(f'Xcode: missing source registration for {source.name}')
for name in ('Info.plist', 'MacEverything.entitlements'):
    with (root / 'MacEverything' / name).open('rb') as file:
        plistlib.load(file)
if errors:
    print('\n'.join(errors), file=sys.stderr)
    sys.exit(1)
print(f'Resources: {len(source_keys)} localized keys in both languages; {len(sources)} Swift files registered; plists valid.')

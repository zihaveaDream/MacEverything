#!/usr/bin/env python3
"""Build isolated macOS Core checks. Never use the user's index or scan /."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "MacEverything/Core"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("normal", "address", "thread", "events"), default="normal")
    parser.add_argument("--re2", type=Path, default=Path("/opt/homebrew"))
    parser.add_argument("--arch", choices=("arm64", "x86_64"), help="select a matching local RE2 prefix")
    parser.add_argument("--jobs", type=int, choices=range(1, 7), default=3)
    parser.add_argument("--part", action="append", default=[])
    parser.add_argument("--all", action="store_true", help="run all registered groups with the project source as scan root")
    parser.add_argument("--build-only", action="store_true")
    args = parser.parse_args()
    if args.part and args.all:
        parser.error("use --all or --part")
    if args.mode == "events" and (args.part or args.all):
        parser.error("event instrumentation is for the isolated latency test")
    re2 = args.re2.resolve()
    tmp = ROOT / ".tmp"
    tmp.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=tmp, prefix="core-" + args.mode + "-"))
    print("Evidence", work, flush=True)
    os.environ["TMPDIR"] = str(work)
    (work / "tests").mkdir()
    (work / "build/Release").mkdir(parents=True)
    (work / "MacEverything").symlink_to(ROOT / "MacEverything")
    # Old tests mix literal synthetic /tmp paths with real temporary files.
    # Relocate only the fixture prefixes in a private copy of the test headers.
    for source in (ROOT / "tests").glob("*.h"):
        data = re.sub(r'"/tmp/(?=maceverything|test_|me-|nonexistent_dir_)',
                      lambda _: '"' + str(work) + "/", source.read_text())
        (work / "tests" / source.name).write_text(data)
    (work / "test_all.cpp").write_bytes((ROOT / "test_all.cpp").read_bytes())
    flags = ["clang++", "-std=c++20", "-fblocks", "-fobjc-arc", "-pthread",
             f"-I{ROOT}", f"-I{CORE}", f"-I{re2}/include"]
    if args.arch:
        flags.extend(["-arch", args.arch, "-mmacosx-version-min=14.0"])
    if args.mode in ("address", "thread"):
        flags.extend(["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=" + args.mode])
    else:
        flags.append("-O2")
    if args.mode == "events":
        flags.append("-DME_EVENT_TRACE")
    else:
        flags.append("-DME_VALIDATE_POSTINGS")
    links = [f"-L{re2}/lib", f"-Wl,-rpath,{re2}/lib", "-lre2",
             "-framework", "CoreServices", "-framework", "Foundation"]

    def run(argv, **options):
        subprocess.run(argv, cwd=work, check=True, **options)

    def compile_unit(path):
        obj = str(work / (path.name + ".o"))
        run([*flags, "-c", path, "-o", obj])
        return obj

    units = [work / "test_all.cpp", *sorted(CORE.glob("*.cpp")), *sorted(CORE.glob("*.mm"))]
    with ThreadPoolExecutor(args.jobs) as pool:
        objects = list(pool.map(compile_unit, units))
    run([*flags, *objects, *links, "-o", "test_all"])
    if args.mode != "events":
        run([*flags, ROOT / "MacEverything/CLI/daemon_main.cpp", *objects[1:], *links,
             "-o", "maceverything-daemon"])
        run([*flags, ROOT / "MacEverything/CLI/mcp_main.cpp", "-o", "build/Release/MacEverythingMCP"])
        for test in ("event_reconciliation", "content_restart"):
            run([*flags, "-fno-access-control", ROOT / f"tests/test_{test}.cpp",
                 *objects[1:], *links, "-o", test.replace("_", "-")])
    if args.build_only:
        return

    if args.mode == "events":
        failed = []
        for trial in range(5):
            for latency in (300, 100, 50):
                log = work / f"round-{trial+1}-{latency}.log"
                print(log, flush=True)
                env = dict(os.environ, ME_EVENT_LATENCY_MS=str(latency), ME_EVENT_BURST="1")
                with log.open("w") as out:
                    status = subprocess.run(["./test_all", "--part", "76"], cwd=work, env=env,
                                            stdout=out, stderr=subprocess.STDOUT).returncode
                if status:
                    failed.append(log.name)
        if failed:
            raise SystemExit(f"Failed event rounds: {failed}")
        return

    run(["./event-reconciliation"])
    run(["./content-restart"])
    selected = [item for part in args.part for item in ("--part", part)]
    if args.all:
        source = (work / "test_all.cpp").read_text()
        groups = sorted(set(re.findall(r'selectedParts\.count\("([0-9a-z]+)"\)', source)))
        selected = [item for part in groups for item in ("--part", part)]
    run(["./test_all", *(selected or ["--fast"]), str(ROOT / "MacEverything")])


if __name__ == "__main__":
    main()

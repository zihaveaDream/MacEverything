#!/usr/bin/env python3
"""Run the same isolated collector workloads against two macOS Core checkouts.

python3 benchmarks/bench_collector.py --a .tmp/perf53/trees/v1.5.52 --b .
Add --roots 1 16 128 for the expensive wide batch. --metrics enables optional
test-only counters. All raw samples, caches and logs are retained under --work.
"""
import argparse
import concurrent.futures
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
SUITES = ["first", "startup", "scoped", "recovery", "density", "queries"]
DENSITIES = [0, 1, 10, 100, 250, 500, 1000]  # per thousand of the 20,000 files


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def build(root, folder, args):
    core = root.resolve() / "MacEverything/Core"
    folder.mkdir(exist_ok=True)
    flags = ["clang++", "-std=c++20", "-O2", "-pthread", "-fblocks", "-fobjc-arc",
             f"-I{core}", f"-I{args.re2}/include"]
    if args.metrics:
        flags.append("-DME_COLLECTOR_METRICS")
    state = hashlib.sha256(str(flags).encode() + output("clang++", "--version").encode())
    for header in sorted(core.glob("*.h")):
        state.update(header.name.encode())
        state.update(header.read_bytes())

    def compile_unit(source):
        driver = source == HERE / "bench_collector.mm"
        digest = state.copy()
        digest.update(source.read_bytes())
        if driver:
            digest.update((HERE / "bench_local_startup.mm").read_bytes())
        obj = folder / (source.stem + "-" + digest.hexdigest()[:16] + ".o")
        if not obj.exists():
            temp = obj.with_suffix(".partial")
            subprocess.run(flags + (["-fno-access-control"] if driver else []) +
                           ["-c", source, "-o", temp], check=True)
            temp.replace(obj)
        return obj

    sources = sorted(core.glob("*.cpp")) + [core / "VolumeIndexManager.mm", HERE / "bench_collector.mm"]
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        objects = list(pool.map(compile_unit, sources))
    binary = folder / "bench_collector"
    subprocess.run(["clang++", *objects, f"-L{args.re2}/lib", f"-Wl,-rpath,{args.re2}/lib",
                    "-lre2", "-framework", "Foundation", "-framework", "CoreServices",
                    "-o", binary], check=True)
    return binary


def parse(raw):
    metrics = {key: float(value) for key, value in re.findall(
        r"^([a-zA-Z0-9_]+)=([-+0-9.eE]+)$", raw, re.MULTILINE)}
    for i, values in enumerate(re.findall(
            r"Reconciled \d+ root\(s\): enumeration (\S+)s, comparison and mutations (\S+)s", raw)):
        for key, value in zip(["enumeration", "comparison"], values):
            metrics[f"sync{i}_{key}_ms"] = float(value) * 1000
    for i, values in enumerate(re.findall(
            r"\(load (\S+)s, replay (\S+)s, reconcile (\S+)s, persist (\S+)s\)", raw)):
        for key, value in zip(["load", "replay", "reconcile", "persist"], values):
            metrics[f"sync{i}_{key}_ms"] = float(value) * 1000
    for i, value in enumerate(re.findall(r"Reconciliation: (\d+) changed paths", raw)):
        metrics[f"sync{i}_changes"] = int(value)
    return metrics


def summarize(rows):
    result = {}
    for case in sorted({row["case"] for row in rows}):
        samples = [r for r in rows if r["case"] == case and not r["warmup"]]
        if not samples:
            continue
        result[case] = {}
        for key in sorted(set.union(*(set(r["metrics"]) for r in samples))):
            entry = {}
            for side in "AB":
                values = sorted(r["metrics"][key] for r in samples
                                if r["side"] == side and key in r["metrics"])
                if values:
                    entry[side] = dict(n=len(values), median=statistics.median(values),
                                       min=values[0], max=values[-1],
                                       p95=values[math.ceil(len(values)*0.95)-1])
            if len(entry) == 2 and entry["B"]["median"]:
                entry["ratio"] = entry["A"]["median"] / entry["B"]["median"]
            result[case][key] = entry
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--a", type=Path, required=True)
    parser.add_argument("--b", type=Path, default=Path.cwd())
    parser.add_argument("--work", type=Path, default=Path(".tmp/perf53/bench53"))
    parser.add_argument("--re2", type=Path, default=Path("/opt/homebrew"))
    parser.add_argument("--suite", choices=SUITES, nargs="+", default=SUITES)
    parser.add_argument("--sizes", type=int, nargs="+", default=[21000, 100000, 1000000])
    parser.add_argument("--roots", type=int, nargs="+", default=[1, 16])
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--groups", type=int, default=5)
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--metrics", action="store_true")
    parser.add_argument("--smoke", action="store_true", help="one A and one B, no warmup")
    args = parser.parse_args()
    work = args.work.resolve()
    if not work.is_relative_to(Path.cwd() / ".tmp") or work == Path.cwd() / ".tmp":
        parser.error("--work must be a task directory under .tmp")
    if args.warmup < 0 or args.groups < 1:
        parser.error("invalid number of warmups or ABBA groups")
    (work / "compiler").mkdir(exist_ok=True, parents=True)
    os.environ["TMPDIR"] = str(work / "compiler")
    args.re2 = args.re2.resolve()
    roots = {"A": args.a.resolve(), "B": args.b.resolve()}
    binaries = {s: build(root, work / s, args) for s, root in roots.items()}
    if args.build_only:
        return

    out = Path(tempfile.mkdtemp(prefix="run-", dir=work))
    print(out, flush=True)
    info = dict(args=vars(args), host=output("sw_vers"), clang=output("clang++", "--version"),
                cpu=output("sysctl", "-n", "machdep.cpu.brand_string"),
                modified={s: output("git", "-C", root, "status", "--short", "--",
                                    "MacEverything/Core") for s, root in roots.items()},
                versions={s: output("git", "-C", root, "rev-parse", "HEAD") for s, root in roots.items()},
                binaries={s: hashlib.sha256(exe.read_bytes()).hexdigest() for s, exe in binaries.items()})
    (out / "environment.json").write_text(json.dumps(info, default=str, indent=2))
    prepare = output(binaries["A"], "prepare", work, *args.suite)
    (out / "prepare.log").write_text(prepare)
    fixture = Path(re.search("^fixture=(.*)$", prepare, re.MULTILINE).group(1))
    queries = json.loads((HERE / "test_queries.json").read_text())["categories"]
    (fixture / "queries.txt").write_text("".join(
        f"{q.get('trigram', 1)} {q['q']}\n" for category in queries for q in category["queries"]))
    cases = []
    for suite in args.suite:
        if suite == "scoped":
            cases.extend((suite, size, *args.roots) for size in args.sizes)
        elif suite == "density":
            cases.extend((suite, rate) for rate in DENSITIES)
        else:
            cases.append((suite,))
    order = "AB" if args.smoke else "AB" * args.warmup + "ABBA" * args.groups
    rows = []
    expected = {}
    for case in cases:
        name = "-".join(map(str, case))
        for i, side in enumerate(order):
            label = f"{len(rows):04d}-{side}"
            print(f"{len(rows)+1}/{len(order)*len(cases)} {name} {label}", flush=True)
            argv = [binaries[side], case[0], fixture, label, str(i // 2), *map(str, case[1:])]
            row = dict(case=name, side=side, warmup=not args.smoke and i < 2 * args.warmup,
                       label=label, load=os.getloadavg(), power=output("pmset", "-g", "batt"),
                       start=datetime.datetime.now().astimezone().isoformat())
            log = out / f"{label}-{name}.log"
            with log.open("w") as stream:
                status = subprocess.run(argv, stdout=stream, stderr=subprocess.STDOUT).returncode
            raw = log.read_text()
            row.update(exit=status, metrics=parse(raw))
            rows.append(row)
            with (out / "samples.jsonl").open("a") as stream:
                print(json.dumps(row), file=stream)
            if status or row["metrics"].get("checks_passed") != 1:
                raise SystemExit(f"sample failed, see {log}")
            if case[0] == "queries" and row["metrics"].get("queries") != sum(
                    len(category["queries"]) for category in queries):
                raise SystemExit(f"incomplete query set, see {log}")
            ids = re.findall(r"^\w+_ids=.*$", raw, re.MULTILINE)
            if ids != expected.setdefault(name, ids):
                raise SystemExit(f"query order mismatch, see {log}")
        (out / "summary.json").write_text(json.dumps(summarize(rows), indent=2))
    print(f"passed {len(rows)} samples: {out}", flush=True)


if __name__ == "__main__":
    main()

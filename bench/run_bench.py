#!/usr/bin/env python3
"""Reproduce the order book benchmark table with one command.

  python3 bench/run_bench.py data/itch/12302019.NASDAQ_ITCH50.gz

Builds the Release preset, decompresses the day once into data/bench/ (so
later runs read it quickly; reading is never timed anyway), runs every book
version, checks that all of them end the day with identical books, and writes
bench/results.md. Uses only the Python standard library.
"""

import argparse
import gzip
import json
import platform
import re
import shutil
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "dev"

VERSIONS = [
    ("ref", "Reference: `std::map` levels, `std::list` queues, `std::unordered_map` index"),
    ("flat", "Levels in a sorted vector, best price at the back (each level still holds a `std::list`)"),
    ("flat_pool", "+ pool allocator for list and index nodes"),
    ("compact", "Orders in one pooled array linked by index; levels become plain 32-byte structs"),
    ("ladder", "+ level data in stable slots that orders point to; executions and cancels skip the search"),
    ("ladder_hash", "+ open-addressing id index instead of `std::unordered_map`"),
]


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, text=True, **kw)


def build():
    run(["cmake", "--preset", "dev"], cwd=ROOT, stdout=subprocess.DEVNULL)
    run(["cmake", "--build", "--preset", "dev", "--target", "lob_bench"], cwd=ROOT,
        stdout=subprocess.DEVNULL)


def raw_copy(src: Path) -> Path:
    if not src.name.endswith(".gz"):
        return src
    dst = ROOT / "data" / "bench" / src.name[:-3]
    if not dst.exists():
        print(f"decompressing {src.name} to {dst.relative_to(ROOT)} (one time)", flush=True)
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_suffix(".partial")
        with gzip.open(src, "rb") as fin, open(tmp, "wb") as fout:
            shutil.copyfileobj(fin, fout, 16 << 20)
        tmp.rename(dst)
    return dst


def bench(path: Path, book: str, mode: str, max_messages: int):
    cmd = [str(BUILD / "lob_bench"), str(path), "--book", book, "--mode", mode]
    if max_messages:
        cmd += ["--max-messages", str(max_messages)]
    out = run(cmd, capture_output=True).stdout.strip().splitlines()[-1]
    return json.loads(out)


def machine():
    cpu = platform.processor()
    if sys.platform == "darwin":
        cpu = run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True).stdout.strip()
    elif Path("/proc/cpuinfo").exists():
        m = re.search(r"model name\s*:\s*(.+)", Path("/proc/cpuinfo").read_text())
        cpu = m.group(1) if m else cpu
    cache = (BUILD / "CMakeCache.txt").read_text()

    def var(name):
        m = re.search(rf"^{name}:[A-Z]+=(.*)$", cache, re.M)
        return m.group(1) if m else "?"

    compiler = run([var("CMAKE_CXX_COMPILER"), "--version"], capture_output=True).stdout.splitlines()[0]
    flags = " ".join(f for f in (var("CMAKE_CXX_FLAGS"), var("CMAKE_CXX_FLAGS_RELEASE")) if f)
    return dict(cpu=cpu, os=f"{platform.system()} {platform.release()}", compiler=compiler,
                flags=f"{flags} -std=c++20".strip())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input", help="ITCH 5.0 day file, .gz or raw")
    ap.add_argument("--repeats", type=int, default=3, help="throughput runs per version (median kept)")
    ap.add_argument("--max-messages", type=int, default=0, help="stop early, for a quick check")
    ap.add_argument("--out", default=str(ROOT / "bench" / "results.md"))
    args = ap.parse_args()

    build()
    src = Path(args.input).resolve()
    path = raw_copy(src)
    info = machine()

    rows = []
    for book, what in VERSIONS:
        tp = [bench(path, book, "throughput", args.max_messages) for _ in range(args.repeats)]
        lat = bench(path, book, "latency", args.max_messages)
        mps = statistics.median(r["msgs_per_sec"] for r in tp)
        rows.append(dict(book=book, what=what, mps=mps, runs=[r["msgs_per_sec"] for r in tp],
                         lat=lat, fingerprint=tp[0]["fingerprint"], errors=tp[0]["errors"],
                         messages=tp[0]["messages"], seconds=statistics.median(r["seconds"] for r in tp)))
        print(f"{book:15s} {mps / 1e6:6.2f} M msg/s  p50 {lat['p50_ns']} ns  p99 {lat['p99_ns']} ns  "
              f"p99.9 {lat['p999_ns']} ns  fingerprint {rows[-1]['fingerprint']}", flush=True)

    ref = rows[0]
    agree = all(r["fingerprint"] == ref["fingerprint"] and r["errors"] == 0 for r in rows)
    lines = [
        "# Order book benchmark",
        "",
        f"Input: `{src.name}`, {ref['messages']:,} messages, every stock, one book per stock.",
        f"CPU: {info['cpu']}. OS: {info['os']}.",
        f"Compiler: {info['compiler']}. Flags: `{info['flags']}`.",
        "",
        "Only decoding and book updates are timed; reading the file is not. Throughput is the "
        f"median of {args.repeats} runs. Latency is per order message (add, execute, cancel, "
        "delete, replace), timed in a separate run, so timer overhead is not in the throughput. "
        "The clock on this machine ticks every 41.7 ns, which limits latency resolution.",
        "",
        "| Version | Change | Messages/s | Speedup | p50 | p99 | p99.9 | Max |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for r in rows:
        l = r["lat"]
        lines.append(
            f"| `{r['book']}` | {r['what']} | {r['mps'] / 1e6:.2f} M | {r['mps'] / ref['mps']:.2f}x "
            f"| {l['p50_ns']} ns | {l['p99_ns']} ns | {l['p999_ns']} ns | {l['max_ns'] / 1000:.0f} us |")
    lines += [
        "",
        ("All versions ended the day with identical books (same fingerprint) and no rejected "
         "messages." if agree else "**Versions disagree: fingerprints or errors differ. "
         "Do not trust these numbers.**"),
        "",
        f"Reproduce: `python3 bench/run_bench.py data/itch/{src.name}`",
    ]
    Path(args.out).write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    sys.exit(0 if agree else 1)


if __name__ == "__main__":
    main()

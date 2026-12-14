#!/usr/bin/env python3
"""Summarise bench/results/*.csv into bench/results/SUMMARY.md (medians of repeats)."""
import csv
import os
import re
import statistics
import sys
from collections import defaultdict

R = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")


def rows(name):
    path = os.path.join(R, name)
    if not os.path.exists(path):
        return []
    with open(path, newline="") as f:
        return [r for r in csv.DictReader(f) if r.get("ops")]


def med(rs, key):
    return statistics.median(float(r[key]) for r in rs)


def group(rs, *keys):
    g = defaultdict(list)
    for r in rs:
        g[tuple(r[k] for k in keys)].append(r)
    return g


def fmt(x, d=0):
    return f"{x:,.{d}f}"


out = []
w = out.append

# ---------------------------------------------------------------- throughput
tp = group(rows("throughput.csv"), "mode", "op", "threads")
if tp:
    w("## 1. Throughput and latency vs. concurrent clients (4 KB files, 2 storage servers)\n")
    peaks = {}
    for op in ("read", "write", "mix"):
        threads = sorted({int(k[2]) for k in tp if k[1] == op})
        w(f"### {op}{' (80% read / 20% write)' if op == 'mix' else ''}\n")
        w("| clients | NFS ops/s | baseline ops/s | NFS ÷ baseline | NFS p50 / p99 (µs) | baseline p50 / p99 (µs) |")
        w("|---:|---:|---:|---:|---:|---:|")
        best = {"nfs": (0, 0), "seq": (0, 0)}
        for t in threads:
            n = tp.get(("nfs", op, str(t)), [])
            s = tp.get(("seq", op, str(t)), [])
            if not n or not s:
                continue
            no, so = med(n, "ops_per_sec"), med(s, "ops_per_sec")
            best["nfs"] = max(best["nfs"], (no, t))
            best["seq"] = max(best["seq"], (so, t))
            w(f"| {t} | {fmt(no)} | {fmt(so)} | {no / so:.2f}× | {fmt(med(n, 'p50_us'))} / {fmt(med(n, 'p99_us'))} "
              f"| {fmt(med(s, 'p50_us'))} / {fmt(med(s, 'p99_us'))} |")
        peaks[op] = best
        w("")
    w("**Peak throughput (best client count for each design):**\n")
    w("| workload | NFS peak | baseline peak | ratio |")
    w("|---|---:|---:|---:|")
    for op, b in peaks.items():
        (no, nt), (so, st) = b["nfs"], b["seq"]
        w(f"| {op} | {fmt(no)} ops/s @ {nt} clients | {fmt(so)} ops/s @ {st} clients | {no / so:.2f}× |")
    w("")

# ---------------------------------------------------------------- sizes
sz = group(rows("sizes.csv"), "mode", "op", "size")
if sz:
    w("## 2. Bandwidth for larger files (8 concurrent clients)\n")
    w("Reads come from the page cache over loopback, so read MB/s measures memory copies, not a network or disk; writes are limited by the VM disk.\n")
    w("| file size | op | NFS MB/s | baseline MB/s | ratio |")
    w("|---:|---|---:|---:|---:|")
    for size in sorted({int(k[2]) for k in sz}):
        for op in ("read", "write"):
            n, s = sz.get(("nfs", op, str(size))), sz.get(("seq", op, str(size)))
            if n and s:
                nm, sm = med(n, "mb_per_sec"), med(s, "mb_per_sec")
                label = f"{size // 1048576} MB" if size >= 1048576 else f"{size // 1024} KB"
                w(f"| {label} | {op} | {fmt(nm)} | {fmt(sm)} | {nm / sm:.2f}× |")
    w("")

# ---------------------------------------------------------------- storage-server scaling
sc = group(rows("ssscale.csv"), "num_ss", "op")
if sc:
    w("## 3. Spreading the same files over more storage servers (64 clients, 4 KB)\n")
    w("| storage servers | read ops/s | mix ops/s |")
    w("|---:|---:|---:|")
    for nss in sorted({int(k[0]) for k in sc}):
        r, m = sc.get((str(nss), "read")), sc.get((str(nss), "mix"))
        w(f"| {nss} | {fmt(med(r, 'ops_per_sec')) if r else '-'} | {fmt(med(m, 'ops_per_sec')) if m else '-'} |")
    w("")

# ---------------------------------------------------------------- metadata
mt = group(rows("meta.csv"), "mode", "threads")
if mt:
    w("## 4. Metadata operations (create + delete)\n")
    w("| clients | NFS ops/s | NFS p50 (µs) | baseline ops/s | baseline p50 (µs) |")
    w("|---:|---:|---:|---:|---:|")
    for t in sorted({int(k[1]) for k in mt}):
        n, s = mt.get(("nfs", str(t))), mt.get(("seq", str(t)))
        if n and s:
            w(f"| {t} | {fmt(med(n, 'ops_per_sec'))} | {fmt(med(n, 'p50_us'))} | {fmt(med(s, 'ops_per_sec'))} "
              f"| {fmt(med(s, 'p50_us'))} |")
    w("")

# ---------------------------------------------------------------- lookups
lk = rows("lookup.csv")
if lk:
    w("## 5. Naming-server lookups only (Zipf-skewed paths, 4,000 files; one run per row, so noisier)\n")
    w("| LRU capacity | clients | lookups/s | p50 (µs) | p99 (µs) | cache hit rate |")
    w("|---:|---:|---:|---:|---:|---:|")
    for r in lk:
        m = re.search(r"hit_rate=([\d.]+)%", r["hit_info"])
        w(f"| {r['cache']} | {r['threads']} | {fmt(float(r['ops_per_sec']))} | {fmt(float(r['p50_us']))} "
          f"| {fmt(float(r['p99_us']))} | {m.group(1) + '%' if m else '-'} |")
    w("")

# ---------------------------------------------------------------- integrity
ig = group(rows("integrity.csv"), "variant")
if ig:
    w("## 6. Data integrity under concurrent writes (32 clients, 16 hot 64 KB files, 50% writes; totals over 3 runs of 10 s)\n")
    w("| write strategy | ops | torn / cut-off reads | other errors | approx. share of reads torn |")
    w("|---|---:|---:|---:|---:|")
    names = {"ss": "temp file + rename (fixed)", "ss_inplace": "in-place truncate + write (first version)"}
    for v, rs in ig.items():
        ops = sum(int(r["ops"]) for r in rs)
        vf = sum(int(r["verify_fail"]) for r in rs)
        er = sum(int(r["errors"]) for r in rs)
        w(f"| {names.get(v[0], v[0])} | {fmt(ops)} | {fmt(vf)} | {fmt(er)} | {100 * vf / max(1, ops * 0.5):.2f}% |")
    w("")

# ---------------------------------------------------------------- micro
mpath = os.path.join(R, "micro.csv")
if os.path.exists(mpath):
    lines = [l.strip().split(",") for l in open(mpath) if l.strip()]
    lk_rows = [l for l in lines if l[0] == "lookup" and l[1] != "paths"]
    lru_rows = [l for l in lines if l[0] == "lru" and l[1] != "capacity"]
    w("## 7. Lookup data structure (single thread, in memory, one run)\n")
    w("| paths | trie lookup | linear scan | trie speedup | trie memory |")
    w("|---:|---:|---:|---:|---:|")
    for l in lk_rows:
        w(f"| {int(l[1]):,} | {l[2]} ns | {int(l[3]):,} ns | {l[4]}× | {l[6]} MB ({int(l[5]):,} nodes) |")
    w("\n| LRU capacity | hit rate (Zipf 0.99, 10k paths) | cost per lookup |")
    w("|---:|---:|---:|")
    for l in lru_rows:
        w(f"| {l[1]} | {l[2]}% | {l[3]} ns |")
    w("")

with open(os.path.join(R, "SUMMARY.md"), "w", encoding="utf-8") as f:
    f.write("# Benchmark results\n\n")
    f.write("Medians of 3 runs (4 s measured after 1 s warm-up) unless noted. Everything ran on one machine inside a "
            "Docker Desktop Linux VM (16 vCPUs, 8 GB), clients included, so absolute numbers are lower than bare "
            "metal; the comparisons are what matter. \"Baseline\" is a single-threaded server running the same "
            "file-handling code, one connection at a time.\n\n")
    f.write("\n".join(out))
print("\n".join(out))

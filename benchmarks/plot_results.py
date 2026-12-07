#!/usr/bin/env python3
"""Plots for a benchmark results directory produced by scripts/benchmark.sh.

usage: plot_results.py RESULTS_DIR [--latency-csv PATH]

Writes PNGs next to the JSON files. Only plots data that exists; never invents
values. Requires matplotlib (python3-matplotlib).
"""
import glob, json, os, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

d = sys.argv[1]
csv = None
if "--latency-csv" in sys.argv:
    csv = sys.argv[sys.argv.index("--latency-csv") + 1]

def save(fig, name):
    p = os.path.join(d, name)
    fig.tight_layout(); fig.savefig(p, dpi=120); plt.close(fig); print("wrote", p)

# Micro-benchmark percentiles
m = os.path.join(d, "micro.json")
if os.path.exists(m):
    j = json.load(open(m))
    keys = [k for k in j if isinstance(j[k], dict) and "p50" in j[k]]
    fig, ax = plt.subplots(figsize=(8, 4))
    for i, k in enumerate(keys):
        v = j[k]
        ax.plot([i] * 4, [v["p50"], v["p95"], v["p99"], v["max"]], "o-", label=k)
    ax.set_xticks(range(len(keys))); ax.set_xticklabels(keys, rotation=30, ha="right", fontsize=7)
    ax.set_yscale("log"); ax.set_ylabel("µs (ring: ns) — p50, p95, p99, max")
    ax.set_title("VoiceOS micro-benchmarks")
    save(fig, "micro.png")

# ASR RTF / WER per configuration
rows = []
for f in sorted(glob.glob(os.path.join(d, "asr-human-*.jsonl"))):
    L = [json.loads(x) for x in open(f) if x.strip()]
    s = [x for x in L if x.get("summary")]
    if s:
        rows.append((os.path.basename(f)[10:-6], s[0]["rtf"], s[0]["wer"], s[0]["load_ms"]))
if rows:
    fig, ax = plt.subplots(1, 2, figsize=(9, 3.5))
    ax[0].bar([r[0] for r in rows], [r[1] for r in rows]); ax[0].set_ylabel("real-time factor"); ax[0].tick_params(axis="x", rotation=45)
    ax[1].bar([r[0] for r in rows], [r[3] for r in rows]); ax[1].set_ylabel("cold model load (ms)"); ax[1].tick_params(axis="x", rotation=45)
    save(fig, "asr.png")

# End-to-end latency distribution from voiced's latency.csv
if csv and os.path.exists(csv):
    import csv as _csv
    vals = {"endpoint_ms": [], "asr_final_ms": [], "dispatch_ms": [], "operation_ms": [], "feedback_ms": []}
    for r in _csv.DictReader(open(csv)):
        for k in vals:
            try:
                v = float(r[k])
                if v >= 0: vals[k].append(v)
            except (KeyError, ValueError):
                pass
    fig, ax = plt.subplots(figsize=(8, 4))
    ax.boxplot([vals[k] for k in vals], labels=list(vals), showfliers=True)
    ax.set_ylabel("ms"); ax.set_title(f"Latency per stage (n={len(vals['dispatch_ms'])})")
    save(fig, "latency.png")

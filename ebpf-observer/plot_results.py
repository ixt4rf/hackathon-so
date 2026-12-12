#!/usr/bin/env python3
"""Plot observer output (*.json) into charts and a summary table.

Needs matplotlib:  sudo apt install python3-matplotlib
Usage:             ./plot_results.py [RESULTS_DIR [OUT_DIR]]
Defaults:          results/ and results/plots/
Report charts:     ./plot_results.py report-artefacts/results report-artefacts/plots
"""
import csv
import json
import re
import sys
from collections import Counter
from pathlib import Path

import matplotlib

matplotlib.use("Agg")  # write files, no window needed
import matplotlib.pyplot as plt

RESULTS = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent / "results"
OUT = Path(sys.argv[2]) if len(sys.argv) > 2 else RESULTS / "plots"
NAME = re.compile(r"(market-data|cpu-intensive|io-intensive)-(shm|unix|net)-(consumer|producer)(?:-(.+))?")
WORKLOADS = ["cpu-intensive", "io-intensive", "market-data"]
IPC_COLOR = {"shm": "#257de0", "unix": "#f47230", "net": "#00b894"}
ROLE_STYLE = {"consumer": "-", "producer": "--"}
BUCKETS = ["<10us", "<100us", "<1ms", "<10ms", ">=10ms"]
BUCKET_COLOR = ["#86b6ef", "#5598e7", "#2a78d6", "#1a5299", "#0d2f5e"]  # light = fast
# (field, axis label, scale); a metric no run has is left out
METRICS = [("syscall_count", "syscalls per sample", 1), ("fsync_count", "fsyncs per sample", 1),
           ("cpu_percent", "CPU %", 1), ("rss_bytes", "RSS (MiB)", 1 / 2**20),
           ("context_switches", "context switches per sample", 1),
           ("runnable_delay_ms", "waiting for a CPU (ms per sample)", 1),
           ("off_cpu_ms", "off-CPU (ms per sample)", 1), ("cpu_migrations", "CPU migrations per sample", 1),
           ("page_faults", "page faults per sample", 1), ("write_bytes", "written (KiB per sample)", 1 / 1024),
           ("read_bytes", "read (KiB per sample)", 1 / 1024)]


def load():
    runs = []
    for path in sorted(RESULTS.glob("*.json")):
        match = NAME.fullmatch(path.stem)
        if not match:
            print(f"skipped {path.name}: unknown file name")
            continue
        samples = []
        for line in path.read_text().splitlines():
            if '"event"' in line:
                continue  # thread start/exit, not a sample
            try:
                samples.append(json.loads(line))
            except json.JSONDecodeError:
                print(f"skipped a broken line in {path.name}")
        if not samples:
            print(f"skipped {path.name}: no samples")
            continue
        workload, ipc, role, tag = match.groups()
        hist = [sum(s["syscall_duration_histogram"][i] for s in samples) for i in range(len(BUCKETS))]
        total = sum(s["syscall_count"] for s in samples)
        assert total == sum(hist), f"{path.name}: syscall_count does not match the histogram"
        runs.append({"workload": workload, "ipc": ipc, "role": role, "samples": samples, "hist": hist,
                     "total": total, "label": f"{ipc} {role}" + (f" ({tag})" if tag else "")})
    return runs


def by_workload(runs):
    return [(w, [r for r in runs if r["workload"] == w]) for w in WORKLOADS if any(r["workload"] == w for r in runs)]


def panels(groups, title, **kwargs):
    fig, axes = plt.subplots(len(groups), 1, figsize=(9, 2.8 * len(groups)), squeeze=False,
                             layout="constrained", **kwargs)
    fig.suptitle(title)
    for ax, (workload, rows) in zip(axes[:, 0], groups):
        ax.set_title(workload, loc="left", fontsize=10)
        ax.set_yticks(range(len(rows)), [r["label"] for r in rows])
        ax.invert_yaxis()
        ax.spines[["top", "right"]].set_visible(False)
    return fig, zip(axes[:, 0], (rows for _, rows in groups))


def plot_totals(groups):
    fig, items = panels(groups, "Total syscalls per run (log scale)", sharex=True)
    for ax, rows in items:
        bars = ax.barh(range(len(rows)), [r["total"] for r in rows], height=0.6, color="#257de0")
        ax.bar_label(bars, labels=[str(r["total"]) for r in rows], padding=3, fontsize=8)
        ax.set_xscale("symlog")  # like log, but can show 0
        ax.margins(x=0.1)
    fig.savefig(OUT / "totals.png", dpi=150)


def plot_durations(groups):
    fig, items = panels(groups, "Share of syscalls by duration", sharex=True)
    for ax, rows in items:
        left = [0.0] * len(rows)
        for i, bucket in enumerate(BUCKETS):
            share = [100 * r["hist"][i] / r["total"] if r["total"] else 0 for r in rows]
            ax.barh(range(len(rows)), share, left=left, height=0.6, color=BUCKET_COLOR[i],
                    edgecolor="white", linewidth=0.8, label=bucket)
            left = [a + b for a, b in zip(left, share)]
        ax.set_xlim(0, 100)
        ax.set_xlabel("% of the run's syscalls")
    fig.legend(*fig.axes[0].get_legend_handles_labels(), loc="outside lower center", ncols=len(BUCKETS))
    fig.savefig(OUT / "durations.png", dpi=150)


def plot_timelines(groups):
    """One figure per workload, one panel per metric, one line per run."""
    for workload, rows in groups:
        if all(len(r["samples"]) < 3 for r in rows):
            continue  # too short to show anything over time; totals.png covers it
        # a metric that is missing or always 0 gets no panel
        metrics = [m for m in METRICS if any(s.get(m[0]) for r in rows for s in r["samples"])]
        fig, axes = plt.subplots(len(metrics), 1, figsize=(9, 2.2 * len(metrics)), sharex=True,
                                 squeeze=False, layout="constrained")
        fig.suptitle(f"{workload}: over time")
        for ax, (field, label, scale) in zip(axes[:, 0], metrics):
            for r in rows:
                start = r["samples"][0]["timestamp"]
                points = [(s["timestamp"] - start, s[field] * scale) for s in r["samples"] if field in s]
                if any(value for _, value in points):
                    ax.plot(*zip(*points), ROLE_STYLE[r["role"]], color=IPC_COLOR[r["ipc"]], linewidth=2,
                            marker="o" if len(points) < 3 else None, label=r["label"])
            ax.set_ylabel(label, fontsize=8)
            ax.grid(alpha=0.25)
            ax.spines[["top", "right"]].set_visible(False)
        axes[-1, 0].set_xlabel("seconds since the first sample")
        handles = {label: line for ax in axes[:, 0] for line, label in zip(*ax.get_legend_handles_labels())}
        fig.legend(handles.values(), handles.keys(), loc="outside lower center", ncols=3, fontsize=8)
        fig.savefig(OUT / f"timeline-{workload}.png", dpi=150)


def write_table(runs):
    with open(OUT / "summary.csv", "w", newline="") as f:
        out = csv.writer(f)
        out.writerow(["workload", "run", "samples", "syscalls", *BUCKETS, "top syscalls"])
        for r in runs:
            # empty for runs recorded before the per-syscall breakdown existed
            calls = Counter()
            for s in r["samples"]:
                for c in s.get("syscalls", []):
                    calls[c["name"]] += c["count"]
            top = " ".join(f"{name}:{count}" for name, count in calls.most_common(5))
            out.writerow([r["workload"], r["label"], len(r["samples"]), r["total"], *r["hist"], top])


def main():
    runs = load()
    if not runs:
        raise SystemExit(f"no usable results in {RESULTS}")
    OUT.mkdir(parents=True, exist_ok=True)
    groups = by_workload(runs)
    plot_totals(groups)
    plot_durations(groups)
    plot_timelines(groups)
    write_table(runs)
    print(f"{len(runs)} runs plotted into {OUT}")


if __name__ == "__main__":
    main()

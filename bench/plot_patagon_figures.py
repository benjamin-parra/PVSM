#!/usr/bin/env python3
"""Render the PVSM README figures from the canonical Patagon CSVs.

Reads the five CSVs in ``results/patagon/`` (tracked) and writes PNGs into
``results/figures/`` (tracked). Self-contained: only needs matplotlib. Run with::

    python bench/plot_patagon_figures.py

The palette is Okabe-Ito based, validated colorblind-safe and >=3:1 contrast on a
white surface. PVSM (and its merge tree) is the highlight hue; competitors are
distinct but recessive, and the highlight is carried by line weight, not by
desaturating the others.
"""
import csv
import os
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import ScalarFormatter, NullFormatter

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "results", "patagon")
OUT = os.path.join(HERE, "results", "figures")
os.makedirs(OUT, exist_ok=True)

HW = "AMD EPYC 9534  ·  64 cores  ·  AVX-512 (AVX3_DL)  ·  12 mem channels"

PRETTY = {
    "pvsm": "PVSM", "ips4o": "ips4o", "gnu_parallel": "GNU parallel",
    "std_par_unseq": "std::sort (par_unseq)", "tbb": "TBB parallel_sort",
    "std_sort": "std::sort (serial)", "ska_copy": "ska_sort (serial)",
    "vqsort": "vqsort / Highway (serial)",
    # merge kernels
    "tree": "VMM merge tree", "tournament": "heap / priority-queue",
    "pairwise_merge": "pairwise std::merge", "re_sort_vqsort": "re-sort (concat + vqsort)",
    "copy_vqsort": "re-sort (concat + vqsort)",
}
COLOR = {
    "pvsm": "#0072B2", "gnu_parallel": "#009E73", "ips4o": "#D55E00",
    "std_par_unseq": "#9C4E8A", "tbb": "#B26F00",
    "vqsort": "#555555", "std_sort": "#8a8a8a", "ska_copy": "#a8a29e",
    # merge kernels (tree shares PVSM's blue; re-sort shares the green)
    "tree": "#0072B2", "tournament": "#D55E00", "pairwise_merge": "#9C4E8A",
    "re_sort_vqsort": "#009E73", "copy_vqsort": "#009E73",
}
INK, MUTED, FAINT = "#1a1a1a", "#555555", "#999999"

plt.rcParams.update({
    "font.size": 12, "axes.titlesize": 15, "axes.labelsize": 12.5,
    "axes.edgecolor": "#444", "axes.linewidth": 0.9,
    "figure.facecolor": "white", "axes.facecolor": "white",
    "savefig.facecolor": "white", "font.family": "DejaVu Sans",
})


def load(fn):
    with open(os.path.join(SRC, fn), newline="") as f:
        return list(csv.DictReader(f))


def fmt_n(n):
    if n == 268435456:
        return "256M"
    if n >= 1_000_000:
        return f"{n // 1_000_000}M"
    return f"{n // 1000}K"


PAR = ["pvsm", "ips4o", "gnu_parallel", "std_par_unseq", "tbb"]  # fixed identity order


def _line(ax, xs, ys, key, highlight=False):
    ax.plot(xs, ys, marker="o", color=COLOR[key],
            linewidth=3.4 if highlight else 1.9, markersize=9 if highlight else 6,
            markeredgecolor="white", markeredgewidth=0.6,
            label=PRETTY[key], zorder=6 if highlight else 3)


def _logaxes(ax, xticks, xlabels, yticks, xbase=10):
    ax.set_xscale("log", base=xbase); ax.set_yscale("log")
    ax.set_xticks(xticks); ax.set_xticklabels(xlabels)
    ax.set_yticks(yticks)
    ax.get_yaxis().set_major_formatter(ScalarFormatter())
    ax.yaxis.set_minor_formatter(NullFormatter())
    ax.grid(True, which="major", color="#e8e8e8", linewidth=0.8)
    ax.set_axisbelow(True)


def hbars(ax, labels, vals, colors, log, xlabel, hi, annot):
    y = range(len(labels))
    b = ax.barh(y, vals, color=colors, edgecolor="#222", linewidth=0.6, zorder=3)
    b[hi].set_edgecolor("#08243d"); b[hi].set_linewidth(1.8)
    ax.set_yticks(list(y)); ax.set_yticklabels(labels); ax.invert_yaxis()
    ax.grid(axis="x", color="#e2e2e2", linewidth=0.7, zorder=0); ax.set_axisbelow(True)
    ax.set_title("log scale" if log else "linear scale", fontsize=12.5, color=MUTED, pad=6)
    ax.set_xlabel(xlabel)
    xmax = max(vals)
    if log:
        ax.set_xscale("log")
    for i, v in enumerate(vals):
        xpad = v * 1.35 if log else v + xmax * 0.012
        ax.text(xpad, i, annot[i], va="center", ha="left", fontsize=10.5,
                color=INK, fontweight="bold" if i == hi else "normal")
    ax.set_xlim(right=(xmax * 6 if log else xmax * 1.24))
    if log:
        ax.set_xlim(left=min(vals) * 0.55)


# ------------------------------------------------------------------ 1. throughput vs N
def fig_throughput_vs_n(thr):
    d = defaultdict(dict)
    for x in thr:
        if x["dtype"] == "i32" and int(x["threads"]) == 64:
            d[x["algo"]][int(x["n"])] = float(x["ns_per_elem"])
    Ns = sorted(d["pvsm"])

    fig, ax = plt.subplots(figsize=(9.8, 5.9))
    for a in PAR:
        _line(ax, Ns, [d[a][n] for n in Ns], a, highlight=(a == "pvsm"))
    _logaxes(ax, Ns, [fmt_n(n) for n in Ns], [0.1, 0.2, 0.5, 1, 2, 5, 10, 20])
    ax.set_xlabel("number of keys  (N, log)")
    ax.set_ylabel("nanoseconds per element  (log, lower is better ↓)")
    ax.axvspan(3e5, 1e6, color="#0072B2", alpha=0.06, zorder=0)
    ax.text(5.5e5, 15, "PVSM overtakes\nthe field here", ha="center", va="top",
            fontsize=9.3, color="#0a4c73")
    pv = d["pvsm"]
    ax.annotate(f"{pv[1000000]:.2f} ns", (1e6, pv[1000000]), textcoords="offset points",
                xytext=(0, -15), ha="center", fontsize=9.5, fontweight="bold", color=COLOR["pvsm"])
    ax.annotate(f"min {pv[30000000]:.3f} ns", (3e7, pv[30000000]), textcoords="offset points",
                xytext=(0, -16), ha="center", fontsize=9.5, fontweight="bold", color=COLOR["pvsm"])
    ax.set_xlim(8e4, 4e8)
    ax.legend(loc="upper right", frameon=True, framealpha=0.95, fontsize=10.2)
    fig.suptitle("Throughput vs. problem size — i32 keys, 64 threads",
                 fontsize=15.5, fontweight="bold", y=0.985)
    fig.text(0.5, 0.928,
             "Fixed tree/bucket setup amortizes as N grows.\n"
             "PVSM overtakes near ~300K–1M, leads up to ~5.5× over the nearest rival (~2.8× at 256M).",
             ha="center", va="top", fontsize=9.6, color=MUTED, linespacing=1.45)
    fig.text(0.5, 0.006, f"Source: bench/results/patagon/throughput_vs_competidores.csv  ·  {HW}",
             ha="center", fontsize=8.2, color=FAINT)
    fig.tight_layout(rect=[0, 0.02, 1, 0.86])
    fig.savefig(os.path.join(OUT, "throughput.png"), dpi=150)
    plt.close(fig)


# ------------------------------------------------------------------ 2. parallel scaling
def fig_scaling(thr):
    N = 30000000
    ser = ["vqsort", "std_sort"]
    short = {"vqsort": "vqsort (serial)", "std_sort": "std::sort (serial)"}
    curves = defaultdict(dict)
    for r in thr:
        if r["dtype"] == "i32" and int(r["n"]) == N:
            curves[r["algo"]][int(r["threads"])] = float(r["ns_per_elem"])

    fig, ax = plt.subplots(figsize=(9.8, 5.9))
    for a in PAR:
        ts = sorted(curves[a])
        _line(ax, ts, [curves[a][t] for t in ts], a, highlight=(a == "pvsm"))
    for a in ser:
        v = curves[a][1]
        ax.axhline(v, color=COLOR[a], linestyle=(0, (5, 3)), linewidth=1.5, zorder=2)
        ax.text(1.02, v, f"{short[a]}: {v:.2f}", va="bottom", ha="left",
                fontsize=9.3, color=COLOR[a], zorder=7,
                bbox=dict(boxstyle="round,pad=0.18", fc="white", ec="none", alpha=0.9))
    _logaxes(ax, [1, 2, 4, 8, 16, 32, 64], ["1", "2", "4", "8", "16", "32", "64"],
             [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100], xbase=2)
    ax.set_xlabel("threads  (log)")
    ax.set_ylabel("nanoseconds per element  (log, lower is better ↓)")
    p64 = curves["pvsm"][64]
    ax.annotate(f"{p64:.3f} ns @ 64t", (64, p64), textcoords="offset points",
                xytext=(-8, -15), ha="right", fontsize=10, fontweight="bold", color=COLOR["pvsm"])
    ax.set_xlim(0.9, 78)
    ax.legend(loc="upper right", frameon=True, framealpha=0.95, fontsize=10.2)
    fig.suptitle("Parallel scaling — 30M i32 keys, 1→64 threads",
                 fontsize=15.5, fontweight="bold", y=0.985)
    fig.text(0.5, 0.912, "Serial PVSM already rivals vqsort; with threads it stays the fastest line throughout.",
             ha="center", fontsize=9.6, color=MUTED)
    fig.text(0.5, 0.006, "Source: bench/results/patagon/throughput_vs_competidores.csv  ·  dashed = serial baselines (no parallel scheme)  ·  AMD EPYC 9534, 64c, AVX-512",
             ha="center", fontsize=8.0, color=FAINT)
    fig.tight_layout(rect=[0, 0.02, 1, 0.885])
    fig.savefig(os.path.join(OUT, "scaling.png"), dpi=150)
    plt.close(fig)


# ------------------------------------------------------------------ 3. energy per element
def fig_energy(ener):
    rows = [r for r in ener if r["dtype"] == "i32"
            and int(r["n"]) == 20000000 and int(r["threads"]) == 64]
    rows.sort(key=lambda r: float(r["nj_per_elem"]))
    algos = [r["algo"] for r in rows]
    nj = [float(r["nj_per_elem"]) for r in rows]
    labels = [PRETTY[a] for a in algos]
    colors = [COLOR[a] for a in algos]
    hi = algos.index("pvsm")
    abs_annot = [f"{v:.0f} nJ" for v in nj]
    ratio_annot = [f"{v / nj[hi]:.1f}× more" if i != hi else "baseline" for i, v in enumerate(nj)]

    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12.4, 4.3))
    hbars(a1, labels, nj, colors, False, "energy per element  (nanojoules, lower is better ↓)", hi, abs_annot)
    hbars(a2, ["" for _ in labels], nj, colors, True, "energy per element  (log)", hi, ratio_annot)
    fig.suptitle("Energy per element vs. the parallel field — 20M i32 keys, 64 threads",
                 fontsize=15.5, fontweight="bold", y=0.99)
    fig.text(0.5, 0.905,
             f"Same numbers, two scales: linear shows the everyday gap, log the full spread — PVSM uses {nj[1] / nj[hi]:.1f}–{nj[-1] / nj[hi]:.0f}× less energy.   RAPL package.",
             ha="center", fontsize=10.2, color=MUTED)
    fig.tight_layout(rect=[0, 0.02, 1, 0.90])
    fig.text(0.5, 0.006, "Source: bench/results/patagon/energia_rapl.csv", ha="center", fontsize=8.2, color=FAINT)
    fig.savefig(os.path.join(OUT, "energy.png"), dpi=150)
    plt.close(fig)


# ------------------------------------------------------------------ 4. distributions
def fig_distributions(dist):
    ORDER = ["uniform", "normal", "exponential", "lognormal", "pareto",
             "sorted", "reversed", "sawtooth", "skewed75_25"]
    LABEL = {"skewed75_25": "skewed\n75/25"}
    d = defaultdict(dict)
    for x in dist:
        if x["dtype"] == "i32":
            d[x["dist"]][x["algo"]] = float(x["ns_per_elem"])
    dists = [di for di in ORDER if di in d]
    pv = [d[di]["pvsm"] for di in dists]
    ip = [d[di]["ips4o"] for di in dists]

    # x positions with a gap between the i.i.d. block (first 5) and the structured block
    xs, gap = [], 0.6
    for i in range(len(dists)):
        xs.append(i + (gap if i >= 5 else 0))
    w = 0.4

    fig, ax = plt.subplots(figsize=(11.0, 5.4))
    ax.bar([x - w / 2 for x in xs], pv, w, color=COLOR["pvsm"], edgecolor="#08243d",
           linewidth=0.7, label="PVSM", zorder=3)
    ax.bar([x + w / 2 for x in xs], ip, w, color=COLOR["ips4o"], edgecolor="#222",
           linewidth=0.5, label="ips4o", zorder=3)
    # PVSM flatness band
    ax.axhspan(min(pv), max(pv), color=COLOR["pvsm"], alpha=0.10, zorder=0)
    ax.text(xs[-1] + 0.5, (min(pv) + max(pv)) / 2, f"PVSM flat\n{min(pv):.2f}–{max(pv):.2f} ns",
            va="center", ha="left", fontsize=9, color="#0a4c73")
    # ratio labels above each ips4o bar
    for x, p, q in zip(xs, pv, ip):
        ax.text(x + w / 2, q + 0.03, f"{q / p:.1f}×", ha="center", va="bottom",
                fontsize=8.5, color=MUTED)
    # i.i.d. | structured divider + group labels
    mid = (xs[4] + xs[5]) / 2
    ax.axvline(mid, color="#bbb", linestyle=(0, (4, 3)), linewidth=1.2, zorder=1)
    ax.text((xs[0] + xs[4]) / 2, max(ip) * 1.18, "i.i.d.", ha="center", fontsize=10.5,
            color="#333", style="italic")
    ax.text((xs[5] + xs[-1]) / 2, max(ip) * 1.18, "structured", ha="center", fontsize=10.5,
            color="#333", style="italic")
    ax.set_xticks(xs)
    ax.set_xticklabels([LABEL.get(di, di) for di in dists], fontsize=10)
    ax.set_ylabel("nanoseconds per element  (lower is better ↓)")
    ax.set_ylim(0, max(ip) * 1.40)
    ax.set_xlim(xs[0] - 0.8, xs[-1] + 1.7)
    ax.grid(axis="y", color="#e8e8e8", linewidth=0.8); ax.set_axisbelow(True)
    ax.legend(loc="upper left", frameon=True, framealpha=0.95, fontsize=10.5)
    fig.suptitle("Robustness across input distributions — 10M i32 keys, 32 threads",
                 fontsize=15.3, fontweight="bold", y=0.99)
    fig.text(0.5, 0.935,
             "PVSM barely moves (1.16× spread) — the pivot guard keeps sorted / reversed / skewed from degrading it.\n"
             "ips4o speeds up on ordered input, yet PVSM stays 3.1–5.4× faster throughout.",
             ha="center", va="top", fontsize=9.3, color=MUTED, linespacing=1.4)
    fig.text(0.5, 0.006, "Source: bench/results/patagon/distribuciones.csv  ·  i64 / f64 follow the same shape (~3× lead)",
             ha="center", fontsize=8.2, color=FAINT)
    fig.tight_layout(rect=[0, 0.02, 1, 0.86])
    fig.savefig(os.path.join(OUT, "distributions.png"), dpi=150)
    plt.close(fig)


# ------------------------------------------------------------------ 5. merge kernels
def fig_merge_kernels(merge, fusion):
    # left: vs number of runs K, at 1M total
    dk = defaultdict(dict)
    for x in merge:
        if x["dtype"] == "i32":
            dk[x["algo"]][int(x["K"])] = float(x["ns_per_elem"])
    Ks = sorted(dk["tree"])
    left_algos = ["tree", "tournament", "pairwise_merge", "re_sort_vqsort"]
    # right: vs total N, at K=64
    dn = defaultdict(dict)
    for x in fusion:
        if x["dtype"] == "i32" and int(x["K"]) == 64:
            dn[x["algo"]][int(x["n"])] = float(x["ns_per_elem"])
    Ns = sorted(dn["tree"])
    right_algos = ["tree", "copy_vqsort"]

    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12.6, 5.2))

    for a in left_algos:
        _line(a1, Ks, [dk[a][k] for k in Ks], a, highlight=(a == "tree"))
    _logaxes(a1, Ks, [str(k) for k in Ks], [0.5, 1, 2, 5, 10, 20, 50], xbase=2)
    a1.set_xlabel("number of sorted runs merged  (K, at 1M elements)")
    a1.set_ylabel("nanoseconds per element  (log, lower is better ↓)")
    a1.set_title("vs. number of runs", fontsize=12.5, color=MUTED, pad=6)
    a1.legend(loc="upper left", frameon=True, framealpha=0.95, fontsize=9.8)

    for a in right_algos:
        _line(a2, Ns, [dn[a][n] for n in Ns], a, highlight=(a == "tree"))
    _logaxes(a2, [n for n in Ns if fmt_n(n)[-1] in "KM"],
             [fmt_n(n) for n in Ns if fmt_n(n)[-1] in "KM"], [1, 2, 3, 5])
    a2.set_xlabel("total elements  (K = 64 runs)")
    a2.set_title("vs. problem size", fontsize=12.5, color=MUTED, pad=6)
    # crossover marker
    a2.axvspan(1e5, 3e5, color="#0072B2", alpha=0.06, zorder=0)
    a2.text(1.7e5, 4.6, "tree wins\npast here", ha="center", va="top", fontsize=8.8, color="#0a4c73")
    a2.legend(loc="lower right", frameon=True, framealpha=0.95, fontsize=9.8)

    fig.suptitle("Why a merge tree — VMM vs. the merge alternatives  (i32, single thread)",
                 fontsize=15.0, fontweight="bold", y=0.985)
    fig.text(0.5, 0.918,
             "Left: heap and pairwise blow up as runs multiply; the VMM tree stays cheap. "
             "Right: re-sort wins in cache, but the tree is size-invariant and wins at scale.",
             ha="center", fontsize=9.4, color=MUTED)
    fig.text(0.5, 0.006,
             "Source: merge_kernels_K_1M.csv + fusion_arbol_vs_mover_vqsort_NxK.csv  ·  gnu_multiway_merge (scalar loser-tree) behaves like the heap curve",
             ha="center", fontsize=8.0, color=FAINT)
    fig.tight_layout(rect=[0, 0.02, 1, 0.89])
    fig.savefig(os.path.join(OUT, "merge_kernels.png"), dpi=150)
    plt.close(fig)


def main():
    thr = load("throughput_vs_competidores.csv")
    fig_throughput_vs_n(thr)
    fig_scaling(thr)
    fig_energy(load("energia_rapl.csv"))
    fig_distributions(load("distribuciones.csv"))
    fig_merge_kernels(load("merge_kernels_K_1M.csv"),
                      load("fusion_arbol_vs_mover_vqsort_NxK.csv"))
    print("wrote 5 figures ->", OUT)


if __name__ == "__main__":
    main()

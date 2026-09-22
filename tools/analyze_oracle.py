#!/usr/bin/env python3
"""A2: oracle tables + auto-B rule evaluation from tools/probe_results/oracle_<host>*.csv.

    python3 tools/analyze_oracle.py [--md out.md]

Later files override earlier ones for the same (type, n, T, B) point (re-runs of crashed
slices are written to oracle_<host>_<suffix>.csv). Loss of a rule = t(rule's B) / t(oracle
best) - 1, both best-of-5 sort-only. A rule whose B was not measured is reported as "n/m".
"""
import argparse, csv, glob, math, os, collections

HERE = os.path.dirname(os.path.abspath(__file__))
RES = os.path.join(HERE, "probe_results")
# machine facts the rules may use (channels = populated DRAM channels; l3tot/l3 from cpuinfo)
MACH = {
    # sharers = logical processors per L3 instance (cpuinfo l3->processor_count)
    "local":   dict(ch=2,  l3tot=32 << 20,  l3=32 << 20, cores=6,   sharers=12),
    "logen":   dict(ch=8,  l3tot=128 << 20, l3=32 << 20, cores=32,  sharers=8),
    "patagon": dict(ch=12, l3tot=512 << 20, l3=32 << 20, cores=128, sharers=8),
}
SIZE = {"int32": 4, "int64": 8}


def p2(x):
    return max(2, 1 << max(0, math.ceil(math.log2(max(1, x)))))


def load():
    t = collections.defaultdict(dict)     # (host,type,n,T) -> {B: ms}
    vq = {}                               # (host,type,n) -> ms
    auto = collections.defaultdict(dict)  # (host,type,n,T) -> {method: B}; "shipped": (B, ms)
    for host in MACH:
        files = sorted(glob.glob(os.path.join(RES, f"oracle_{host}.csv"))) + \
                sorted(glob.glob(os.path.join(RES, f"oracle_{host}_*.csv")))
        for f in files:
            if f.endswith("_paired.csv"):   # auto vs oracle-best in one run: paired_section
                continue
            for r in csv.DictReader(open(f)):
                if r["host"] in ("host", None) or r.get("method") is None:
                    continue
                k = (host, r["type"], int(r["n"]), int(r["T"]))
                if r["method"] == "pvsm":
                    t[k][int(r["B"])] = float(r["best_ms"])
                elif r["method"] == "vqsort1":
                    vq[k[:3]] = float(r["best_ms"])
                elif r["method"] == "auto":   # the library's auto entry as compiled (new policy)
                    auto[k]["shipped"] = (int(r["B"]), float(r["best_ms"]))
                elif r["method"].startswith("auto"):
                    auto[k]["cur2ch" if r["method"] == "auto2ch" else "curCh"] = int(r["B"])
    return t, vq, auto


def current(host, s, n, T, ch):
    m = MACH[host]
    rich = min(1.0, max(0.0, (ch - 2) / 6.0))
    share = max(1, int(T * rich + 0.5))
    budget = max(m["l3tot"] // share, s)
    return p2(min(max(T, -(-n * s // budget)), 512))


def rules():
    """name -> f(host, s, n, T) -> B (power of two, >= 2)."""
    R = {}
    R["current @2ch (shipped default)"] = lambda h, s, n, T: current(h, s, n, T, 2)
    R["current @real ch"] = lambda h, s, n, T: current(h, s, n, T, MACH[h]["ch"])
    R["B=T"] = lambda h, s, n, T: p2(T)
    R["B=2T"] = lambda h, s, n, T: p2(2 * T)
    for X in (4, 8, 16):
        R[f"B=T; 2T if ch>2 and n*s > {X}*L3tot"] = (
            lambda X: lambda h, s, n, T: p2(2 * T) if MACH[h]["ch"] > 2 and n * s > X * MACH[h]["l3tot"] else p2(T))(X)
    for blk in (4, 8, 16):
        R[f"B=max(T, n*s/{blk}MB) if ch>2 and T>1, else T"] = (
            lambda blk: lambda h, s, n, T: p2(max(T, n * s / (blk << 20))) if MACH[h]["ch"] > 2 and T > 1 else p2(T))(blk)
        R[f"B=max(T, n*s/{blk}MB) if T>=ch, else T"] = (
            lambda blk: lambda h, s, n, T: p2(max(T, n * s / (blk << 20))) if T >= MACH[h]["ch"] and MACH[h]["ch"] > 2 else p2(T))(blk)
    # balance(T): smallest power of two B >= T whose static schedule of B blocks over T
    # threads has at most 1/8 round imbalance (ceil(B/T) * T / B <= 9/8); = T for pow2 T.
    def bal(T, eps=0.125):
        B = p2(T)
        while -(-B // T) * T / B > 1 + eps:
            B *= 2
        return B
    blkf = lambda h, s, n: n * s / (MACH[h]["l3"] / 4)
    R["T=1 -> 1; bal(T)"] = lambda h, s, n, T: 1 if T == 1 else bal(T)
    R["T=1 -> 1; max(bal(T), n*s/(L3/4))"] = lambda h, s, n, T: 1 if T == 1 else min(256, max(bal(T), p2(blkf(h, s, n))))
    R["T=1 -> 1; ch>2: max(bal, n*s/(L3/4)); else bal"] = (
        lambda h, s, n, T: 1 if T == 1 else (min(256, max(bal(T), p2(blkf(h, s, n)))) if MACH[h]["ch"] > 2 else bal(T)))
    for k in (2, 4):
        R[f"T=1 -> 1; T>={k}: max(bal, n*s/(L3/4)); else bal"] = (
            lambda k: lambda h, s, n, T: 1 if T == 1 else (min(256, max(bal(T), p2(blkf(h, s, n)))) if T >= k else bal(T)))(k)
        R[f"T=1 -> 1; max(bal, min({k * 4}T, n*s/(L3/4)))"] = (
            lambda k: lambda h, s, n, T: 1 if T == 1 else min(256, max(bal(T), p2(min(4 * k * T, blkf(h, s, n))))))(k)
    # per-thread L3 share: threads of this run that share one L3 instance (close binding)
    share = lambda h, T: MACH[h]["l3"] / min(T, MACH[h]["sharers"])
    for c in (1, 2, 4):
        R[f"T=1 -> 1; max(bal, n*s/({c}*L3/min(T,sharers)))"] = (
            lambda c: lambda h, s, n, T: 1 if T == 1 else min(256, max(bal(T), p2(n * s / (c * share(h, T))))))(c)
    for g in (3, 4):
        R[f"T=1 -> 1; max(4, bal, [T>={g}] n*s/(2*L3/min(T,sharers)))"] = (
            lambda g: lambda h, s, n, T: 1 if T == 1 else
            min(256, max(4, bal(T), p2(n * s / (2 * share(h, T))) if T >= g else 0)))(g)
    # T == 1 -> B = 1 (base sort + memcpy, no merge), otherwise the rule
    R["B=T; T=1 -> 1"] = lambda h, s, n, T: 1 if T == 1 else p2(T)
    for blk in ("L3/4",):
        R[f"T=1 -> 1; ch>2 -> max(T, n*s/({blk})); else T"] = (
            lambda h, s, n, T: 1 if T == 1 else
            (min(256, p2(max(T, n * s / (MACH[h]["l3"] / 4)))) if MACH[h]["ch"] > 2 else p2(T)))
    return R


def paired_section(w):
    rows = []
    for host in MACH:
        f = os.path.join(RES, f"oracle_{host}_paired.csv")
        if not os.path.exists(f):
            continue
        cur = {}
        for r in csv.DictReader(open(f)):
            if r["host"] == "host" or r["method"] not in ("auto", "pvsm"):
                continue
            k = (host, r["type"], int(r["n"]), int(r["T"]))
            cur.setdefault(k, {})[r["method"]] = (int(r["B"]), float(r["best_ms"]))
        rows += [(k, v) for k, v in sorted(cur.items()) if len(v) == 2]
    if not rows:
        return
    w("\n### Paired validation: shipped auto vs the oracle-best B, same invocation\n")
    w("Each line is one `oracle` invocation measuring B=0 (auto) and the oracle's best B back to back "
      "(best-of-5 each), which removes the run-to-run drift of the shared node.\n")
    w("| host | type | n | T | auto B | auto ms | oracle B | oracle-B ms | auto vs oracle-B |")
    w("|---|---|---|---|---|---|---|---|---|")
    worst = collections.defaultdict(float)
    for k, v in rows:
        (ba, ta), (bo, to) = v["auto"], v["pvsm"]
        worst[k[0]] = max(worst[k[0]], ta / to - 1)
        w(f"| {k[0]} | {k[1]} | 2^{int(math.log2(k[2]))} | {k[3]} | {ba} | {ta:.1f} | {bo} | {to:.1f} | {100 * (ta / to - 1):+.1f}% |")
    w("")
    w("worst: " + ", ".join(f"{h} {100 * x:+.1f}%" for h, x in worst.items()) + "\n")


def shipped_section(t, auto, w):
    ks = sorted(k for k in auto if "shipped" in auto[k] and k in t)
    if not ks:
        return
    w("\n### New policy as shipped: PVSM::sort(in, out, n) auto entry, measured\n")
    w("Built with -DPVSM_MEM_CHANNELS=<real>; separate run (oracle_<host>_auto.csv), best-of-5. "
      "`vs oracle` = shipped time / oracle best - 1 (different runs, so ±2-3% is run-to-run noise).\n")
    w("| host | type | n | T | shipped B | shipped ms | oracle B | oracle ms | vs oracle |")
    w("|---|---|---|---|---|---|---|---|---|")
    worst = collections.defaultdict(float)
    for k in ks:
        B, ms = auto[k]["shipped"]
        d = t[k]
        b = min(d, key=d.get)
        worst[k[0]] = max(worst[k[0]], ms / d[b] - 1)
        w(f"| {k[0]} | {k[1]} | 2^{int(math.log2(k[2]))} | {k[3]} | {B} | {ms:.1f} | {b} | {d[b]:.1f} | {100 * (ms / d[b] - 1):+.1f}% |")
    w("")
    w("worst: " + ", ".join(f"{h} {100 * v:+.1f}%" for h, v in worst.items()) + "\n")


CHOSEN = "T=1 -> 1; max(4, bal, [T>=3] n*s/(2*L3/min(T,sharers)))"


def profile_section(t, w, detail):
    """A3: profile_probe picks (3 independent profiles per point) vs the oracle."""
    picks = collections.defaultdict(dict)   # (host,type,n,T) -> {rep: (pick, cost, bw, est{B})}
    for host in MACH:
        f = os.path.join(RES, f"profile_probe_{host}.csv")
        if not os.path.exists(f):
            continue
        for r in csv.DictReader(open(f)):
            k = (host, r["type"], int(r["n"]), int(r["T"]))
            e = picks[k].setdefault(int(r["rep"]), [int(r["pick"]), float(r["cost_ms"]), float(r["bw_GBs"]), {}])
            e[3][int(r["B"])] = float(r["est_ms"])
    if not picks:
        return
    w("\n### A3: cost-model profiler (profile_probe) vs oracle\n")
    w("3 independent profiles per point. `loss` = oracle time at the picked B / oracle best - 1 "
      "(max over the 3 profiles); `est/meas` = the model's T_est at the oracle-best B divided by "
      "the measured time (calibration). Chosen rule shown for comparison.\n")
    w("| host | type | n | T | oracle B | profile picks | profile loss (max) | est/meas @best | cost ms (median) | BW GB/s | rule pick |")
    w("|---|---|---|---|---|---|---|---|---|---|---|")
    agg = collections.defaultdict(list)
    for k in sorted(picks):
        if k not in t:
            continue
        d = t[k]
        b = min(d, key=d.get)
        best = d[b]
        ps = [picks[k][r][0] for r in sorted(picks[k])]
        ls = [d[p] / best - 1 for p in ps if p in d]
        costs = sorted(picks[k][r][1] for r in picks[k])
        bws = [picks[k][r][2] for r in picks[k]]
        est = [picks[k][r][3].get(b) for r in picks[k] if b in picks[k][r][3]]
        cal = f"{sum(est) / len(est) / best:.2f}" if est else "—"
        lstr = f"{100 * max(ls):+.1f}%" if len(ls) == len(ps) else (f"{100 * max(ls):+.1f}% (+n/m)" if ls else "n/m")
        w(f"| {k[0]} | {k[1]} | 2^{int(math.log2(k[2]))} | {k[3]} | {b} | {','.join(map(str, ps))} | {lstr} | {cal} | "
          f"{costs[len(costs) // 2]:.0f} | {min(bws):.0f}–{max(bws):.0f} | {detail.get((CHOSEN, k), '')} |")
        if ls:
            agg[k[0]].extend(ls)
            agg[k[0] + "_cost"].extend(costs)
    w("")
    w("| host | profile max loss | profile mean loss | cost ms median / max |")
    w("|---|---|---|---|")
    for h in MACH:
        if agg.get(h):
            c = sorted(agg[h + "_cost"])
            w(f"| {h} | {100 * max(agg[h]):.1f}% | {100 * sum(agg[h]) / len(agg[h]):.1f}% | {c[len(c) // 2]:.0f} / {c[-1]:.0f} |")
    w("")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--md", default=None)
    a = ap.parse_args()
    t, vq, auto = load()
    L = []
    w = L.append
    hosts = [h for h in MACH if any(k[0] == h for k in t)]

    w("### Oracle: best B and slowdown of every measured B (t(B)/t(best), best-of-5, sort-only)\n")
    for h in hosts:
        w(f"#### {h} ({MACH[h]['ch']} channels, L3 total {MACH[h]['l3tot'] >> 20} MB)\n")
        w("| type | n | T | best B | best ms | ns/el | vqsort1 ns/el | t(B)/t(best) for each B |")
        w("|---|---|---|---|---|---|---|---|")
        for k in sorted(k for k in t if k[0] == h):
            d = t[k]
            b = min(d, key=d.get)
            _, ty, n, T = k
            v = vq.get((h, ty, n))
            vs = f"{v * 1e6 / n:.2f}" if v else "—"
            w(f"| {ty} | 2^{int(math.log2(n))} | {T} | **{b}** | {d[b]:.1f} | {d[b] * 1e6 / n:.2f} | {vs} | "
              + " ".join(f"{B}:{d[B] / d[b]:.2f}" for B in sorted(d)) + " |")
        w("")

    w("### Rule evaluation: loss vs oracle (t(rule B)/t(best) - 1)\n")
    w("max / mean over every (type, n, T) point of that machine; `n/m` = the rule picks a B that was not measured.\n")
    R = rules()
    w("| rule | " + " | ".join(f"{h} max | {h} mean" for h in hosts) + " | all max |")
    w("|---|" + "---|---|" * len(hosts) + "---|")
    detail = {}
    for name, f in R.items():
        cells, allmax, miss = [], 0.0, False
        for h in hosts:
            ls = []
            for k in sorted(k for k in t if k[0] == h):
                _, ty, n, T = k
                B = f(h, SIZE[ty], n, T)
                d = t[k]
                best = min(d.values())
                if B not in d:
                    miss = True
                    detail[(name, k)] = f"B={B} n/m"
                    continue
                ls.append(d[B] / best - 1)
                detail[(name, k)] = f"{B} ({100 * (d[B] / best - 1):+.1f}%)"
            if ls:
                cells.append(f"{100 * max(ls):.1f}% | {100 * sum(ls) / len(ls):.1f}%")
                allmax = max(allmax, max(ls))
            else:
                cells.append("— | —")
        w(f"| {name} | " + " | ".join(cells) + f" | {100 * allmax:.1f}%{' (n/m!)' if miss else ''} |")
    w("")
    w("### Per-point picks (B and its loss) for the main candidate rules\n")
    show = ["current @2ch (shipped default)", "current @real ch", "B=T",
            "B=T; 2T if ch>2 and n*s > 8*L3tot", "B=max(T, n*s/8MB) if T>=ch, else T", CHOSEN]
    w("| host | type | n | T | oracle B | " + " | ".join(show) + " |")
    w("|---|---|---|---|---|" + "---|" * len(show))
    for k in sorted(t):
        d = t[k]
        b = min(d, key=d.get)
        w(f"| {k[0]} | {k[1]} | 2^{int(math.log2(k[2]))} | {k[3]} | {b} | " +
          " | ".join(detail.get((s, k), "") for s in show) + " |")
    shipped_section(t, auto, w)
    paired_section(w)
    profile_section(t, w, detail)
    out = "\n".join(L) + "\n"
    print(out)
    if a.md:
        open(a.md, "w").write(out)


if __name__ == "__main__":
    main()

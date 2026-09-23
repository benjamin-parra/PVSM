#!/usr/bin/env python3
"""g2_analyze.py <g2.log> <baseline-side> — G2 statistics and verdict.

Reads the "G2 <side> <round> <shape> <ms>" lines of tools/g2_bench.sh. Per shape
and side: median and IQR over rounds. Per side vs the baseline, the relative
difference (side/baseline - 1) as
  * paired: median of the per-round ratios (rounds are interleaved, so a round's
    sides share the machine's momentary state), bootstrap 95% CI  <- the verdict
  * unpaired: ratio of medians, bootstrap 95% CI (each side resampled alone)
  * Mann-Whitney U two-sided p (normal approximation, tie-corrected)
Verdict per shape: PASS when the paired delta is within +-1% and its CI crosses 0;
a side passes G2 when every shape passes. Pure python, deterministic seed.
"""
import math
import random
import statistics as st
import sys
from collections import defaultdict

DRAWS = 20000
SHAPES = ["xshort", "deep", "mid", "long", "prod"]


def quantile(xs, p):
    xs = sorted(xs)
    k = (len(xs) - 1) * p
    f, c = math.floor(k), math.ceil(k)
    return xs[f] if f == c else xs[f] + (xs[c] - xs[f]) * (k - f)


def boot_unpaired(a, b, rng):
    r = [st.median(rng.choices(a, k=len(a))) / st.median(rng.choices(b, k=len(b))) - 1
         for _ in range(DRAWS)]
    return quantile(r, 0.025), quantile(r, 0.975)


def boot_paired(ratios, rng):
    r = [st.median(rng.choices(ratios, k=len(ratios))) - 1 for _ in range(DRAWS)]
    return quantile(r, 0.025), quantile(r, 0.975)


def mann_whitney(a, b):
    allv = sorted([(v, 0) for v in a] + [(v, 1) for v in b])
    ranks, tie, i = [0.0] * len(allv), 0.0, 0
    while i < len(allv):
        j = i
        while j + 1 < len(allv) and allv[j + 1][0] == allv[i][0]:
            j += 1
        for k in range(i, j + 1):
            ranks[k] = (i + j) / 2 + 1
        tie += (j - i + 1) ** 3 - (j - i + 1)
        i = j + 1
    n1, n2 = len(a), len(b)
    u = sum(r for r, (_, g) in zip(ranks, allv) if g == 0) - n1 * (n1 + 1) / 2
    n = n1 + n2
    sd = math.sqrt(n1 * n2 / 12 * ((n + 1) - tie / (n * (n - 1))))
    return 1.0 if sd == 0 else math.erfc(max(0.0, abs(u - n1 * n2 / 2) - 0.5) / sd / math.sqrt(2))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    data = defaultdict(lambda: defaultdict(dict))   # data[shape][side][round] = ms
    sides = []
    for line in open(sys.argv[1]):
        f = line.split()
        if len(f) == 5 and f[0] == "G2":
            try:
                data[f[3]][f[1]][int(f[2])] = float(f[4])
            except ValueError:
                continue
            if f[1] not in sides:
                sides.append(f[1])
    base = sys.argv[2]
    rng = random.Random(20260923)
    verdict = {s: True for s in sides if s != base}
    print("| shape | side | n | median ms | IQR ms | paired Δ | paired 95% CI | unpaired Δ | unpaired 95% CI | MW p | verdict |")
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    for shape in SHAPES:
        d = data.get(shape)
        if not d or base not in d:
            continue
        b = d[base]
        bv = [b[r] for r in sorted(b)]
        print(f"| {shape} | {base} | {len(bv)} | {st.median(bv):.3f} | "
              f"{quantile(bv, .25):.3f}–{quantile(bv, .75):.3f} | — | — | — | — | — | baseline |")
        for side in sides:
            if side == base or side not in d:
                continue
            sv = [d[side][r] for r in sorted(d[side])]
            common = sorted(set(d[side]) & set(b))
            ratios = [d[side][r] / b[r] for r in common]
            pd = st.median(ratios) - 1
            plo, phi = boot_paired(ratios, rng)
            ud = st.median(sv) / st.median(bv) - 1
            ulo, uhi = boot_unpaired(sv, bv, rng)
            ok = abs(pd) <= 0.01 and plo <= 0 <= phi
            verdict[side] &= ok
            print(f"| {shape} | {side} | {len(sv)} | {st.median(sv):.3f} | "
                  f"{quantile(sv, .25):.3f}–{quantile(sv, .75):.3f} | {pd*100:+.2f}% | "
                  f"[{plo*100:+.2f}, {phi*100:+.2f}] | {ud*100:+.2f}% | [{ulo*100:+.2f}, {uhi*100:+.2f}] | "
                  f"{mann_whitney(sv, bv):.3f} | {'PASS' if ok else 'FAIL'} |")
    print()
    for side, ok in verdict.items():
        print(f"G2 {side} vs {base}: {'ACCEPTED' if ok else 'REJECTED'} "
              "(every shape: paired Δ within ±1% with a 95% CI that crosses 0)")


if __name__ == "__main__":
    main()

"""Smoke test + quick timing of the pvsm binding vs np.sort.

    python3 bindings/python/test_pvsm.py [n] [--no-bench]

Correctness: every supported dtype, several n (incl. non-multiples of W), ±inf for floats,
duplicates-heavy input. Timing: median of repeats, PVSM auto-B vs np.sort (kind='quicksort',
which dispatches to x86-simd-sort on AVX-512/AVX2 for supported dtypes). The in-place
`pvsm.sort` includes one extra memcpy; `pvsm.sorted` does not (but allocates).
"""
import sys, time, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np
import pvsm

rng = np.random.default_rng(42)
DTYPES = [np.int8, np.uint8, np.int16, np.uint16, np.int32, np.uint32,
          np.int64, np.uint64, np.float32, np.float64]

def check(dt, n):
    if np.issubdtype(dt, np.integer):
        info = np.iinfo(dt)
        a = rng.integers(info.min, info.max, size=n, dtype=dt, endpoint=True)
    else:
        a = rng.standard_normal(n).astype(dt) * 1e3
        k = max(1, n // 1000)
        a[rng.choice(n, k, replace=False)] = np.inf
        a[rng.choice(n, k, replace=False)] = -np.inf
    ref = np.sort(a)
    b = pvsm.sorted(a.copy())
    c = a.copy(); pvsm.sort(c)
    ok = np.array_equal(ref, b) and np.array_equal(ref, c) and b.dtype == dt
    return ok

fails = 0
for dt in DTYPES:
    for n in (1, 7, 1000, 100_003, 1_000_001):
        if not check(dt, n):
            fails += 1; print(f"FAIL {np.dtype(dt).name} n={n}")
# duplicates-heavy
a = rng.integers(0, 16, size=1_000_000, dtype=np.int32)
if not np.array_equal(np.sort(a), pvsm.sorted(a.copy())): fails += 1; print("FAIL dup-heavy i32")
print(f"correctness: {'OK' if fails == 0 else f'{fails} FAIL'}")

if "--no-bench" in sys.argv: sys.exit(fails)
n = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else 16_000_000
def med(fn, reps=7):
    ts = []
    for _ in range(reps):
        t0 = time.perf_counter(); fn(); ts.append(time.perf_counter() - t0)
    return sorted(ts)[len(ts) // 2]
print(f"\nn={n:,}  threads={os.cpu_count()}  (median of 7, ms)")
print(f"{'dtype':8} {'np.sort':>10} {'pvsm.sorted':>12} {'pvsm.sort':>10} {'speedup':>8}")
for dt in (np.int32, np.uint32, np.int64, np.uint64, np.float32, np.float64):
    if np.issubdtype(dt, np.integer):
        base = rng.integers(np.iinfo(dt).min, np.iinfo(dt).max, size=n, dtype=dt, endpoint=True)
    else:
        base = rng.standard_normal(n).astype(dt)
    t_np = med(lambda: np.sort(base))
    t_ps = med(lambda: pvsm.sorted(base.copy()))
    t_pi = med(lambda: pvsm.sort(base.copy()))
    print(f"{np.dtype(dt).name:8} {t_np*1e3:10.1f} {t_ps*1e3:12.1f} {t_pi*1e3:10.1f} {t_np/t_ps:8.2f}x")
print("\nnote: np.sort copies then sorts; the pvsm columns include base.copy() too (like-for-like).")

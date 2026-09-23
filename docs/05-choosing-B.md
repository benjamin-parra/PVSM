---
title: Choosing B
tags: [sort, howto]
---

# 05 -- Choosing B

`B` is the bucket count: how many value-ordered parts the data is cut into, and so
how wide the parallelism is. It must be a power of two. You can set it explicitly or
let the library pick it.

```cpp
PVSM::sort<64>(in, out, n);   // explicit: 64 buckets
PVSM::sort(in, out, n);       // auto: B chosen for you
```

## The intuition first

`B` is parallelism first: with `T` threads, `B >= T` gives every thread a block to sort
and a bucket to merge. Two effects decide how far past `T` to go:

1. **Balance.** The block sort is a static schedule of `B` blocks over `T` threads. If
   `T` does not divide `B` (B is a power of two, T often is not: 6, 12, 24, 48...), some
   threads sort one block more than others: 8 blocks on 6 threads is two rounds for two
   threads, one for the rest. Measured: 29-62% slower than a balanced `B`.
2. **Cache-resident blocks.** Once the threads together are bandwidth-bound, smaller
   blocks keep each thread's block sort inside its share of L3. The best block was
   ~2x a thread's L3 share on all three machines measured -- including the 2-channel
   desktop. With one or two threads memory is not the bottleneck and bigger blocks
   (a cheaper, narrower merge) win; with one thread any merge is pure extra work.

So the auto rule is (`T` = `omp_get_max_threads()`, `s` = `sizeof(T)`):

| case | B |
|---|---|
| `T == 1` | **1** -- no merge: base sort (VQSort) in place + one copy to `out` |
| `T >= 2` | smallest power of two `>= max(4, T)` with rounds within 1/8 of even: `ceil(B/T)*T <= 9/8 B` (T=6 -> 16, T=12 -> 32) |
| `T >= 3` | at least $\lceil n \cdot s \,/\, (2 \cdot \text{L3} / \min(T, P_{L3})) \rceil$ |

rounded up to a power of two, capped at `MAX_AUTO_BUCKETS = 256` (an explicit
`sort<512, int64_t>` needs ~8.4 MB of the caller's stack). `L3` is one L3 instance and
$P_{L3}$ the logical processors sharing it (`l3Bytes()`, `l3Sharers()`, from cpuinfo);
with `OMP_PROC_BIND=close` the first `min(T, P_L3)` threads share one L3.

## Where the rule comes from

Full sweeps (the `oracle` tool of the pvsm-bench repository, sort-only, best-of-5) of `B` from `T/2` to `8T` (and
more where needed) for int32/int64 at `n` = 2^24, 2^26, 2^28 on a 6c/12t 2-channel Zen3
desktop (T = 1, 2, 3, 4, 6, 12), a 32-core 8-channel Zen3 (T = 1, 8, 12, 16, 24, 32) and
a 64-core 12-channel Zen4 (T = 1, 16, 24, 32, 48, 64). The full tables are in
pvsm-bench (`probe_results/A-REPORT.md`). Worst loss of the rule against the per-point best
`B`: 8.4% (desktop), 4.8%, 1.5%; the previous `l3Total / share` rule lost up to 60%.

The earlier belief that a few-channel machine wants `B = T` did not survive the sweep:
on the 2-channel desktop `B = T` loses 22-67% at T = 3, 6, 12 (balance) and up to 15% at
T = 4 (cache), and the best block size follows the per-thread L3 share exactly as on
the servers.

## Memory channels

`memChannels()` / `-DPVSM_MEM_CHANNELS=N` still exist for build compatibility, but the
auto rule no longer reads them: the per-thread L3 share explained the optimum on 2, 8
and 12 channels alike.

## Practical guidance

- **Just sorting?** Use auto (`PVSM::sort(in, out, n)`) and move on.
- **Tuning by hand?** Start from the auto `B` (`PVSM::internal::autoBucketCount<T>(n)`,
  rounded up to a power of two) and sweep a factor of 2 either way.
- **Reproducible benchmarks?** Pass `B` explicitly so the choice does not move with
  `omp_get_max_threads()`.

Reference: `autoBucketCount` in `include/PVSM.hpp`; the probes in
`include/pvsm/Hardware.hpp`. Background term: [[glossary]] (`B`).

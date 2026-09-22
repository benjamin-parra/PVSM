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

`B` is parallelism, not speed: with `T` threads, `B = T` already gives every thread one
block to sort and one bucket to merge. Cutting finer (`B > T`) buys no extra
parallelism -- it only makes each block smaller. That pays in exactly one situation:
when the `T` threads together saturate DRAM, so the block sort is bandwidth-bound, and
smaller blocks keep it cache-resident. Only a bandwidth-rich machine (many memory
channels) gets there with headroom to spare; on a 2-channel desktop the merge hits the
same wall anyway. And with one thread there is nothing to parallelize: any merge is
pure extra work.

So the auto rule is (`T` = `omp_get_max_threads()`, `s` = `sizeof(T)`):

| case | B |
|---|---|
| `T == 1` | **1** -- no merge: base sort (VQSort) in place + one copy to `out` |
| `memChannels() <= 2` (default) | `T` |
| `memChannels() > 2` | $\max\big(T,\ \lceil n \cdot s / (\text{L3}/4) \rceil\big)$ |

rounded up to a power of two, capped at `MAX_AUTO_BUCKETS = 256` (an explicit
`sort<512, int64_t>` needs ~8.4 MB of the caller's stack). `L3` is the size of
one L3 instance (`l3Bytes()`, from cpuinfo): `L3/4` is 8 MB on a Zen3/Zen4 CCD.

## Where the rule comes from

A full sweep (`tools/oracle.cpp`, sort-only, best-of-5) over `T` in {1, T/4, T/2, T},
`n` in {2^24, 2^26, 2^28}, int32/int64 and `B` in {T/2 .. 8T} on a 32-core / 8-channel
Zen3 (logen) and a 64-core / 12-channel Zen4 (patagon). Findings
(`tools/probe_results/A-REPORT.md`):

- **1 thread:** VQSort in place + one copy is 9-21% faster than the best `B`-way merge.
- **2^24:** `B = T` is optimal at every `T`.
- **2^26-2^28 on the rich machines:** the optimum is the `B` that makes a block
  ~8 MB (2x a core's share of its 32 MB L3), never below `T`. `B = T` there loses up
  to 20-28%.
- The rule's worst loss against the per-point best `B` is 4.0% (logen) and 0.6%
  (patagon); the previous `l3Total / share` rule lost up to 31% / 20%.

## Memory channels

`cpuinfo` cannot read the channel count (it is not in CPUID), so it is a **manual
knob**, defaulting to 2:

```cpp
// include/pvsm/Hardware.hpp -> memChannels()  (default 2)
// or at configure time:
cmake -S . -B build -DPVSM_MEM_CHANNELS=8
```

The rule only asks "more than 2?". Only 2, 8 and 12 channels have been measured;
3-7 channels are treated as rich without evidence either way.

## Practical guidance

- **Just sorting?** Use auto (`PVSM::sort(in, out, n)`) and move on.
- **Multi-channel server?** Set `PVSM_MEM_CHANNELS` to your real channel count so auto
  can widen `B` at large `n`, or pass `B` explicitly (`n * sizeof(T) / 8 MB`, at least
  your thread count).
- **Reproducible benchmarks?** Pass `B` explicitly so the choice does not move with
  `omp_get_max_threads()`.

Reference: `autoBucketCount` in `include/PVSM.hpp`; the probes in
`include/pvsm/Hardware.hpp`. Background term: [[glossary]] (`B`).

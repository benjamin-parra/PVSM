---
title: Results
tags: [results]
---

# 08 -- Results

Measured numbers, kept honest. Two machines ([[test-machines]]) tell complementary
stories, and the difference between them is itself a finding:

- **Patagon** -- AMD EPYC 9534, **AVX-512** (AVX3_DL), 64 cores, 12 memory channels.
- **Logen** -- AMD Threadripper PRO 5975WX, **AVX2 only**, 32 cores, 8 channels.

All figures are `i32`, uniform i.i.d. keys, nanoseconds per element (lower is better);
`PVSM` is the auto-`B` pipeline. Raw CSVs live with the presentation material, not in
the repo.

> [!note] How it was measured
> Each sorter is timed in its **own process** (cross-variant cache/allocator coupling
> otherwise corrupts the comparison), **best-of >= 30 reps**, with
> `OMP_WAIT_POLICY=passive`, `OMP_PROC_BIND=close`, `OMP_PLACES=cores`. The numbers are
> steady-state ns/elem.

## Sort throughput

Patagon (AVX-512), 64 threads, PVSM vs the best general competitor (`ips4o`):

| n | PVSM | ips4o | speedup |
|---|------|-------|---------|
| 1 M | 0.61 | 5.27 | 8.6x |
| 10 M | 0.161 | 0.989 | **6.1x** |
| 30 M | 0.139 | 0.694 | **5.0x** |
| 2^28 (268 M) | 0.188 | 0.563 | 3.0x |

The 30 M point -- **0.139 ns/elem, ~7.2 G elem/s** -- is the sweet spot; at the very
top (`2^28`) the gap narrows to 3x as the run turns memory-bound. Against `std::sort`
(parallel unseq) and TBB the margin is wider still (9x and ~50x at 10 M).

On **Logen (AVX2)**, 32 threads, 25 M, PVSM still wins **across the board**: 0.74 ns/elem
vs `ips4o` 1.26 (**1.7x**), `std::sort` 2.51 (**3.4x**), TBB 8.03 (**10.8x**). What
narrows on AVX2 is only the margin against the *strongest* rival -- `ips4o` drops from
~5x (AVX-512) to ~1.7x -- because that is where extra SIMD width and bandwidth help most.
PVSM rides those, so it *gains* most where they are abundant; it does not *lose* without
them.

## Scaling

PVSM, Patagon (12 ch, AVX-512), 10 M, 1 -> 64 threads: **4.31 -> 0.161 ns/elem = 26.7x**
(30 M: **32.8x**); near-linear only to ~8 threads (88%), then tapering -- ~65-71% at 32,
~42-51% at 64.

On **Logen (8 ch, AVX2)** the wall bites harder: 25 M, 1 -> 32 threads scales
**6.21 -> 0.74 ns/elem = 8.4x** -- ~56% efficient at 8, ~40% at 16, **~26% at 32**. The
fair lens is *full machine load*: Logen at 32 threads uses all 32 cores, whereas Patagon
at 32 uses only half its 64 (so it still has spare bandwidth). At full load both degrade
sharply -- Patagon ~42-51% at 64, **Logen ~26% at 32, right in the range of the naive
vqsort plateau**. PVSM is **firmly bandwidth-bound**: it scales well only where bandwidth
is abundant, and on a typical machine at full load it approaches the same wall everyone
hits. Its win there is *absolute throughput* from a fast serial core, not parallel
efficiency.

## Energy

Patagon has RAPL; 20 M, `i32`:

| | PVSM | ips4o | ratio |
|---|------|-------|-------|
| energy (nJ/elem), 64 thr | 48.7 | 270.7 | **5.6x** |
| EDP, 64 thr | 2.79e-3 | 8.74e-2 | **31x** |

Package watts are within ~10% across sorters (285-341 W), so the **energy win is the
time win**: PVSM finishes sooner at similar power, and EDP compounds the two.

## Versus Origami

Origami is itself state of the art ([[06-why-this-design]]) and is **known to scale very
well** in parallel. We could **not** benchmark its parallel version here: Origami's
Phase 4 (its multithreaded orchestration) is MSVC-specific source, and porting or fixing
it is outside the scope of this work. So the only comparison available is **single
-thread**, where PVSM is ~**1.4-1.5x** faster (PVSM 4.31 at 10 M vs Origami ~6.5 at 8 M,
~7.4 at 33 M, 1 thread).

> [!warning] A single-thread number is not a sufficient evaluation
> It cannot rank PVSM against Origami overall -- Origami's strength is exactly the
> parallel scaling we could not measure. The honest conclusion is that PVSM-vs-Origami
> is **open**, pending a fair multithreaded comparison. See [[07-weaknesses-and-mitigations]].

## Versus VQSort's parallelization

The VQSort paper names *memory bandwidth* as the parallel bottleneck and reports two
schemes, both bandwidth-limited:

- a **simple thread pool** of independent vqsort instances -- T pure-vqsort sorts of a
  shard each -- plateaus after ~40% of cores (efficiency ~24% at 35 threads, Figure 4). It
  produces T *separate* sorted shards, not one array; but it is the **embarrassingly-
  parallel ceiling** for vqsort (no merge, no coordination), which makes it the right
  baseline for "what does sample-merge buy" (see below).
- the **ips4o + vqsort hybrid** is their parallel sort for *one* array (vqsort as ips4o's
  base case). It exists for **scalability, not throughput** -- single-core it is only
  **39-70% the speed of pure vqsort** (their Table 2). Beating *it* is unimpressive (it is
  throughput-handicapped by ips4o's scalar partition), so it is **not** the target.

PVSM is **also bandwidth-bound, and on a lower-bandwidth machine it hits the same wall**.
On Logen (8 ch, AVX2) PVSM is only **~26% efficient at 32 cores** at full load -- right in
the range of the naive vqsort plateau. On bandwidth-rich Patagon it holds better (42-51%
at 64). So PVSM does **not** escape the wall the VQSort paper poses. What it has is a much
faster *serial / few-thread* core -- a cache-resident SIMD merge for reassembly instead of
bandwidth-bound scatter ([[06-why-this-design]]) -- so it wins on **absolute throughput**
even where parallel efficiency is poor (Logen 32c: PVSM 0.74 vs ips4o 1.26 ns/elem). It
keeps gaining throughput rather than going perfectly flat, but the ceiling is shared.

The amortization that beats pure vqsort -- ~constant passes instead of `log N` -- PVSM
**shares with ips4o** (both are sample-sorts). So against the *hybrid* PVSM's edge is being
SIMD **end to end** (a vectorized merge for reassembly where ips4o partitions *scalar*,
the 5x-instruction tax of its Table-2 throughput deficit); the pass-amortization is PVSM's
edge over *pure* vqsort, not over the hybrid.

The strategy question -- does the merge come free? -- is **already settled**, not an open
experiment. The naive vqsort pool is T pure-vqsorts (each `log(N/T)` passes), moving far
more DRAM traffic than PVSM's ~constant passes, and its ceiling is exactly the ~24%
plateau the VQSort paper reports above. PVSM delivers *one merged array* (not T shards) at
higher absolute throughput, and it already beats `ips4o` -- vqsort's own one-array parallel
sort -- everywhere measured. So the pool numbers come from the paper, the win comes from
PVSM's measured throughput; there is no fresh head-to-head owed.

> [!warning] vqsort here is single-threaded, and the efficiency is hardware-confounded
> Our own data times vqsort only single-threaded; the naive parallel-pool ceiling itself
> is not re-measured here because the VQSort paper already reports it (~24% at 35 threads,
> Fig. 4). The parallel-efficiency numbers are also hardware-confounded: Patagon has 12
> DDR5 channels, far more bandwidth than the paper's dual-Xeon.

> Reference: Blacher et al., *Vectorized and performance-portable Quicksort*, 2022
> (arXiv:2205.05982), Section 4.

## The merge, validated

The [[merge-alternatives]] scorecard, measured (Patagon, `i32`, 1 M, ns/elem):

| K | tree (PVSM) | tournament | pairwise | re-sort (vqsort) |
|---|-------------|------------|----------|------------------|
| 2 | **0.94** | 8.10 | 3.53 | 3.19 |
| 8 | **1.61** | 18.6 | 10.4 | 3.28 |
| 64 | **2.98** | 32.9 | 20.6 | 3.40 |
| 256 | 4.22 | 43.5 | 27.4 | 3.37 |

The tree dominates at every `K` a sort actually uses. `re_sort_vqsort` is flat (~3.4 --
its cost is the full re-sort, independent of `K`) and only crosses the tree at `K >= 128`,
i.e. far past the `B` a real sort picks. `re_sort_timsort` is worth a note: re-sorting
*already-sorted runs* is timsort's textbook best case (its galloping run-merge), yet it
runs 3.85 at `K = 2` and 21.6 at `K = 64` -- ~4x behind the tree and widening with `K`.
Even timsort's favorable scenario does not reach the SIMD tree. `gnu_multiway_merge`
(Logen) is ~3.0 vs the tree's 0.97 at `K = 2`; `tournament` and `pairwise` lose everywhere.

## The block sort, validated

Why VQSort for the per-block sort -- single-thread, Logen, `i32`, 25 M (ns/elem):

| VQSort | ska_sort | ips4o | std::sort |
|--------|----------|-------|-----------|
| **4.60** | 13.0 | 19.5 | 68.6 |

VQSort leads the single-thread field by ~2.8x over the next best (`ska_sort`,
American-flag), which is why it is the swappable block-sort engine ([[03-how-the-sort-works]]).

## Honest reading

- The big multiples (5-6x) are an **AVX-512** result, and specifically against the
  strongest rival, `ips4o`. On AVX2 PVSM still wins everywhere (1.7x ips4o, 3.4x
  std::sort, 10.8x TBB at 25 M); only the ips4o margin shrinks. PVSM rides SIMD width
  and bandwidth -- it gains most where they are abundant, it does not need them to win.
- Energy advantage = time advantage; there is no separate power trick.
- All of the above is **i.i.d.** input. On non-i.i.d. or low-cardinality data the
  picture changes -- see [[07-weaknesses-and-mitigations]].

Reference: [[06-why-this-design]], [[merge-alternatives]], [[test-machines]].

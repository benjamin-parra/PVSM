---
title: Weaknesses and mitigations
tags: [design, rationale]
---

# 07 -- Weaknesses and mitigations

An honest knowledge base names where the design is weak, why, and what would fix it.
PVSM is **optimal on large i.i.d. data of any distribution** -- the pivots balance the
buckets to within ~1.002 of perfect there, regardless of whether the keys are uniform,
normal, exponential or lognormal ([[05-choosing-B]]). The weaknesses are the cases that
break that assumption.

## Non-i.i.d. data

The pivots are chosen by sampling each block's quantiles ([[03-how-the-sort-works]]).
That only yields good splitters if each block is a **representative sample** of the
whole -- which holds for i.i.d. input and fails for structured input: already-sorted,
reverse-sorted, or otherwise correlated real-world data. There, neighbouring elements
land in the same block, the block is *not* a sample of the global distribution, and the
pivots come out **biased**. Biased pivots mean unevenly sized buckets, which means some
threads finish early while others carry the tail -- the parallel speedup degrades.

**Partially mitigated (2026-06-30).** The pivot phase is no longer plain quantile
sampling but a three-layer guard ([[03-how-the-sort-works]]): after the per-column
medians (layer 1), a **balance guard** (layer 2) histograms the candidates and, if the
heaviest bucket exceeds ~1.6x its fair share (each bucket should get an even `B-1` of the
sampled candidates; 1.6x means one carrying ~60% more), discards the medians; a **flat
fallback**
(layer 3) then takes equispaced ranks of the whole sorted candidate pool (regular
sampling), which correlated structure cannot bias. Measured, this cuts an already-sorted
input's imbalance from **~128x to ~1.0x**. So structured / sorted / skewed input is now
handled; the acute failure below (low cardinality) is not.

## Low cardinality (heavy duplicates) -- the main remaining weakness

If the data has few distinct values, there may be **no dividing elements** to place
balanced pivots between. A handful of hot values dominate, the pivots cannot separate
them, and the work piles into a few buckets. The balance guard above **detects** this
(no divisor pivots exist) and deliberately gives up, imbalance settling near `0.9*B` --
it is irreparable by pivots alone. And PVSM **never deduplicates**: every copy of a hot
key is carried through the whole sort *and* the merge, so a low-cardinality input does
the full work with none of the shortcut a duplicate-aware sort would take. A
counting/dedup front-end that collapses duplicates up front is unexplored. This is the
one i.i.d. case that still hurts -- now the main remaining weakness.

## Mitigations

- **Overbucketing with dynamic self-scheduling.** Make *more* buckets than threads and
  hand them out with `schedule(dynamic)` (the per-bucket merge loop in `PVSM::sort`): a
  free thread grabs the next bucket, so one that draws a big bucket is offset by others
  draining several small ones, smoothing the imbalance biased pivots create. (True
  largest-first (LPT) ordering -- sorting bucket indices by size before the parallel-for
  -- would smooth it further but is **not** implemented.)
- **The three-layer pivot guard** (landed 2026-06-30). The pivot phase already detects a
  heavy bucket (balance-guard histogram) and falls back from per-column medians to
  equispaced ranks of the whole candidate pool -- fixing structured / sorted input
  (128x -> ~1.0x). It does **not** help low cardinality, where no dividing values exist;
  a *fully* distribution-adaptive rule that also solves that is still theoretical (debts).
- **Initial randomization.** A shuffle up front *guarantees* i.i.d. and removes the
  weakness outright, at the cost of a full extra pass -- expensive, but a correctness-
  preserving fallback when the input is known to be adversarial.

## Open debts

Known gaps left for future work, recorded so they are not mistaken for solved:

1. **`RSwapAD` vs a plain `rswap`** -- never benchmarked head to head; they may be
   equal at runtime. The justified gain is portability/forward-scaling, not speed
   ([[06-why-this-design]]).
2. **A low-cardinality-adaptive strategy.** The three-layer guard already handles
   structured / sorted input; the unsolved case is heavy duplicates, where no dividing
   values exist so the guard deliberately gives up (~0.9*B). PVSM also never
   deduplicates, so a counting/dedup front-end is unexplored.
3. **In-place sorting.** PVSM is out-of-place and uses **O(n)** extra space (it returns
   the auxiliary buffer rather than copying back -- [[merge-alternatives]]). An in-place
   variant would need the streaming merge to operate over **swap-blocks** instead of a
   full second array, without materializing intermediate runs. No such strategy is known
   yet.
4. **Index / payload sorting.** Sorting `(key, value)` records -- e.g. `(user_id,
   value)` -- is feasible two ways, neither implemented:
   - keep an **index mask** alongside the data and apply one extra compare next to the
     min/max (or reuse it), emitting an output index array too; or
   - **pack** the id into the key type (e.g. `int` key + `int` value -> one `int64`
     with the value in the high half, destructured afterwards). This keeps key and
     payload adjacent, but only works if the pair fits the widest SIMD-supported type,
     the compare is more expensive, and stability is *expected* but **to be confirmed**.
5. **A fair Origami comparison.** Origami is known to scale very well in parallel, but its
   multithreaded Phase 4 is MSVC-specific source whose port was out of scope, so Origami
   could only be measured **single-thread** ([[08-results]]). A single-thread number is
   not enough to rank the two -- that comparison stays open.
(A head-to-head against a *naive parallel vqsort pool* is **not** an open debt: VQSort has
no default parallel scheme, its own paper already measures the trivial pool's plateau
(~24% efficiency at ~35 threads), and PVSM already beats `ips4o` -- vqsort's own one-array
parallel sort -- everywhere. The strategy question is answered by the paper's numbers plus
PVSM's absolute-throughput win; see [[08-results]], [[06-why-this-design]].)

The release-level known limitations (MSVC, NaN, stability, the `sort<512>` stack) are
listed in `CHANGELOG.md`.

Related: [[06-why-this-design]], [[05-choosing-B]], [[merge-alternatives]], [[08-results]].

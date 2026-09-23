---
title: Why this design
tags: [design, rationale]
---

# 06 -- Why this design

The earlier notes say *what* the code does. This one says *why* it is shaped the
way it is -- the reasoning to judge the choices, not just follow them. Where a choice
had alternatives, the fork was settled by **measurement** -- CPU counters, assembly
fingerprints, scaling curves, energy (RAPL) -- recorded in [[code-archaeology]].
The other "how" notes are linked where they apply.

> [!info] What is reused, what is new
> The **core algorithms are reused and published**: Origami's Phase-3 merge tree and
> VQSort's block sort. What is **new** is the *synthesis* -- Sample-Merge as a
> parallelization framework, the standalone span-based **VMM** (below), the
> implementation decisions the paper leaves open (filled and measured --
> [[04-how-the-merge-works]]), and the parallel + energy evaluation ([[08-results]]).

## The strategy: split with sample-sort, finish with one merge

A parallel sort has to divide the work across cores and then put the pieces back
together. Two classic shapes:

- **Recursive sample-sort** -- partition into buckets, then *recurse* into each
  bucket. Every level re-samples and re-partitions. The sampling work of a level is
  thrown away as soon as you descend.
- **Sample-sort + merge** (what PVSM does) -- partition **once** into `B`
  value-ordered buckets, sort each bucket's pieces, and **merge** them straight into
  the output.

PVSM takes the second shape on purpose. One round of sampling sets up `B` ordered
buckets; the merge then *consumes* that structure instead of discarding it. The
sampling work is spent once and kept. See [[03-how-the-sort-works]].

Seen this way, **Sample-Merge is a parallelization *strategy*, not a single sort**.
The per-bucket sort is a swappable slot: drop in any good linear single-thread sort
and the sample-then-merge scaffold turns it into a parallel one. PVSM is the lever --
*ride the best core sort, parallelize it cheaply* -- and that is the thread the rest
of this note keeps pulling.

## Both phases must be SIMD

Strip the pipeline to its asymptotic core and two costs dominate: the per-block
**sort** ($O(\frac{n}{p}\log\frac{n}{p})$ across `p` threads) and the **merge** that
reassembles the buckets ($O(\frac{n}{p})$ per pass, bandwidth-bound). Everything else
-- picking $B-1$ pivots, the zero-copy partition -- is lower order. So the two places
worth the engineering are exactly those two, and both are vectorized:

- the block sort runs a SIMD sorting network (VQSort), and
- the merge is a SIMD multiway tree ([[04-how-the-merge-works]]).

A pipeline that vectorizes only one of them leaves half the dominant cost scalar.

## A linear, best-in-class base sort

The block sort is deliberately delegated to the **state-of-the-art single-thread
sort** (VQSort) rather than reinvented. Single-core sorting is a moving research
front; by treating the per-core sort as a swappable best-of-breed component, PVSM
rides those improvements for free, and the *parallel* layer stays a thin,
configurable wrapper over whatever the best core sort currently is. Where VQSort has
no good answer -- 1-byte keys -- PVSM follows VQSort's own advice and drops to a
**counting sort** ([[03-how-the-sort-works]]). VQSort's lead was checked here against
`ska_sort` (American-flag), `std::sort` (introsort) and Timsort before adopting it --
see [[08-results]].

## The three checks for modern hardware

A merge that actually feeds a modern core has to pass three tests. They are the lens
this project uses to rank every merge strategy:

1. **Vector accelerators** -- does it use SIMD to merge several elements per
   instruction, or one-at-a-time scalar compares?
2. **Memory locality** -- does it keep its working set in cache and stream linearly,
   or chase scattered pointers and re-read from RAM?
3. **Predictability** -- is the hot loop branchless (data-oblivious), so the branch
   predictor never stalls, or is it a tournament of mispredicted compares?

Most textbook merges pass one or two and fail the rest. The full scorecard -- heap,
pairwise, tournament tree, `gnu_multiway_merge`, re-sort, register `reduceMin`
variants, and the two Origami trees -- is in [[merge-alternatives]]. The structure
that passes **all three** is a SIMD merge **tree** whose producers *stream* (pull on
demand, nothing materialized) into **cached, capped** output.

> [!warning] Two different "streamings"
> The **streaming merger** -- producers that pause and resume, pulling through the
> tree on demand -- is what PVSM uses. **Streaming stores** (non-temporal writes) are
> what it deliberately *avoids*. A non-temporal store lands the output aligned, but
> then the result has to be copied **back** into the caller's array, and that extra
> full pass through RAM costs more than just handing back the auxiliary buffer. So
> PVSM keeps the merger streaming, writes **temporally (cached)** into a separate
> `out`, and caps the final straddling store with a masked `StoreN` (with a matching
> masked `LoadN` at short leaves). That is the capped path of [[04-how-the-merge-works]].

## Relationship to the VQSort bandwidth wall

VQSort's own paper makes the motivating problem explicit: *memory bandwidth is the
bottleneck*. It reports two ways to parallelize, and shows both run into it.

- A **simple thread pool** of independent vqsort instances (one shard per thread)
  **plateaus after using only ~40% of the cores** -- parallel efficiency collapses to
  ~24% at 35 threads (their Figure 4). The vector units are starved by shared memory
  bandwidth.
- They then tried the obvious fix, **vectorized K-way partitioning** to cut the number
  of passes, and it *failed*: with vector compress-store, `K >= 8` writes ~1 element per
  partition at ~6 GB/s (far below L3), and `K = 4` runs at half the speed of `K = 2`. So
  they fell back to integrating vqsort as the base case of **ips4o**, whose bucket
  classification is **scalar** -- a geometric-mean 1.18x-1.59x over ips4o, but still only
  **39-70% of pure vqsort's throughput** (their Table 2): scalability bought at vqsort's
  expense, because ips4o's partition is not vectorized.

PVSM takes a different reassembly route than VQSort's dead ends: it keeps `K` large
(sample-sort, `B` buckets) but reassembles with a **SIMD merge tree**, not vector
scatter/compress -- so the hot path stays vectorized *and* cache-resident, sidestepping
the compress-store dead end. But it **does not escape the bandwidth wall**. On a
lower-bandwidth machine (Logen, 8 channels, AVX2) PVSM is only ~26% efficient at 32 cores
at full load -- the same range the naive vqsort scheme hit; it scales well only where
bandwidth is abundant (Patagon, 12 channels: 42-51% at 64). What PVSM really has is a far
faster *serial* core -- the SIMD merge reassembles cache-resident instead of via
bandwidth-bound scatter -- so it wins on **absolute throughput** even when parallel
efficiency is low. PVSM shares VQSort's bandwidth ceiling; what it adds is the
reassembly *route*, not breaking that ceiling. Honest scaling numbers in [[08-results]].

> Reference: Blacher, Giesen, Sanders, Wassenberg, *Vectorized and performance-portable
> Quicksort*, 2022 (arXiv:2205.05982), Section 4.

## Design lineage: Origami's Phase 3, and what VMM adds

The merge engine implements **Origami's Phase 3** (its L2-resident K-way merge
tree), a state-of-the-art merge design published in Arman & Loguinov, VLDB 2022.

**From the paper (Origami's contribution):**

- the **`rswap`** 2-register SIMD merge kernel (Definition 7),
- freezing node state so a paused producer resumes without recompute,
- the sizing discipline for the intermediate buffers,
- the W-at-a-time SIMD fusion strategy.

**Ours:**

- **`RSwapAD`** -- a descending-carry variant of `rswap` whose lane permutations are
  generated from index arithmetic on the lane count (one `HalfCleaner` step, driven
  **at compile time** over the strides on fixed-width targets and by a runtime loop
  over `Lanes(d)` on SVE/RVV), so it auto-scales to the target's SIMD width and picks
  up new vector ISAs with no hand-written shuffle tables.
  Holding the carry reversed is what lets each merger persist only the carry (next
  bullet) and skip a per-iteration reverse. The compile-time-permutation form was
  settled by ASM/codegen inspection; a wall-clock A/B against a plain ascending-carry
  `rswap` remains an open measurement.
- **The rotated carry-only kernel.** The motive here is **simplicity**. Origami's batch
  loop keeps a preloaded data block register live across iterations (`route ->
  rswap/store held block -> load next block`); VMM carries the routed load address
  instead (`load routed block -> rswap/store -> route next address`) and pauses with
  only the descending carry and two cursors live. That is why "carry-only" and
  "rotated" are tied together here.

  This also generalizes the implementation shape: the leaf and internal batch roles
  share one `mergeCore` with role-specific load/drain policies, while the root keeps a
  separate streaming loop because its output bound and refill guard differ. Persisting
  *less* state is less code to hold and reason about (one `Vec` not two, a 2-state
  exhaust bool not three, no drain pre-emit), and it measured as a small net gain
  (~8 vs ~20 cycles on resume, -11K static instructions; [[code-archaeology]] Alt 4b),
  so the simpler form shipped.
- the **parallel scheme** -- assuming equal cores, it applies the per-core engine
  with low synchronization overhead.
- **Highway** as the SIMD layer -- so the whole thing is portable across ISAs and
  works for any trivial numeric key (`u8`..`u64`, `f32`/`f64`), not one hand-tuned
  type.
- **OpenMP** -- portable threading that pre-initializes the pool, keeping
  per-call overhead low.

The paper also leaves gaps that an implementation has to fill (how the leaves, the
internal nodes, and the root each differ in how they load and store; how the carry
generalizes to runs that are not a multiple of `W`). What was filled, step by step,
is in [[04-how-the-merge-works]].

## VMM as a reusable component

Optimized **vectorized multiway merge** is thin on the ground. The literature reaches
for tournament trees, and tuned SIMD implementations are hard to find as reusable code.
By factoring the merge out as its own layer -- `VMM`, an implementation of Origami's
Phase-3 merge tree that merges **arbitrary `span` inputs** ([[api]]) -- the merge becomes
a component other algorithms can pick up directly, not just the back half of this sort.

Next: [[merge-alternatives]] (the scorecard), then [[07-weaknesses-and-mitigations]].
Related: [[04-how-the-merge-works]], [[05-choosing-B]].

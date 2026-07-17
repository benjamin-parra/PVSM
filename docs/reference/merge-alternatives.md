---
title: Merge alternatives
tags: [reference, design, rationale]
---

# Merge alternatives -- the scorecard

Why the final reassembly is a **SIMD streaming merge tree with cached, capped output**
and not one of the simpler K-way merges. Every candidate is scored against the three
hardware checks from [[06-why-this-design]]:

1. **SIMD** -- merges several elements per instruction (not one scalar compare at a time).
2. **Locality** -- keeps its working set in cache and streams linearly; no extra full
   pass through RAM.
3. **Branchless** -- the hot loop is data-oblivious, so the branch predictor never stalls.

## Scorecard

| strategy | SIMD | locality | branchless | why it loses |
|----------|------|----------|------------|--------------|
| heap merge | no | no | no | binary-heap K-way: scalar compares, pointer-chasing, every pop mispredicts. The trivial baseline. |
| pairwise merge | part | no | yes | merge two runs at a time, `log K` passes; each pass materializes an intermediate -> repeated full trips to RAM. |
| tournament tree | no | yes | no | fewer moves than a heap and compact state, but still scalar compares and a branchy winner path. |
| `gnu_multiway_merge` | no | yes | no | the best *scalar* multiway merge (branch-optimized), but no SIMD and still branchy. |
| re-sort | yes | no | yes | gather the runs contiguous, then sort the whole again. The extra gather pass plus a worse log factor (below). |
| reg `reduceMin` + stream | yes | no | yes | heads in registers, horizontal `reduceMin` per element plus an `insertLane` to replace the chosen min. Cuts the *compare* instruction count, not the real bottleneck (memory + one element per step); bounded by register count. |
| grid reg `reduceMin` + idx | yes | no | yes | same idea but tracking indices (so it can emit a permutation). Same bottleneck: memory-bound, one element per step, considerable overhead. |
| Origami tree, streaming stores | yes | part | yes | the right tree, but writes that must be copied **back** into the caller's array -> an extra full RAM pass. |
| Origami tree, NT stores | yes | part | yes | non-temporal writes land aligned but still force a copy-back into the input; that copy costs **more** than just returning the auxiliary buffer. |
| **SIMD tree, cached + capped (PVSM)** | **yes** | **yes** | **yes** | **passes all three** -- see below. |

Only the last row clears all three checks. It is the same K-way SIMD tree as the
Origami rows; the difference is purely the **store strategy** (next section).

The two `reduceMin` rows deserve a footnote. They *do* shrink the compare to a few
SIMD instructions, and they scale cleanly -- 16 more runs is one extra AVX-512
register (two for the index-tracking grid, which also carries the indices). But a
cheaper compare is not the bottleneck: producing **one element per horizontal
reduction, with a memory read each step**, is. They optimize a non-problem and keep
the real one.

## Asymptotics: why merge beats re-sort

`re-sort` is the strongest scalar-free competitor, so it is worth the asymptotic
comparison. With `B = T` (one bucket per thread), `w` SIMD lanes, the per-thread work is:

$$ \text{merge} = O\!\left(\frac{n}{T\,w}\,\log_2\frac{T}{w}\right), \qquad
   \text{re-sort} = O\!\left(\frac{n}{T\,w} + \frac{n}{T\,w}\,\log_2\frac{n}{T\,w}\right) $$

Re-sort pays a gather pass ($\frac{n}{Tw}$) **plus** a sort whose log factor is
$\log_2\frac{n}{Tw}$. The merge's log factor is only $\log_2\frac{T}{w}$, and since
$\frac{T}{w} \ll \frac{n}{Tw}$ at any real `n`, the merge is asymptotically better --
*and* it skips the extra pass. The takeaway: **the extra trip through memory to make
the runs contiguous costs more than running the streaming merger over them in place.**

Underneath the asymptotics is a class distinction: **a merge is an *online* algorithm.**
It emits the next output element as soon as it has seen the heads of its inputs -- it
never needs the whole input materialized, and it can pause and resume (exactly what
[[api|`StreamW`]] exposes). `re-sort` is **offline**: it must have *all* the data
gathered contiguous before it can place the first element. Online streaming versus
offline gather-then-sort is the real reason the extra pass is unavoidable for re-sort
and absent for the merge.

Two re-sort flavors were measured. `re_sort_vqsort` is the stronger (flat ~3.4 ns/elem,
independent of `K`). `re_sort_timsort` deserves a word: re-sorting *already-sorted runs*
is timsort's textbook **best case** -- its galloping run-merge is built for exactly that
-- yet it still loses to the tree (3.85 vs 0.94 at `K = 2`, widening with `K`). Even
timsort's favorable scenario does not catch the SIMD tree ([[08-results]]).

> [!note] "Streaming merger", not "streaming stores"
> The win above is the *streaming merger* -- producers that pull through the tree on
> demand, nothing materialized. It is unrelated to *streaming (non-temporal) stores*,
> which PVSM does **not** use. See the warning in [[06-why-this-design]].

## The three store strategies for the same tree

The last three rows are one tree, three ways to write its output:

- **streaming (aligned) stores** -- emit cache-line-aligned into a buffer, then copy
  back to the caller's array. The copy-back is a second full pass.
- **non-temporal (NT) stores** -- bypass the cache and write aligned, but the result
  still has to be copied back into the input array. That copy reads and writes all of
  `n` again -- more expensive than simply *handing back* the buffer you already filled.
- **cached + capped (PVSM)** -- write **temporally** (cached) straight into a separate
  out-of-place `out` and return it; no copy-back at all. The only cost of going
  out-of-place is reconstructing the head of each bucket's slice with a masked `StoreN`
  at the straddling seam (and a matching masked `LoadN` for short leaves). That masked
  seam is far cheaper than a full extra pass. Mechanics in [[04-how-the-merge-works]].

Returning the auxiliary buffer is what makes the cached path win -- at the cost of
`O(n)` extra space. An in-place variant (streaming over swap-blocks instead of a full
second array) is an open question; see [[07-weaknesses-and-mitigations]].

Reference: the measured ranking of these merges is in [[08-results]]. Design context:
[[06-why-this-design]], [[04-how-the-merge-works]].

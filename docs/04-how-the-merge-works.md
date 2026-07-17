---
title: How the merge works
tags: [merge]
---

# 04 -- How the merge works

`VMM` merges any number of already-sorted runs into one, in a single streaming pass,
keeping the working set in cache. It is the engine under [[03-how-the-sort-works|the
sort]] (each bucket is one merge) and is usable on its own (`VMM::merge`). Source:
`include/vmm/`.

> **Attribution.** This merge implements Origami's Phase 3 — its K-way merge tree —
> from the published paper (Arman & Loguinov, *Origami: A High-Performance Mergesort
> Framework*, VLDB 2022): the `rswap` kernel (Definition 7, written as a bitonic
> network), the branchless binary-merge loop (Algorithm 2), and the 4-way merge tree
> (Section 5.1). Written on Highway; [[06-why-this-design]] maps what comes from the
> paper and what is added here.

The design builds up in four levels: merge two SIMD blocks -> merge four streams ->
nest into a tree -> stream the tree by refilling on demand.

## Level 1 -- merge two W-blocks (`RSwapAD`)

SIMD processes `W` lanes at once (see [[glossary]]), so the smallest step merges two
sorted blocks of `W` elements. Given two sorted W-vectors:

```
block = [1, 3, 5, 8]      (ascending)
carry = [7, 6, 4, 2]      (descending -- the W largest so far, held reversed)
        |
        |  min/max per lane -> two bitonic halves -> sort each half
        v
emit  = [1, 2, 3, 4]      --> output  (the W smallest, ascending)
carry = [8, 7, 6, 5]      --> kept     (the W largest, still descending)
```

Why keep a `carry`? The `W` largest of this step may still be smaller than some
*future* input, so they cannot be emitted yet -- they have to wait. So every step
emits `W` and retains `W`. `RSwapAD` holds that carry in descending order, which lets
the hot loop skip a reverse each iteration (a small, deliberate divergence from the
textbook bitonic merge).

## Level 2 -- merge four streams (`MergerNode`)

A node merges 4 streams into 1 using **three** binary mergers: `ab` and `cd` each
merge a pair into a small buffer, and `join` merges those two buffers:

```
run/stream 0 --\
                ab --> [buf ab] --\
run/stream 1 --/                   \
                                    join --> node output
run/stream 2 --\                   /
                cd --> [buf cd] --/
run/stream 3 --/
```

Why four, and why all three mergers in one struct? Each binary merger carries hot
state (its single descending carry vector and its cursors). `MergerNode` packs `ab`,
`cd`, and `join` (named so it does not collide with the tree's root NODE) in a
**single object**, so when `join` drains `ab` and switches to refilling it, no new
object is loaded -- the registers are already co-located. Fewer spills.
That register locality is the reason the tree is 4-ary instead of plain pairwise.

## Level 3 -- the tree (`WAY` = next power of four)

For `N` runs, the fan-in `WAY` is the next power of four `>= N`, and nodes nest:

| WAY | runs up to | nodes (1 + 4 + 16 + ...) |
|-----|-----------|---------------------------|
| 4   | 4         | 1                         |
| 16  | 16        | 5                         |
| 64  | 64        | 21                        |
| 256 | 256       | 85                        |

Leaves read the runs **in place** from the caller's memory (no copy; a short final
block masks its out-of-run lanes to MAX). Internal nodes fill small intermediate
buffers. The root streams the final output.

### Odd fan-ins: 8 / 32 / 128

A run count whose power-of-two ceiling has an *odd exponent* (8, 32, 128) would waste a
whole binary level as padding in a pure power-of-four tree. So those split into two
balanced power-of-4 subtrees feeding one binary head (`DualTree`, in `DualTree.hpp`).
Same machinery, no wasted level -- the split is selected by the `useDualTree` predicate
in `Entry.hpp`, not carried on the tree itself.

One boundary case gets dedicated handling, settled by measurement: the shallow
leaf-merging roots route **branchy** rather than by `cmov` -- both the standalone WAY=4
tree root and the 8-way subtree root (`way8::`, `OddWay8Branchy.hpp`) -- because at that
shallow depth a predictable branch beats the extra ALU of the `cmov` route. The optimum
flips with tree depth (deeper roots stay branchless), so both forms are kept. (Two runs
are no longer special-cased -- they take the ordinary WAY=4 tree; the capped root makes
that safe.)

## Level 4 -- stream by refill cascade

The tree never materializes intermediate results. A node runs **only when its parent
needs input**:

```
root wants more
  -> its `ab` buffer is empty  -> refill ab
       -> ab wants more        -> its child buffer empty -> refill that child
       -> ... down only as far as needed, then back up
```

Everything off that path stays frozen in cache with its exact state: cursors, the
descending carry, and a 2-state exhaust flag (`Active` -> `Exhausted`; a channel
paused mid-drain is recognized on resume by its cursor sitting on the drained
input's end, so no separate draining state is stored). Only the active
root-to-one-leaf path is hot at any moment -- that is what keeps even a 256-way
merge cache-resident.

This is what makes the merge an **online** algorithm: it emits each output element as
soon as the heads decide it, never holding the whole result, so it can pause and resume
mid-stream. That property is exactly what [[api|`StreamW`]] hands to callers -- pull `n`
items, come back later for more -- and it is the class difference from an *offline*
re-sort, which must have all its input present before it can place a single element
([[merge-alternatives]]).

### A tiny trace (`W = 2`, 4 runs)

```
A=[1,5,9,13]  B=[2,6,10,14]  C=[3,7,11,15]  D=[4,8,12,16]

seed:   ab carry=[2,6]  cd carry=[4,8]    (blocks [1,5]/[3,7] load at the top of each step)

fill buf ab:  rswap([1,5],[2,6]) -> emit [1,2], carry [5,6]
              rswap([9,13],[5,6])-> emit [5,6], carry [9,13]   buf ab = [1,2,5,6]
fill buf cd:  ...                                              buf cd = [3,4,7,8]

join: emit [1,2]     (from ab vs cd heads)
      buf ab spent -> CASCADE: ab resumes -> buf ab = [9,10,13,14]
      emit [3,4]
      buf cd spent -> CASCADE: cd resumes -> buf cd = [11,12,15,16]
      ...
out = [1,2,3,4, 5,6,7,8, 9,10,11,12, 13,14,15,16]
```

The "spent -> cascade -> resume" is the whole engine: producers pause mid-stream and
resume exactly where they left off.

## Branchless where it counts (predictability)

The third hardware check ([[06-why-this-design]]) is predictability. The merge applies
it **surgically**, not everywhere:

- The element-level routing -- *which head is smaller* -- is data-dependent and
  unpredictable. A branch there mispredicts on roughly every other element, so it is
  **branchless**: one compare and a `cmov` pointer advance (the published `bmerge_v3`,
  Algorithm 2), held as a `cmov` by a small xor-mask.
- The loop guards -- *is this buffer drained yet?* -- are **predictable** (a buffer
  drains once, after many iterations). Those are left as **real branches** on purpose:
  the merge translation unit is pinned `#pragma GCC optimize("no-if-conversion")`
  because the compiler otherwise rewrites the guard into a branchless `setne`+`and`,
  which **measured slower**.

Branchless is a tool, not a creed: data-oblivious exactly where the data is
unpredictable, a predictable branch where it is not.

## The capped store -- why the sort needs no copy-back

The root's final SIMD store can straddle the end of the output. There are two internal
modes -- there is **no caller-facing flag**, the public `merge` is *always capped*:

- **capped** -- the path `VMM::merge` and `PVSM::sort` use: the final straddling store is
  a *masked* `StoreN` that stops exactly at the end.
- **uncapped** -- used only internally by the streaming-pull path, where the root writes
  into an owned pool and may overshoot the last block by up to `W-1` into reserved slack.

Because the public merge is always capped, each bucket writes **exactly** its slice of
`out` and never clobbers the next bucket. That is what lets the sort write straight
into one contiguous output -- no padded pool, no copy-back. See
[[03-how-the-sort-works]].

## Buffer sizes (and why small)

The L1 buffers are deliberately tiny (`max(2*W, 32)` items) so the hot inner buffers
stay in L1; growing them only hurts. The L2 (even-level) buffers are larger
(`max(256*W, 4096)`). Nothing is tiered by hand -- the hardware keeps the frequently
touched upper levels hot while deeper buffers spill to L2/L3 naturally.

## What the paper leaves open (and what we filled)

The paper publishes the *algorithms* -- `rswap`, the branchless merge loop, the 4-way
`mtree`. It does not spell out everything an implementation must decide. The gaps, and
where PVSM fills them:

- **Per-role load and store.** The tree is described uniformly, but a leaf, an internal
  node, and the root each behave differently. **Leaves** read their runs in place from
  the caller's array, masking a short final block to MAX (a masked `LoadN`); **internal
  nodes** fill small batch buffers; the **root** streams the final output. Origami's
  source expresses those roles as separate merge routines (`merge_leaf_to_internal`,
  `merge_internal_to_internal`, root-aligned/root-unaligned variants). VMM keeps the
  leaf and internal batch roles on one `mergeCore` skeleton, with only the load and
  drain policy injected; the root stays a separate streamer because its output bound
  and refill guard are different.

  Origami carries a preloaded block register (`a0`) between iterations: its inner
  loop routes the next cursor, swaps/stores the held block, then loads the next block
  into `a0`. VMM rotates
  that pipeline around the other state: it persists only the descending carry and the
  two cursors, leaves the cursors routed at every resume point, and loads the block at
  the top of the next activation. In short, Origami pipelines the data block; VMM
  pipelines the load address. That is what removes the held block and the drain
  pre-emit while preserving the same two-register merge behavior (the measured Alt 4b
  form; the [[code-archaeology]] ledger records why the paper's held block was replaced).
  The root shares the carry/cursor model, but not the exact `mergeCore` batch skeleton:
  a MIN guard pins its head at a drained input's end so it can pause and refill cleanly.
- **The refill cascade.** The paper compresses per-node refill to a single line. Which
  child to refill when a buffer drains, how to re-route, and how the root drives the
  whole stream were specified from the paper's description and derived from that spec.
- **The exhaustion state.** Because PVSM partitions the caller's array **in place** into
  adjacent runs, there is no spare slot for an inter-run sentinel, so the saturation
  trick is unavailable. Each channel carries a plain **2-state** `exhausted` bool (set
  once both its inputs drain and the carry is flushed; a mid-drain pause is re-derived
  from the cursor sitting on the drained input's end, not stored) plus a per-call drain
  policy.
- **The capped, masked output.** Origami's store is non-temporal and aligned only.
  PVSM's cached, masked `StoreN` -- writing *exactly* a bucket's slice with no copy-back
  -- has **no equivalent in the paper**; it exists for the contiguous-bucket layout the
  sort needs ([[merge-alternatives]]).
- **`RSwapAD`.** Our descending-carry variant of `rswap` that skips the per-iteration
  reverse (Level 1, above).

These are the steps where the implementation goes past the paper -- the substance of
what was built, not borrowed.

Next: [[05-choosing-B]]. Reference: [[api]] (`VMM::merge`, `StreamW`). Design: [[06-why-this-design]].

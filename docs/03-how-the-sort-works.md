---
title: How the sort works
tags: [sort]
---

# 03 -- How the sort works

`PVSM::sort` runs four steps. Here is the whole flow, then a worked example.

```
in (n elements, scratched)
  |
  |  1. split into B blocks; sort each block in place
  v
B sorted blocks
  |
  |  2. pick B-1 splitters (pivots)
  v
B-1 pivots
  |
  |  3. partition: cut each block by the pivots (zero-copy spans into `in`)
  v
runs[block][bucket]
  |
  |  4. merge each bucket's B runs straight into out[offset..]  (capped)
  v
out (n elements, sorted)
```

Source: the driver and the public API are in `include/PVSM.hpp`; the phase objects
are in `include/pvsm/Phases.hpp`. See [[api]].

## A worked example

Sort `n = 8` with `B = 2` buckets. Input (will be scratched):

```
in = [7, 2, 5, 1, 8, 3, 6, 4]
```

### Step 1 -- split and block-sort

Cut into `B = 2` blocks of 4, and sort each block in place (in parallel):

```
block 0: [7, 2, 5, 1]  -->  [1, 2, 5, 7]
block 1: [8, 3, 6, 4]  -->  [3, 4, 6, 8]
```

The split is balanced (sizes differ by at most 1) and never empty: the driver only
runs the pipeline when $n \ge B^2$; smaller inputs fall back to a single base sort.

### Step 2 -- pick the pivots

We need `B - 1 = 1` splitter that cuts the value range into 2 ordered parts. The pivot
phase is a **three-layer guard** (`pivotSelectionPhase`):

- **Layer 1 (fast path):** splitter $j$ is the median, across the blocks, of each block's
  quantile $\text{block}\big[(j+1)\cdot s\big]$, with $s = \lfloor \text{blocksize}/B \rfloor$.
  Well balanced on i.i.d. input.
- **Layer 2 (balance guard):** histogram the `B*(B-1)` sampled candidates against those
  medians. Each bucket's fair share is `B-1` candidates, so **"1.6x imbalance" means the
  heaviest bucket would carry ~60% more than that even share** -- a cheap proxy for
  lopsided real buckets. If it does (integer test `max*5 > (B-1)*8`, i.e. `max > 1.6*(B-1)`),
  the medians are too biased; discard them.
- **Layer 3 (flat fallback):** sort the whole candidate pool and take `B-1` equispaced
  ranks (regular sampling), which correlated structure cannot bias.

The guard is what mitigates **structured input** (already-sorted / skewed): it takes a
sorted array's imbalance from ~128x to ~1.0x. It cannot help **low cardinality** (no
dividing values exist), where it deliberately gives up (~0.9*B) -- see
[[07-weaknesses-and-mitigations]].

For this illustration take the splitter to be `S = 4` (a balanced cut). The bucket
rule is then: keep `x` in bucket 0 if `x <= S`, else bucket 1.

### Step 3 -- partition (zero-copy)

Each block is already sorted, so the bucket boundary is just an `upper_bound`. The
pieces are spans that still point into `in` -- nothing is copied:

```
            x <= 4        x > 4
block 0:   [1, 2]        [5, 7]
block 1:   [3, 4]        [6, 8]
```

Reading by bucket:

```
bucket 0 (x <= 4):  runs = { [1,2] , [3,4] }
bucket 1 (x  > 4):  runs = { [5,7] , [6,8] }
```

### Step 4 -- merge each bucket into `out`

Each bucket merges its `B` runs into its own contiguous slice of `out`. Bucket
offsets come from `bucketOffsetsPhase` -- an exclusive scan of the bucket sizes:

```
bucket 0:  merge([1,2], [3,4])  ->  out[0..4) = [1, 2, 3, 4]
bucket 1:  merge([5,7], [6,8])  ->  out[4..8) = [5, 6, 7, 8]
```

Because bucket 0 < bucket 1 by construction, the concatenation is already sorted:

```
out = [1, 2, 3, 4, 5, 6, 7, 8]
```

The merge is the **capped** path: its final SIMD store stops exactly at the bucket
end, so bucket 0 never writes into bucket 1's slice. No repair pass, no copy-back.
See [[04-how-the-merge-works]] and [[glossary]] (capped store).

## Why the phases are named function objects

The four phases (`blockSortPhase`, `pivotSelectionPhase`, `partitioningPhase`,
`bucketOffsetsPhase`) are small named function objects (`inline constexpr` instances of
tiny structs) in `include/pvsm/Phases.hpp`. `PVSM::sort` calls them in order, then runs
the capped per-bucket merge; to experiment with one, you edit that one object -- nothing
is passed by parameter. The last phase,
`bucketOffsetsPhase`, is the exclusive prefix-sum of bucket sizes and owns the
**output-layout policy** (contiguous by default -- `out` holds exactly `n`; swap it to
pad or align each bucket's slice).

`blockSortPhase` needs `B`, but its arguments do not carry it. It receives a tiny
empty tag `Count<B>` so `B` is deduced and stays a compile-time constant (the loops
and `makeArray` still unroll). See [[glossary]] (`Count`).

## Design decisions (the block sort)

- **VQSort as the per-block sort.** The block sort is delegated to the state-of-the-art
  single-thread vector sort (VQSort), not reinvented, so PVSM rides single-core progress
  for free ([[06-why-this-design]]). Its lead was confirmed here against `ska_sort`
  (American-flag), `std::sort` (introsort) and Timsort before it was adopted -- see
  [[08-results]].
- **Counting sort for 1-byte keys.** VQSort has no good `u8`/`i8` path; following its own
  recommendation, those drop to a counting sort (`include/pvsm/CountingSort.hpp`).
- **The bucket count adapts to the machine.** `B` defaults to an auto pick: balanced
  over the threads, and enough buckets to keep each block's sort within ~2x a thread's
  share of L3 (read from the OS into a `PVSM::Profile`). Full rule in [[05-choosing-B]].

Next: [[04-how-the-merge-works]]. Related: [[05-choosing-B]], [[06-why-this-design]].

---
title: Glossary
tags: [reference]
---

# Glossary

The standardized one-letter names (`B`, `n`, `p`, `T`, `W`) show up everywhere; longer
ideas get full names.

## One-letter names

- **B** -- bucket count (a power of two). The width of the parallel split. How it is
  chosen: [[05-choosing-B]].
- **n** -- number of elements to sort.
- **p** -- the thread count the sort runs with (`Profile::threads`, the OpenMP team).
- **T** -- the key type (any trivial numeric: `u8`/`i8`..`u64`/`i64`, `f32`/`f64`),
  deduced from the pointer.
- **W** -- SIMD lanes for `T` on this target (e.g. 16 for `u32` on AVX-512). Runs are
  loaded and merged in blocks of `W`.

## Merge terms

- **run** -- an already-sorted contiguous sequence; the merge's input unit.
- **bucket** -- one of the `B` value-ordered output partitions. Bucket `b`'s input is
  `B` runs (one piece from each block). See [[03-how-the-sort-works]].
- **WAY** -- the merge tree's fan-in = the next power of four `>=` the run count
  (4, 16, 64, 256). Counts whose power-of-two ceiling has an *odd exponent* (8, 32, 128)
  take the **dual tree** instead -- a binary head merging two power-of-4 subtrees,
  selected by the `useDualTree` predicate. See [[04-how-the-merge-works]].
- **Count** -- `Count<B> = std::integral_constant<size_t, B>`. An empty tag passed by
  value so a callable can *deduce* `B` while keeping it a compile-time constant.
- **capped / masked store** -- the final merge store stops exactly at the bucket end,
  so the merge never overshoots into the next bucket. This is what makes the
  contiguous output safe with no repair pass.
- **online algorithm** -- the merge emits output as it reads its inputs, never
  materializing the whole result, and can pause/resume (`StreamW`). Contrast an
  *offline* sort (e.g. re-sort), which needs all input present before it can place a
  single element. See [[merge-alternatives]].

## Phases (the sort)

block-sort `->` pivot-selection `->` partition `->` bucket-offsets `->` merge. The four
phase objects (the last, `bucketOffsetsPhase`, owns the output layout) plus the merge.
See [[03-how-the-sort-works]].

## Configuration

- **Profile** -- the resolved inputs of the auto bucket count (threads, pinned `B`, L3
  size and sharers, ...), each with its **origin**: `given` (a `PVSM::Config` field
  passed to `PVSM::init`), `env` (a `PVSM_*` variable), `detected` (OpenMP / the OS) or
  `default`. See [[api]] and [[05-choosing-B]].

## Layout

- **split** -- the canonical sources under `include/` (`pvsm/` and `vmm/`).
- **single_include** -- the generated one-file builds, proven preprocessor-equivalent
  to the split. See [[build-and-layout]].

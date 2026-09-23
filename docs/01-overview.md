---
title: Overview
tags: [start]
---

# 01 -- Overview

PVSM is a parallel, SIMD sort for large arrays of numbers. The idea in one line:

> Cut the data into `B` value-ordered **buckets**, sort each bucket in parallel,
> and **merge** each bucket's pieces straight into the output.

Because the buckets are already in order (bucket 0 < bucket 1 < ...), concatenating
the sorted buckets gives the sorted array -- no final shuffle.

## When to use it

- You sort millions of any trivial numeric key -- `u8`/`i8` through `u64`/`i64`, and `f32`/`f64`.
- You have several cores and want more throughput than `std::sort`.
- You can give it a separate output buffer (the sort is out-of-place).

## What you get

- Memory: $O(n)$. Work: about $O(\frac{n}{p}\log\frac{n}{p})$ for `p` threads.
- **Out-of-place**: the result lands in a separate `out`; there is no copy-back.
- The merge half, `VMM`, is reusable on its own -- give it any sorted runs and it
  merges them. See [[04-how-the-merge-works]].

## The shape of the code

- `PVSM::sort(...)` is the whole pipeline. See [[02-quickstart]] to call it and
  [[03-how-the-sort-works]] to understand it.
- The phases (block-sort, pivots, partition, bucket-offsets) are small named function objects you
  can read or swap one at a time. See [[03-how-the-sort-works]].

Next: [[02-quickstart]].

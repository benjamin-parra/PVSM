---
title: PVSM / VMM Docs
tags: [index]
---

# PVSM / VMM -- Documentation

Practical, current-state docs for the library. Read them in order, or jump to what
you need. (The dev/process notes -- the "why" and the development history -- live in
`docs-dev/` and are not distributed.)

## Read in order

1. [[01-overview]] -- what this is, and when to reach for it
2. [[02-quickstart]] -- sort an array / merge runs (copy-paste)
3. [[03-how-the-sort-works]] -- the sample-merge sort, with a worked example
4. [[04-how-the-merge-works]] -- the SIMD multiway merge tree
5. [[05-choosing-B]] -- the bucket count `B` and tuning

## Why it is built this way

6. [[06-why-this-design]] -- the design rationale and the three hardware checks
7. [[07-weaknesses-and-mitigations]] -- where it is weak, why, and the open debts
8. [[08-results]] -- the measured numbers (throughput, scaling, energy)

## Reference

- [[api]] -- every public function, with signatures
- [[glossary]] -- one-letter names and terms (`B`, `n`, `T`, `W`, ...)
- [[source-map]] -- which header holds what
- [[merge-alternatives]] -- the merge scorecard: why a SIMD tree and not the others
- [[build-and-layout]] -- split headers vs `single_include`, and the equivalence gate
- [[test-machines]] -- the benchmark platforms, by specification

## Changes and known limitations

`CHANGELOG.md` (repository root): what changed in each version, and the known
limitations (MSVC, NaN, stability, the `sort<512>` stack, heavy duplicates).

## The two namespaces

- `PVSM` -- the parallel sort. Start at [[03-how-the-sort-works]].
- `VMM` -- the multiway merge, usable on its own. Start at [[04-how-the-merge-works]].

> [!note] Notation
> Math is written in LaTeX, e.g. work is about $O(\frac{n}{p}\log\frac{n}{p})$ for
> `p` threads. Everything else is plain ASCII on purpose (no fancy dashes or symbols)
> so the notes parse cleanly in any tool.

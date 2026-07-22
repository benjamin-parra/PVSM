# PVSM — Parallel Vectorized Sample-Merge

Header-only C++23 library for high-throughput sorting on multi-core SIMD CPUs.
It pairs a **parallel sample sort** (`PVSM::sort`) with a **vectorized multiway
merge** (`VMM`), built on [Highway](https://github.com/google/highway) (portable
SIMD) and OpenMP. The sort is **out-of-place** (cached stores straight into a
contiguous output, **no copyback**) and the merge writes **exactly N items** with
no overshoot.

- Memory: `O(n)` · Expected work: `O(n/p · log(n/p))` for `p` partitions/threads.
- Two public namespaces:
  - `PVSM` — the sort (Parallel Vectorized Sample-Merge).
  - `VMM`  — the merge (Vectorized Multiway Merge), usable standalone.

## Performance

Measured on **Patagon** (AMD EPYC 9534, 64 cores, AVX-512, 12 memory channels).
The full data — every sorter, key type and size — lives in
[`bench/results/patagon/`](bench/results/patagon/); the figures below are rendered
straight from those CSVs by
[`bench/plot_patagon_figures.py`](bench/plot_patagon_figures.py).

**Throughput depends on problem size.** Sample-merge builds a bucket/merge tree
whose fixed cost is amortized over `N`: on tiny inputs that setup dominates, but as
`N` grows PVSM overtakes the parallel field around ~300K–1M keys and leads the nearest
rival (ips4o) by up to ~5.5×, narrowing to ~2.8× at 256M as memory bandwidth binds.

![Throughput vs. problem size — PVSM overtakes the parallel field near 300K–1M keys and leads the nearest rival by up to ~5.5×.](bench/results/figures/throughput.png)

**It stays the fastest line across the whole thread sweep.** PVSM's *serial* core
already rivals vqsort — the fastest single-thread sorter, which ships no parallel
scheme — and with threads it pulls away. The honest trade-off: PVSM's parallel
*speed-up factor* is smaller than its rivals', precisely because its serial baseline
is already several× faster; the win is in absolute time, not scaling efficiency.

![Parallel scaling — PVSM is the fastest line at every thread count from 1 to 64.](bench/results/figures/scaling.png)

**And it does the work for far less energy** (RAPL package) — 4.6–38× less than the
parallel field per element here, which is the whole motivation for vectorized
sorting.

![Energy per element — PVSM uses 4.6–38× less energy than the parallel field.](bench/results/figures/energy.png)

**It holds up on every input shape, not just uniform random.** The pivot phase guards
against skew (median candidates, a balance check, an equispaced-rank fallback), so
sorted, reversed and skewed inputs barely move PVSM — a 1.16× spread across nine
distributions — while it keeps a 3.1–5.4× lead over ips4o. The one case that still hurts is
very low cardinality (heavy duplicates); see [07-weaknesses](docs/07-weaknesses-and-mitigations.md).

![Robustness across nine input distributions — PVSM stays flat where structured inputs would bias a naive sample sort.](bench/results/figures/distributions.png)

**Why the merge is a tree.** The multiway merge was chosen by measuring it against the
alternatives. A heap / priority-queue and pairwise `std::merge` blow up as the number of
runs grows; re-sorting the concatenation (concat + vqsort) is competitive in cache but
degrades with size — whereas the VMM tree is essentially size-invariant and wins at
scale. (`gnu_multiway_merge`, a scalar loser-tree, tracks the heap curve.)

![VMM vs. the merge alternatives — by number of runs (left) and by problem size (right).](bench/results/figures/merge_kernels.png)

Figures are `i32` keys at full load; other key types (`i8`..`i64`, `f32`/`f64`) and
sizes are in the CSVs. These are single-node numbers — a multi-threaded Origami
comparison is still open (see `docs/`).

## API

```cpp
#include "PVSM.hpp"          // or "VMM.hpp" for the merge only

// --- sort ---------------------------------------------------------------
PVSM::sort(in, out, n);       // auto bucket count; out holds exactly n (any alignment)
PVSM::sort<B>(in, out, n);    // explicit bucket count B (power of two)
std::vector<T> v = PVSM::sort(in, n);   // allocates + returns the result
// NOTE: `in` is SCRATCHED (the block-sort phase sorts it in place); the result is `out`.

// --- multiway merge -----------------------------------------------------
VMM::Runs<T> runs = /* std::vector<std::span<T>>, each span already sorted ascending */;
std::vector<T> m = VMM::merge(runs);    // allocate + return, exactly totalItems(runs)
VMM::merge(runs, out);                  // into your buffer (exactly totalItems(runs))

VMM::Stream<T> s = VMM::StreamW(runs, chunk);   // chunked / streaming
while (s) { auto got = s.pull(dst); /* consume got == dst[0..got.size()) */ }
```

`T` deduces from the arguments — no explicit template parameter needed at the call
site. Supported key types: `u8/i8` (counting-sort base case) through `u64/i64`,
`f32/f64`.

## Repository layout

```
include/                 split source (canonical, header-only)
  PVSM.hpp  VMM.hpp       public umbrella headers
  vmm/                    the multiway merge (VMM), grouped by responsibility:
    kernel/               SIMD merge machinery — RSwap, OddWay8Branchy, Types,
                          LeafOps, MergeCore, Merge2Way
    tree/                 the K-way merge tree — Merge4WayNode, Tree, Odd
    Entry.hpp            public merge entry points / run-count dispatch
  pvsm/                   the sample-sort phases (Hardware, CountingSort, Phases);
                          the driver lives in PVSM.hpp
single_include/          GENERATED single-file amalgamations: PVSM.hpp, VMM.hpp
tools/                   amalgamate.py (regenerate single_include) + check_equiv.sh
tests/                   pvsm_check.cpp — correctness (ctest target `pvsm_check`)
bench/                   pvsm_bench.cpp + scripts/ results/ plots/
third_party/             OPTIONAL, not tracked — see "Origami" below
```

Public namespaces are top-level `PVSM` / `VMM`; the internals live in
`PVSM::internal` (sort) and `hwy::HWY_NAMESPACE::vmm::internal` (merge kernel).

### Split vs single-include

The split under `include/` is the canonical source. The two amalgamations in
`single_include/` are **generated** from it (`tools/amalgamate.py`) and are
**preprocessor-equivalent** — the same translation unit, so identical codegen and
performance. To use the library elsewhere, copy **one header**:

- `single_include/PVSM.hpp` — the full sort + merge.
- `single_include/VMM.hpp`  — the multiway merge only.

`tools/check_equiv.sh <header> include single_include` asserts the split and the
amalgamation still preprocess to the identical token stream (the regression gate
used whenever the layout changes).

## Build

Dependencies (system-installed): Highway (`hwy` + `hwy_contrib`), `cpuinfo`
(probes L3 for the auto bucket count), OpenMP, pthreads. On Arch/WSL:

```bash
pacman -S --needed cmake gcc highway cpuinfo
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./bin/pvsm_check                                 # ctest target; "TOTAL: N pass, 0 fail"
./bin/pvsm_bench <B> <threads> <full|lowcard> <n> <reps>
```

Executables land in `bin/` (gitignored). The header-only `pvsm` INTERFACE target
carries the `include/` path for consumers.

## Bucket count and memory channels

`PVSM::sort(p, n)` (auto-fit) picks the bucket count `B` from `N`, the thread
count, and L3 — each block (and its merge working set) should fit a thread's
share of L3.

On machines with **several memory channels** it pays to use **more buckets than
threads (2×–4×)**: with spare bandwidth, smaller blocks stay cache-resident and
the block sort scales — measured **~10–20% faster** at large `N` (2²⁷–2²⁸) on a
32-core / 8-channel Zen3. On **2 channels** (a typical laptop) that win is masked
by the bandwidth wall and the optimum is flat at `B ≈ threads`.

Two ways to use it:

1. **Explicit** — pass the `B` you want (e.g. 2×–4× threads on a multi-channel box):
   ```cpp
   PVSM::sort<64>(in, out, n);     // 64 buckets
   ```
2. **Auto-fit, channel-aware** — `cpuinfo` cannot read the channel count (it is
   not in CPUID), so it is a manual knob: `memChannels()` in
   [`include/pvsm/Hardware.hpp`](include/pvsm/Hardware.hpp) (default `2`), or at
   configure time with `-DPVSM_MEM_CHANNELS=N`. Then the auto path widens blocks by
   itself. At the default `2` (or any single-L3 part) the behaviour is identical
   to `B ≈ threads`, no regression.

## Correctness & benchmark

- `pvsm_check` (in `tests/`) is the regression suite: it canary-checks every
  `VMM::merge` for zero overshoot, compares `VMM::merge`/`StreamW`/`PVSM::sort`
  against `std::sort` for many run/bucket shapes and sizes (1- and 8-thread), and
  is AddressSanitizer-clean.
- `pvsm_bench` compares `PVSM::sort` against `std::sort`. Experimental CSV/figures
  go under `bench/results/` and `bench/plots/` (gitignored). The one exception is the
  **canonical Patagon headline set** — the CSVs in
  [`bench/results/patagon/`](bench/results/patagon/), the figures rendered from them,
  and [`plot_patagon_figures.py`](bench/plot_patagon_figures.py) — tracked and shown
  under [Performance](#performance).

## Attribution

The multiway merge (`VMM`) implements the K-way merge tree of **Origami's Phase 3**
(Arman & Loguinov, *Origami: A High-Performance Mergesort Framework*, VLDB 2022):
the `rswap` two-register kernel (Definition 7, realized here as a bitonic network),
the branchless binary-merge loop (Algorithm 2), and the 4-way merge tree with
per-node buffers (Section 5.1). The implementation is written on
[Highway](https://github.com/google/highway) and adds its own streaming entry
points, exhaustion handling and output path; the design notes in [`docs/`](docs/)
map what comes from the paper and what is added here.

## License

This library (`include/`, `single_include/`, `tools/`, `tests/`, `bench/`) is
**MIT** — see [LICENSE](LICENSE).

**Origami is not bundled.** The `pvsm_bench` benchmark can optionally compare
against [Origami](https://github.com/arif-arman/origami-sort) (Arman & Loguinov,
Texas A&M), which is **GPLv3** and therefore not distributed with this MIT
library. To enable the comparison, place its headers under `third_party/origami/`
and configure with `-DPVSM_BENCH_ORIGAMI=ON`; the default build needs no Origami
and `third_party/origami/` is gitignored.

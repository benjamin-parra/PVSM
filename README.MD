# PVSM — Parallel Vectorized Sample-Merge

**Version 0.1.0** (`PVSM_VERSION_STRING`) — see [CHANGELOG.md](CHANGELOG.md) for the
changes and the known limitations.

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
The benchmarks, the full data — every sorter, key type and size — and the figures
rendered from it live in the separate **pvsm-bench** repository; this repository
holds only the library.

**Throughput depends on problem size.** Sample-merge builds a bucket/merge tree
whose fixed cost is amortized over `N`: on tiny inputs that setup dominates, but as
`N` grows PVSM overtakes the parallel field around ~300K–1M keys and leads the nearest
rival (ips4o) by up to ~5.5×, narrowing to ~2.8× at 256M as memory bandwidth binds.

**It stays the fastest line across the whole thread sweep.** PVSM's *serial* core
already rivals vqsort — the fastest single-thread sorter, which ships no parallel
scheme — and with threads it pulls away. The honest trade-off: PVSM's parallel
*speed-up factor* is smaller than its rivals', precisely because its serial baseline
is already several× faster; the win is in absolute time, not scaling efficiency.

**And it does the work for far less energy** (RAPL package) — 4.6–38× less than the
parallel field per element here, which is the whole motivation for vectorized
sorting.

**It holds up on every input shape, not just uniform random.** The pivot phase guards
against skew (median candidates, a balance check, an equispaced-rank fallback), so
sorted, reversed and skewed inputs barely move PVSM — a 1.16× spread across nine
distributions — while it keeps a 3.1–5.4× lead over ips4o. The one case that still hurts is
very low cardinality (heavy duplicates); see [07-weaknesses](docs/07-weaknesses-and-mitigations.md).

**Why the merge is a tree.** The multiway merge was chosen by measuring it against the
alternatives. A heap / priority-queue and pairwise `std::merge` blow up as the number of
runs grows; re-sorting the concatenation (concat + vqsort) is competitive in cache but
degrades with size — whereas the VMM tree is essentially size-invariant and wins at
scale. (`gnu_multiway_merge`, a scalar loser-tree, tracks the heap curve.)

Numbers are `i32` keys at full load; other key types (`i8`..`i64`, `f32`/`f64`) and
sizes are in pvsm-bench. These are single-node numbers — a multi-threaded Origami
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

// --- configuration (optional) -------------------------------------------
const PVSM::Profile& p = PVSM::init();         // detect once + start the OpenMP pool
PVSM::init({.threads = 8, .force = true});     // pin fields (PVSM_* env vars work too)
std::cout << p << '\n';                        // every field with its origin
```

`T` deduces from the arguments — no explicit template parameter needed at the call
site. Supported key types: `u8/i8` (counting-sort base case) through `u64/i64`,
`f32/f64`. Floats may hold ±inf, NaN is not supported. The sort is not stable (for
floats, a permutation under `==`: zeros may change sign when both signs occur), and
`sort<B>` keeps `B x B` tables on the caller's stack (~8.4 MB for `sort<512, int64_t>`;
the auto entry stops at 256) — details in [docs/reference/api.md](docs/reference/api.md).

## Repository layout

```
include/                 split source (canonical, header-only)
  PVSM.hpp  VMM.hpp       public umbrella headers
  vmm/                    the multiway merge (VMM), grouped by responsibility:
    kernel/               SIMD merge machinery — NoIfConversion (the GCC pin), RSwap,
                          OddWay8Branchy, Types, LeafOps, MergeCore
    tree/                 the K-way merge tree — MergerNode (state), RefillProtocol,
                          Tree, DualTree
    Entry.hpp             merge / MergeStream entry points, run-count dispatch
  pvsm/                   the sort: Version, Hardware (OS cache topology), Parallel
                          (OpenMP), Profile (Config/Profile/init, the auto-B rule),
                          CountingSort, Phases; the driver lives in PVSM.hpp
single_include/          GENERATED single-file amalgamations: PVSM.hpp, VMM.hpp
tools/                   dev tools: amalgamate.py (regenerate single_include),
                         check_equiv.sh, the codegen gate (asm_gate.sh + gate_probe.cpp)
                         and the G2 timer (pvsm_bench.cpp + g2_bench.sh)
tests/                   correctness suite (ctest)
```

Public namespaces are top-level `PVSM` / `VMM`; the implementation lives in
`PVSM::detail` (sort), `VMM::detail` (merge adapters) and
`hwy::HWY_NAMESPACE::vmm::detail` (the per-target merge kernel).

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

Dependencies (system-installed): Highway (`hwy` + `hwy_contrib`), OpenMP, pthreads.
The cache topology the auto bucket count needs is read from the OS (Linux sysfs,
Windows `GetLogicalProcessorInformationEx`, macOS `sysctl`). On Arch/WSL:

```bash
pacman -S --needed cmake gcc highway
```

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./bin/pvsm_check                                 # ctest target; "TOTAL: N pass, 0 fail"
./bin/pvsm_bench <B> <threads> <full|lowcard> <n> <reps>   # G2 timer
```

Executables land in `bin/` (gitignored). The header-only `pvsm` INTERFACE target
carries the `include/` path for consumers.

### Compilers

- **Linux:** GCC ≥ 13 and Clang (`-std=c++23 -fopenmp`). The test suite passes with
  g++ 16.2 and clang 22 on x86-64; g++ 13.3 builds it; aarch64 (NEON, SVE) and riscv64
  (RVV) cross-compile.
- **Windows: clang-cl** (MSVC ABI) against a Highway built with clang-cl, with
  `/std:c++20 -openmp` — verified by cross-compiling and running the sort under Wine.
  `/std:c++latest` currently fails with the MSVC STL for the reason below.
- **MSVC (cl.exe) is not supported.** Its STL instantiates `std::span<MergerNode>`
  while `MergerNode` is still incomplete (a node holds a span of its own children),
  which does not compile; and in optimized cl.exe builds Highway compiles VQSort
  without its vector paths (`VQSORT_COMPILER_COMPATIBLE = 0`, a HeapSort fallback),
  so the block sort would lose its base case anyway. Use clang-cl.

## Bucket count

`PVSM::sort(in, out, n)` (auto) picks the bucket count `B` from `n`, the thread
count and the L3 topology, as resolved once into a `PVSM::Profile`:

- **1 thread:** no merge at all — base sort + one copy (10–27% faster than the
  best `B`-way merge on one thread).
- **Balance:** at least the smallest power of two `≥ max(4, threads)` that splits
  evenly enough over the threads (6 threads → 16, 12 → 32). `B = 8` on 6 threads
  leaves two threads with an extra round: measured 29–62% slower.
- **Cache-resident blocks (3+ threads):** blocks of ~2× a thread's share of its
  L3 (`L3 / threads on that L3`), so large inputs get more buckets than threads.
  At most 256.

Worst loss against the best `B` of a full sweep: 8.4% on a 6-core Zen3 desktop,
4.8% on a 32-core Zen3, 1.5% on a 64-core Zen4
([docs/05-choosing-B.md](docs/05-choosing-B.md)).

The Profile is resolved by `PVSM::init()` — or lazily by the first auto sort —
field by field from what you pass (`PVSM::Config`), then `PVSM_*` environment
variables, then detection (OpenMP threads; L3 size and sharers from the OS), then
explicit defaults (L3 8 MiB, sharers = threads). Each field records where its value
came from, and the Profile prints itself:

```cpp
PVSM::init({.threads = 12});
std::cout << PVSM::init() << '\n';
// threads=12 (given), buckets=auto (default), l3Bytes=32 MiB (detected), l3Sharers=12 (detected),
// l3Instances=1 (detected), l3TotalBytes=32 MiB (detected), l1dBytes=32 KiB (detected), l3Level=3 (detected)
std::size_t B = PVSM::init().bucketsFor<std::uint32_t>(n);   // the B the auto sort uses
```

Or pass `B` explicitly:

```cpp
PVSM::sort<64>(in, out, n);     // 64 buckets
```

## Correctness & benchmark

`ctest` runs five suites (in `tests/`), each printing `TOTAL: N pass, M fail`:

- `pvsm_check` — canary-checks every `VMM::merge` for zero overshoot and compares
  `VMM::merge`/`StreamW`/`PVSM::sort` against `std::sort` for many run/bucket shapes
  and sizes (1- and 8-thread); AddressSanitizer-clean.
- `n1_layout` — `VMM::merge`/`Stream` over runs in adversarial memory layouts.
- `pivot_robustness` — partition balance on skewed / low-cardinality / sorted input.
- `inf_check` — ±inf keys through `PVSM::sort` and `VMM::merge`.
- `profile_check` — `Config`/`Profile`/`init`, the auto-B rule, the explicit defaults.
- `pvsm_bench` (in `tools/`) is the minimal `PVSM::sort<B>` timer the G2 performance
  gate (`tools/g2_bench.sh`) runs. Comparisons against other sorters, and all
  published results, live in the pvsm-bench repository.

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

This library (`include/`, `single_include/`, `tools/`, `tests/`) is
**MIT** — see [LICENSE](LICENSE). No Origami code is included (Origami is GPLv3;
the optional comparison against it lives in pvsm-bench).

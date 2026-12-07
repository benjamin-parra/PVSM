# Changelog

PVSM follows [semantic versioning](https://semver.org). While the major version is 0
the algorithm's known debts are closed, but the API may still change between minor
versions.

## 0.1.1 — attribution

Credits Turbo-Histogram (Powturbo, BSD 2-Clause) for the form of the 1-byte counting pass, in `THIRD_PARTY_NOTICES.md` and the header of `CountingSort.hpp`. The only other change is the version number. The code is the same as in 0.1.0, which is the version the published measurements used.

## 0.1.0 — first release

Changes since `09ec796` ("fix ARM-SVE").

### Fixed

- **±inf in `f32`/`f64` keys.** The kernels padded short final blocks and guard
  buffers with `numeric_limits<T>::max()`/`lowest()`, which sort *inside* the range of
  a float that holds ±inf: a real `+inf` sorted after the pad and the capped store
  emitted `FLT_MAX`/`DBL_MAX` instead. The sentinels are now
  `hwy::PositiveInfOrHighestValue` / `NegativeInfOrLowestValue`. Regression test:
  `tests/inf_check.cpp` (444 cases; the pre-fix code fails 346 of them).
- **ODR / multiple definitions.** The phase lambdas and `baseSort` were non-`inline`
  namespace-scope variables in a header: two translation units including `PVSM.hpp`
  failed to link with g++. They are now `inline constexpr` function objects (one
  object across TUs, same codegen).
- **Scalable SVE / RVV.** Sizeless vectors cannot be class members: the carry slot
  keys on `HWY_HAVE_SCALABLE || HWY_TARGET_IS_SVE` (SVE_256 and SVE2_128 define the
  former as 0 but are still sizeless), so RVV compiles too (checked with
  `-fsyntax-only`, not run on hardware).
- **Merge tree init with small child batches.** A non-root internal node could seed
  its join carry from an empty buffer and read guard paint, giving wrong output or a
  segfault (seen with `i16`/`u16` and K > 128). Every internal node now drives its
  buffers non-empty before seeding. Regression test: `tests/deep_tree_check.cpp`
  (716 failures before, 0 of 75 600 after). Measured A/B: no performance change.
- **`MS_L1_ITEMS` / `MS_L2_ITEMS` overrides.** Values that are not a multiple of the
  lane count made the cursors run past the buffer end. They now round up to a
  multiple of W. Defaults are unchanged. Regression test:
  `tests/buffer_override_check.cpp`.
- **`VMM::merge` with runs anywhere in memory (N1).** When the second run of a leaf
  pair ended (W-rounded) exactly where the first began, the leaf kernel read a live
  cursor as the other run's end and drained the pair early (unsorted output). The
  leaf kernel now compares each cursor only with its own run's end (the side bit
  persists in `Merger::loadFromIsB`, inside existing padding: `sizeof(Merger)` is
  unchanged). `PVSM::sort` was never affected. Regression test: `tests/n1_layout.cpp`
  (258 000 cases over adversarial layouts).
- **Cache detection never asserts.** A missing or zero L3 used to leave the auto
  bucket count at 512 silently (and `sort<512, int64_t>` overflows the default stack);
  unreported values now fall back to explicit defaults marked `default` in the Profile.

### Changed

- **Auto bucket count.** `T = 1` thread: no merge (base sort + copy, 10–27% faster
  than any merge). Otherwise the smallest power of two `>= max(4, T)` whose static
  rounds are within 1/8 of even, raised to blocks of ~2x a thread's share of its L3
  (`2 * L3 / min(T, sharers)`) from 3 threads on; capped at 256 (512 was never
  optimal). Worst loss against the per-point best `B` of a full sweep: 8.4% / 4.8% /
  1.5% on a 6-core Zen3 desktop, a 32-core Zen3 and a 64-core Zen4 (previous rule:
  up to 60%). Memory channels are no longer an input.
- **`PVSM::init` / `Config` / `Profile` (new API).** `init(config)` resolves the
  inputs of the auto rule once — each field from the `Config`, a `PVSM_*`
  environment variable, detection or an explicit default, and records which — sets
  OpenMP's thread count and starts the pool. The `Profile` prints itself
  (`to_string()`, `operator<<`, `std::format`) and answers `bucketsFor<T>(n)`, the `B`
  the auto sort uses. Without `init()`, the first auto sort resolves it lazily.
- **No cpuinfo dependency.** The L3 size / sharers / instance count and the L1d come
  from the OS: Linux sysfs, Windows `GetLogicalProcessorInformationEx`, macOS
  `sysctlbyname` (L2 on machines without L3). On the three reference machines (a
  6-core Zen3 desktop, a 32-core Zen3, a 128-CPU Zen4 node) the detection and every
  auto `B` of a `n = 2^20..2^30 x T = 1..nproc x {int32, int64}` grid match the
  cpuinfo-based code.
- **Removed:** `memChannels()` and `-DPVSM_MEM_CHANNELS`; the `internal` getters
  `l3Bytes()`, `l3TotalBytes()`, `l3Sharers()`, `l1dBytes()` (read the `Profile`).
- **Implementation namespaces** are `PVSM::detail`, `VMM::detail` and
  `hwy::HWY_NAMESPACE::vmm::detail` (were `internal`); the bitonic primitives moved
  out of Highway's own namespace into `vmm::detail`.
- **Code layout (no behavior change, gated by codegen fingerprints and benches):**
  no `using namespace std` in headers; one `PVSM_NO_IF_CONVERSION_BEGIN/END` pin; the
  phases are named function objects; every OpenMP pragma and call lives in
  `pvsm/Parallel.hpp` (`parallelFor`), so `VMM.hpp` no longer includes `<omp.h>`;
  `BitonicSort` and `BitonicSortScalable` share one `HalfCleaner` step
  (`BitonicMerge`: compile-time strides on fixed-width targets, a loop over
  `Lanes(d)` on SVE/RVV); `MergerNode` keeps its state and its seed/produce/refill
  protocol lives in `vmm/tree/RefillProtocol.hpp`.
- **Repository:** the library only. Benchmarks, results, figures and the B-tuning
  probes moved to the pvsm-bench repository, the Python bindings to pvsm-python.
  `tools/pvsm_bench.cpp` stays as the G2 performance-gate timer.

### Added

- `PVSM_VERSION_MAJOR/MINOR/PATCH`, `PVSM_VERSION_STRING`; `project(PVSM VERSION 0.1.0)`.
- Tests: `inf_check` (±inf), `n1_layout` (run layouts), `profile_check`
  (Config/Profile/init, the auto rule, defaults) — CTest runs all five suites.
- Dev tools: `gate_probe` also instantiates `PVSM::sort`; `check_equiv.sh` fails when
  a side does not preprocess; `g2_bench.sh` removes two layout biases measured with an
  A/A control and `g2_analyze.py` gives the bootstrap verdict.

### Known limitations

- **MSVC (`cl.exe`) is not supported.** Its STL instantiates `std::span<MergerNode>`
  while `MergerNode` is incomplete, and optimized cl.exe builds of Highway fall back
  from VQSort to HeapSort. On Windows use clang-cl with `/std:c++20` (`/std:c++latest`
  hits the same MSVC-STL span issue today).
- **NaN is not supported** (no total order). ±inf is.
- **Not stable.** Floats come out as a permutation under `==`: with both `-0.0` and
  `+0.0` present, zeros may change sign. Integers are bit-exact.
- **Stack:** `sort<B>` keeps its `B x B` tables on the calling thread's stack —
  ~2.1 MB for `sort<256, int64_t>`, ~8.4 MB for `sort<512, int64_t>` (overflows the
  default 8 MB main-thread stack). The auto entry never picks more than 256.
- **Heavy duplicates / low cardinality:** with few distinct values the pivots cannot
  split the load (the balance guard detects it and gives up, ~0.9·B imbalance), and
  duplicates are never collapsed — see `docs/07-weaknesses-and-mitigations.md`.
- `VMM::merge` runs must be pairwise disjoint or identical (partially overlapping runs
  are unsupported).

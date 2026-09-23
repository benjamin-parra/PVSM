---
title: Build and layout
tags: [reference]
---

# Build and layout

## Two ways to consume the library

- **Split** (canonical): include `include/PVSM.hpp` (or `include/VMM.hpp`), which pulls
  the small headers under `pvsm/` and `vmm/`.
- **Single file**: copy one of `single_include/PVSM.hpp` or `single_include/VMM.hpp`.

The single-file headers are **generated** from the split by `tools/amalgamate.py`. They
are **preprocessor-equivalent** to the split: the same translation unit, so identical
codegen and speed -- they are a packaging convenience, not a second implementation.

## The equivalence gate

```sh
tools/check_equiv.sh PVSM.hpp include single_include
```

It preprocesses the header through both include roots and compares the token stream
(sha256). `IDENTICAL` means the split and the amalgam are literally the same
translation unit. This is the deterministic check run whenever the layout changes --
no noisy performance A/B needed. Regenerate the single-file builds with
`tools/amalgamate.py`, then run the gate.

## Dependencies (system-installed)

Highway (`hwy` + `hwy_contrib`), OpenMP, pthreads. The cache topology the auto bucket
count needs is read from the OS (`include/pvsm/Hardware.hpp`); there is no other
dependency.

```sh
pacman -S --needed cmake gcc highway    # Arch / WSL
```

## CMake

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./bin/pvsm_check                                 # prints: TOTAL: N pass, 0 fail
./bin/pvsm_bench <B> <threads> <full|lowcard> <n> <reps>   # G2 timer
```

- Built executables land in `bin/` (gitignored).
- `project(PVSM VERSION ...)` must match `PVSM_VERSION_STRING` in
  `include/pvsm/Version.hpp`; configuring fails otherwise.
- Runtime configuration (thread count, pinned `B`, cache sizes) goes through
  `PVSM::init` or the `PVSM_*` environment variables, not the build ([[api]]).
- `pvsm_bench` (`tools/pvsm_bench.cpp`) only times `PVSM::sort<B>` for the G2 gate
  (`tools/g2_bench.sh`). Benchmarks against other sorters live in pvsm-bench.

## Compilers and platforms

| toolchain | status |
|---|---|
| GCC >= 13, Clang (Linux x86-64) | supported; test suite passes with g++ 16.2 and clang 22; g++ 13.3 builds it |
| aarch64 (NEON, SVE) / riscv64 (RVV) | cross-compiles (`-fsyntax-only` with g++ and clang); not run on hardware |
| clang-cl (Windows, MSVC ABI) | supported with `/std:c++20 -openmp` and a Highway built with clang-cl; cross-compiled with xwin and run under Wine (sort + cache detection correct) |
| clang-cl `/std:c++latest` | fails today: the MSVC STL instantiates `std::span<MergerNode>` with an incomplete type (below) |
| MSVC `cl.exe` | **not supported** |
| MinGW-w64 g++ | used before on Windows (AVX-512 needs `-Wa,-muse-unaligned-vector-move`, [[test-machines]]); not re-tested for 0.1.0 |

**Why not cl.exe.** `MergerNode` holds `std::span<MergerNode> children` (its four children
in the tree's node pool), a member whose element type is the class being defined. The
libstdc++ and libc++ spans accept that; the MSVC STL instantiates iterator arithmetic on
the incomplete type and fails to compile. Independently, in optimized cl.exe builds
Highway disables VQSort's vector paths (`VQSORT_COMPILER_COMPATIBLE = 0` in
`hwy/contrib/sort/shared-inl.h`), so `hwy::VQSort` -- the block sort's base case -- would
run a HeapSort. The code is not changed to accommodate cl.exe; clang-cl is the Windows
path.

Reference: [[source-map]] and [[api]].

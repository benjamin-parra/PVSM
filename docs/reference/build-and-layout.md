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

Highway (`hwy` + `hwy_contrib`), `cpuinfo` (probes L3 for the auto bucket count),
OpenMP, pthreads.

```sh
pacman -S --needed cmake gcc highway cpuinfo    # Arch / WSL
```

## CMake

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./bin/pvsm_check                                 # prints: TOTAL: N pass, 0 fail
./bin/pvsm_bench <B> <threads> <full|lowcard> <n> <reps>
```

- Built executables land in `bin/` (gitignored).
- `-DPVSM_MEM_CHANNELS=N` sets the memory-channel knob (unused by the auto rule since
  the per-thread-L3 policy; [[05-choosing-B]]).
- The Origami comparison in `pvsm_bench` is **optional and off by default** (Origami is
  GPLv3 and not bundled). Place its headers under `third_party/origami/` and configure
  with `-DPVSM_BENCH_ORIGAMI=ON` to enable it.

Reference: [[source-map]] and [[api]].

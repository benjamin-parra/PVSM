---
title: Test machines
tags: [reference]
---

# Test machines

The benchmark platforms referenced in the pvsm-bench results and throughout the docs.
Listed **by specification** so results are reproducible without access to the
specific host. Two properties drive most of the sort's behaviour and are called out
per machine: **SIMD width** (AVX2 vs AVX-512) and **memory bandwidth** (channels).
Neither is an input of the auto bucket count, which reads only the thread count and
the L3 topology ([[05-choosing-B]]); the per-thread L3 share captured the best `B` on
2-, 8- and 12-channel machines alike.

## Laptop — Intel Core i5-1135G7 (Tiger Lake)

| | |
|---|---|
| Cores / threads | 4C / 8T (HyperThreading) |
| Clock | 2.4 GHz base, ~4.2 GHz turbo |
| SIMD | **AVX-512** (F/BW/CD/DQ/IFMA/VBMI/VL) — throttles under sustained AVX-512 |
| L1 | 48 KiB L1d + 32 KiB L1i per core |
| L2 | 1.25 MiB per core (5 MiB total) |
| L3 | 8 MiB shared |
| Memory | 8 GB LPDDR4x-4267 (configured 3733), **2 channels** |
| Toolchains | WSL2 g++ (GCC 16.x); Windows-native MinGW (needs `-Wa,-muse-unaligned-vector-move`) |

**2 channels → bandwidth-poor.** Wall-clock of AVX-512 sorts swings ±15–28% from
thermal throttling, so verdicts on this box use `perf` cycles/instructions, not wall
time.

## Logen — AMD Ryzen Threadripper PRO 5975WX (Zen3)

| | |
|---|---|
| Cores / threads | 32C / 32T (**SMT disabled**), 1 socket, 1 NUMA node |
| Clock | up to 4.56 GHz boost |
| SIMD | **AVX2, no AVX-512** (Origami's AVX-512 path does not run here) |
| L1 | 32 KiB L1d + 32 KiB L1i per core |
| L2 | 512 KiB per core (16 MiB total) |
| L3 | 128 MiB total — 4 CCX × 32 MiB (each 32 MiB shared by 8 cores) |
| Memory | 256 GB DDR4, **8 channels** (WRX80 platform) |
| OS / toolchain | Arch Linux, kernel 6.17, GCC 15.2 |

**8 channels → bandwidth-rich.** At large `n` the auto rule gives more buckets than
threads: blocks of ~2× a thread's 4 MiB share of its 32 MiB CCX L3. Primary platform
for the multithreaded and energy benchmarks and for the G2 gate; isolate each A/B
variant in its own process (cross-variant cache/allocator coupling corrupts the
comparison).

## Patagon — Universidad Austral de Chile HPC cluster

The node used for the AVX-512 and energy benchmarks ([[08-results]]).

| | |
|---|---|
| Node / CPU | nodeGPU02 — AMD EPYC 9534 (Zen4) |
| Cores / threads | 64 cores (OpenMP capped at 64) |
| SIMD | **AVX-512** (Highway target AVX3_DL) — 16 `i32` lanes; Origami's AVX-512 path runs here |
| L3 | 32 MiB per CCD (Zen4) |
| Memory | DDR5, **12 channels** — the most bandwidth-rich box here |
| Energy | RAPL package counter readable without root — used for the nJ/elem and EDP numbers |

**12 channels + AVX-512** is where PVSM's lead is largest (3–6× over ips4o at large `n`,
~5.6× less energy). It is also the only machine where ips4o, TBB and Origami all build
and run, so the head-to-head comparisons live here.

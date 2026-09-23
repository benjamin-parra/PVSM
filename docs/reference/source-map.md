---
title: Source map
tags: [reference]
---

# Source map

Which header holds what. Concept notes link here; this links back to the files.

## Sort -- `PVSM` (`include/`, `include/pvsm/`)

| concept | file |
|---------|------|
| public API + driver (`sort<B>`, the auto `sort`) | `include/PVSM.hpp` |
| `Config` / `Profile` / `init`, the auto-B rule (`autoBucketCount`) | `include/pvsm/Profile.hpp` |
| the four phase function objects (block-sort / pivots / partition / bucket-offsets) + `Count<B>` + `baseSort` | `include/pvsm/Phases.hpp` |
| cache topology from the OS (L3 size/sharers/instances, L1d) | `include/pvsm/Hardware.hpp` |
| `u8`/`i8` counting-sort base case | `include/pvsm/CountingSort.hpp` |
| every OpenMP pragma and call (`parallelFor`, thread count, pool warm-up) | `include/pvsm/Parallel.hpp` |
| `PVSM_VERSION_*` | `include/pvsm/Version.hpp` |

## Merge -- `VMM` (`include/`, `include/vmm/`)

| concept | file |
|---------|------|
| public API (`Runs`, `merge`, `Stream`) | `include/VMM.hpp` |
| **kernel/** — SIMD merge machinery | |
| the GCC no-if-conversion pin (`PVSM_NO_IF_CONVERSION_BEGIN/END`) | `include/vmm/kernel/NoIfConversion.hpp` |
| SIMD 2-block primitive (`RSwap` / `RSwapAD` / `BitonicMerge` / `HalfCleaner`) | `include/vmm/kernel/RSwap.hpp` |
| `RunSpan`, the two-state exhaust bool, the `Source`/`Sink` enums, `InputStream`, `Merger` | `include/vmm/kernel/Types.hpp` |
| leaf load / store / route helpers (`kernel::`) | `include/vmm/kernel/LeafOps.hpp` |
| the merge kernels (`mergeCore`, `mergeRunsToBatch`, `mergeStreamsToBatch`, `mergeToStream`) | `include/vmm/kernel/MergeCore.hpp` |
| odd 8-way branchy-root variant | `include/vmm/kernel/OddWay8Branchy.hpp` |
| **tree/** — the K-way merge tree | |
| the 4-way node's state (`MergerNode`: mergers, inputs, pair views, wiring) | `include/vmm/tree/MergerNode.hpp` |
| the node's protocol (seed / init / produce / refill cascade) | `include/vmm/tree/RefillProtocol.hpp` |
| the power-of-4 `Tree` (build / `driveTo` / pull) | `include/vmm/tree/Tree.hpp` |
| the binary-head `DualTree` (8/32/128: two power-of-4 subtrees + head) | `include/vmm/tree/DualTree.hpp` |
| **entry** | |
| `merge` (drive-all, capped) + `Passthrough`/`select`/`MergeStream` | `include/vmm/Entry.hpp` |

## Generated

| concept | file |
|---------|------|
| single-file builds (from the split) | `single_include/PVSM.hpp`, `single_include/VMM.hpp` |
| amalgamator + equivalence gate | `tools/amalgamate.py`, `tools/check_equiv.sh` |

See [[build-and-layout]] for split vs single-file and the equivalence gate.

# tests/ — correctness harness for the public PVSM/VMM API.
#
#   pvsm_check       — VMM merge zero-overshoot canary (K 1..256: full and
#                      partial trees, DualTrees) + PVSM::sort end-to-end vs
#                      std::sort. Exits nonzero on failure; "TOTAL: N pass, M fail".
#   n1_layout        — N1: VMM::merge vs std::sort over adversarial run memory
#                      layouts (B-below-A leaf pairs, packed/random orders).
#   pivot_robustness — partition imbalance of the guarded 3-layer pivot phase vs
#                      Layer-1-median-only on skewed / low-cardinality / sorted
#                      inputs, plus end-to-end permutation correctness. Exits
#                      nonzero only on a correctness failure (imbalance is reported).
#   inf_check        — ±inf keys (f32/f64) through PVSM::sort and VMM::merge.
#   profile_check    — PVSM::Config / Profile / init (origins, defaults, auto B).
#   deep_tree_check  — F10-bis: deep trees (K 17..256) with tiny/sparse runs and
#                      one-block buffer overrides; no carry seeded from an empty
#                      L1 buffer. Re-executes itself per MS_L*_ITEMS environment.
#   buffer_override_check — F2: MS_L1_ITEMS / MS_L2_ITEMS overrides that are not
#                      multiples of W stay in bounds. Re-executes itself per
#                      MS_L*_ITEMS environment.
#
# Includes resolve through the `pvsm` INTERFACE target (its INTERFACE include dir
# is the repo's include/, which carries the split include/pvsm + include/vmm).

add_executable(pvsm_check pvsm_check.cpp)

target_compile_options(pvsm_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(pvsm_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME pvsm_check COMMAND pvsm_check)

add_executable(pivot_robustness pivot_robustness.cpp)

target_compile_options(pivot_robustness PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(pivot_robustness PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME pivot_robustness COMMAND pivot_robustness)

# n1_layout — N1 regression: VMM::merge over runs in adversarial MEMORY LAYOUTS
# (a leaf pair's second run placed just below its first, packed/descending/random
# address orders, the same span twice) vs std::sort, for f32/f64/i32/u64 and
# K in {2,3,4,8,16,17,33,64,100,128,256} (full and partial trees, DualTrees with
# WAY 16/64 halves). Also pins sizeof(Merger<D>). "TOTAL: N pass, M fail".
add_executable(n1_layout n1_layout.cpp)

target_compile_options(n1_layout PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(n1_layout PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME n1_layout COMMAND n1_layout)

# inf_check — ±inf in f32/f64: PVSM::sort<B>/auto (n not a multiple of W, up to
# the multiway merge; all-+inf / all--inf inputs) and VMM::merge with K not a
# power of 4 and whole +inf/-inf runs, element-wise vs std::sort. The float
# sentinels must be ±infinity, not max()/lowest(). "TOTAL: N pass, M fail".
add_executable(inf_check inf_check.cpp)

target_compile_options(inf_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(inf_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME inf_check COMMAND inf_check)

# profile_check — PVSM::Config / Profile / init: lazy resolution, idempotence and
# force, given > env > detected > default origins, explicit defaults when the OS
# reports nothing, the auto-B rule on fixed profiles, a pinned B, printing.
add_executable(profile_check profile_check.cpp)

target_compile_options(profile_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(profile_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME profile_check COMMAND profile_check)

# deep_tree_check — F10-bis regression: every internal node (not only the root)
# drives its two L1 buffers non-empty before seeding the join carry. VMM::merge
# (dest + canary), merge() and StreamW vs std::sort for i16/u16/i32/f32/f64/u64,
# K in {17..256} (WAY 16/64/256 trees and DualTrees), sparse/tiny/heavy/rand runs,
# re-executed under MS_L1_ITEMS / MS_L2_ITEMS down to one block. "TOTAL: N pass, M fail".
add_executable(deep_tree_check deep_tree_check.cpp)

target_compile_options(deep_tree_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(deep_tree_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME deep_tree_check COMMAND deep_tree_check)

# buffer_override_check — F2 regression: MS_L1_ITEMS / MS_L2_ITEMS overrides that
# are not multiples of W are rounded up to one, as is the l2BufN / 8 fill-cap
# term build() derives from them. The overrides are read once per process, so the
# binary re-runs itself (--child) per environment combination; each child checks
# VMM::merge (capped dest + canary tail, returned vector) and VMM::StreamW vs
# std::sort for f32/f64/u32/u64. "TOTAL: N pass, M fail".
add_executable(buffer_override_check buffer_override_check.cpp)

target_compile_options(buffer_override_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(buffer_override_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME buffer_override_check COMMAND buffer_override_check)

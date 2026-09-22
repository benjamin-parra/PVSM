# tests/ — correctness harness for the public PVSM/VMM API.
#
#   pvsm_check       — VMM merge zero-overshoot canary + PVSM::sort end-to-end vs
#                      std::sort. Exits nonzero on failure; "TOTAL: N pass, M fail".
#   n1_layout        — N1: VMM::merge vs std::sort over adversarial run memory
#                      layouts (B-below-A leaf pairs, packed/random orders).
#   pivot_robustness — partition imbalance of the guarded 3-layer pivot phase vs
#                      Layer-1-median-only on skewed / low-cardinality / sorted
#                      inputs, plus end-to-end permutation correctness. Exits
#                      nonzero only on a correctness failure (imbalance is reported).
#
# Includes resolve through the `pvsm` INTERFACE target (its INTERFACE include dir
# is the repo's include/, which carries the split include/pvsm + include/vmm).

add_executable(pvsm_check pvsm_check.cpp)

target_compile_options(pvsm_check PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(pvsm_check PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB} ${CPUINFO_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME pvsm_check COMMAND pvsm_check)

add_executable(pivot_robustness pivot_robustness.cpp)

target_compile_options(pivot_robustness PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(pivot_robustness PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB} ${CPUINFO_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME pivot_robustness COMMAND pivot_robustness)

# n1_layout — N1 regression: VMM::merge over runs in adversarial MEMORY LAYOUTS
# (a leaf pair's second run placed just below its first, packed/descending/random
# address orders, the same span twice) vs std::sort, for f32/f64/i32/u64 and
# K in {2..256}. Also pins sizeof(Merger<D>). "TOTAL: N pass, M fail".
add_executable(n1_layout n1_layout.cpp)

target_compile_options(n1_layout PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(n1_layout PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB} ${CPUINFO_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

add_test(NAME n1_layout COMMAND n1_layout)

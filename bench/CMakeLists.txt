# bench/ — benchmark of the public PVSM::sort facade.
#
#   pvsm_bench  — PVSM::sort vs std::sort.  Run: ./bin/pvsm_bench <B> <T> <full|lowcard> <n> <reps>
#
# Origami comparison is OPTIONAL and OFF by default: Origami is GPLv3 and is NOT
# bundled with this MIT library. To enable it, provide the headers under
# third_party/origami/ yourself and configure with -DPVSM_BENCH_ORIGAMI=ON.

add_executable(pvsm_bench pvsm_bench.cpp)

option(PVSM_BENCH_ORIGAMI
       "Benchmark against Origami (GPLv3 — provide third_party/origami/ yourself)" OFF)
if(PVSM_BENCH_ORIGAMI)
  target_include_directories(pvsm_bench PRIVATE ${CMAKE_SOURCE_DIR}/third_party)
  target_compile_definitions(pvsm_bench PRIVATE PVSM_BENCH_ORIGAMI)
endif()

# -O3 -march=native for the SIMD sort; -fpermissive -w to accept the (optional)
# Origami port (MSVC-origin, shimmed to g++).
target_compile_options(pvsm_bench PRIVATE -O3 -march=native -fpermissive -w)

target_link_libraries(pvsm_bench PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB} ${CPUINFO_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

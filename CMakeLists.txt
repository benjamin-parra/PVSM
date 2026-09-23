cmake_minimum_required(VERSION 3.16)
project(pvsm CXX)

# ---------------------------------------------------------------------------
# pvsm — header-only C++23 SIMD sample-sort + multiway-merge library.
#
# Public headers live under include/ (include/PVSM.hpp, include/VMM.hpp and the
# split include/pvsm/* + include/vmm/*). The amalgamated single-header forms are
# in single_include/{PVSM,VMM}.hpp.
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j
#   ./bin/pvsm_check
#   ./bin/pvsm_bench <B> <threads> <full|lowcard> <n> <reps>   (G2 gate timer)
# ---------------------------------------------------------------------------

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Built executables land in bin/ (gitignored), separate from the build/ tree.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Header-only interface library: carries the include path for consumers.
add_library(pvsm INTERFACE)
target_include_directories(pvsm INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

# Dependencies (system-installed on the build/bench machines).
find_package(OpenMP REQUIRED)
find_package(Threads REQUIRED)
find_library(HWY_LIB hwy REQUIRED)
find_library(HWY_CONTRIB_LIB hwy_contrib REQUIRED)
find_library(CPUINFO_LIB cpuinfo REQUIRED)

# Channels knob defaults to 2; override with -DPVSM_MEM_CHANNELS=N at configure.
if(DEFINED PVSM_MEM_CHANNELS)
  target_compile_definitions(pvsm INTERFACE PVSM_MEM_CHANNELS=${PVSM_MEM_CHANNELS})
endif()

enable_testing()
add_subdirectory(tests)

# pvsm_bench — the minimal PVSM::sort timer the G2 gate (tools/g2_bench.sh) runs.
add_executable(pvsm_bench tools/pvsm_bench.cpp)
target_compile_options(pvsm_bench PRIVATE -O3 -march=native -fpermissive -w)
target_link_libraries(pvsm_bench PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB} ${CPUINFO_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

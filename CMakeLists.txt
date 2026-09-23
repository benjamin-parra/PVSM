cmake_minimum_required(VERSION 3.16)
project(PVSM VERSION 0.1.0 LANGUAGES CXX)

# The headers carry the version too (include/pvsm/Version.hpp): keep them in step.
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/include/pvsm/Version.hpp _pvsm_version
     REGEX "^#define PVSM_VERSION_STRING ")
if(NOT _pvsm_version MATCHES "\"${PROJECT_VERSION}\"")
  message(FATAL_ERROR "project(PVSM VERSION ${PROJECT_VERSION}) != ${_pvsm_version}")
endif()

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

enable_testing()
add_subdirectory(tests)

# pvsm_bench — the minimal PVSM::sort timer the G2 gate (tools/g2_bench.sh) runs.
add_executable(pvsm_bench tools/pvsm_bench.cpp)
target_compile_options(pvsm_bench PRIVATE -O3 -march=native -fpermissive -w)
target_link_libraries(pvsm_bench PRIVATE
  pvsm
  ${HWY_CONTRIB_LIB} ${HWY_LIB}
  OpenMP::OpenMP_CXX Threads::Threads atomic)

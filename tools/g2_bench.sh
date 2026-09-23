#!/usr/bin/env bash
# g2_bench.sh — the empirical gate (G2), run ON LOGEN. Interleaves PVSM::sort
# wall-clock across N workspace dirs, REBUILDING every side's bench binary
# first (a stale baseline binary silently mis-attributed a +1% regression in
# pass 3 — never compare binaries of unknown provenance).
#
#   tools/g2_bench.sh <rounds> <dir> [dir...]
#
# Shapes span the RUN-LENGTH SPECTRUM (more buckets = shorter runs, fewer =
# longer): xshort (B=256 T=1 1M — ~4K/bucket), deep (B=256 T=1 4M — ~16K),
# mid (B=16 T=1 1M — ~64K), long (B=4 T=1 16M — ~4M/bucket, million-item
# runs), prod (B=64 T=32 33.5M). One line per side per round.
set -euo pipefail
rounds=${1:?rounds}; shift
dirs=("$@")

for dir in "${dirs[@]}"; do
  (cd "$dir" && g++ -O3 -march=native -std=c++23 -fopenmp tools/pvsm_bench.cpp \
      -I include -I ~/SampleMerge/external/include -o pvsm_bench \
      -lhwy -lhwy_contrib ~/SampleMerge/external/lib/libcpuinfo.a -latomic -lpthread)
  echo "built: $dir"
done

export OMP_WAIT_POLICY=passive OMP_PROC_BIND=close OMP_PLACES=cores
pv() { ./pvsm_bench "$@" | grep -oP 'PVSM::sort  :\s+\K[0-9.]+'; }

for ((r=1; r<=rounds; ++r)); do
  for dir in "${dirs[@]}"; do
    name=$(basename "$dir")
    printf "%-14s r%d  xshort: %s" "$name" "$r" "$(cd "$dir" && pv 256 1 full 1048576 15)"
    printf "  deep: %s" "$(cd "$dir" && pv 256 1 full 4194304 12)"
    printf "  mid: %s"  "$(cd "$dir" && pv 16 1 full 1048576 15)"
    printf "  long: %s" "$(cd "$dir" && pv 4 1 full 16777216 6)"
    printf "  prod: %s\n" "$(cd "$dir" && pv 64 32 full 33554432 8)"
  done
done

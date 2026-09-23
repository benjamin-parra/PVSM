#!/usr/bin/env bash
# g2_bench.sh — the empirical gate (G2), run ON LOGEN. Interleaves PVSM::sort
# wall-clock across N workspace dirs, REBUILDING every side's bench binary
# first (a stale baseline binary silently mis-attributed a +1% regression in
# pass 3 — never compare binaries of unknown provenance).
#
#   tools/g2_bench.sh <rounds> <dir> [dir...] > g2.log
#   python3 tools/g2_analyze.py g2.log <baseline-side>
#
# Shapes span the RUN-LENGTH SPECTRUM (more buckets = shorter runs, fewer =
# longer): xshort (B=256 T=1 1M — ~4K/bucket), deep (B=256 T=1 4M — ~16K),
# mid (B=16 T=1 1M — ~64K), long (B=4 T=1 16M — ~4M/bucket, million-item
# runs), prod (B=64 T=G2_PROD_T 33.5M; default 32 = logen's cores).
# Each dir is one side (named by its basename); the side order rotates every
# round so no side always runs first. Before each round the script waits until
# load1 < G2_LOAD_MAX (default 2). Output: "G2 <side> <round> <shape> <ms>"
# (each value the bench's best-of-reps) plus "LOAD" lines.
set -euo pipefail
rounds=${1:?rounds}; shift
dirs=("$@")
prodT=${G2_PROD_T:-32}
loadMax=${G2_LOAD_MAX:-2}

for dir in "${dirs[@]}"; do
  (cd "$dir" && g++ -O3 -march=native -std=c++23 -fopenmp tools/pvsm_bench.cpp \
      -I include -o pvsm_bench -lhwy -lhwy_contrib -latomic -lpthread)
  echo "# built: $dir ($(cd "$dir" && git rev-parse --short HEAD 2>/dev/null || echo no-git))"
done

export OMP_WAIT_POLICY=passive OMP_PROC_BIND=close OMP_PLACES=cores
pv() { ./pvsm_bench "$@" | grep -oP 'PVSM::sort  :\s+\K[0-9.]+'; }
waitQuiet() { while [ "$(cut -d. -f1 /proc/loadavg)" -ge "$loadMax" ]; do sleep 30; done; }

n=${#dirs[@]}
for ((r=1; r<=rounds; ++r)); do
  waitQuiet
  echo "LOAD $r start $(date +%T) $(cat /proc/loadavg)"
  for ((i=0; i<n; ++i)); do
    dir=${dirs[$(( (i + r) % n ))]}
    side=$(basename "$dir")
    cd "$dir"
    echo "G2 $side $r xshort $(pv 256 1 full 1048576 15)"
    echo "G2 $side $r deep $(pv 256 1 full 4194304 12)"
    echo "G2 $side $r mid $(pv 16 1 full 1048576 15)"
    echo "G2 $side $r long $(pv 4 1 full 16777216 6)"
    echo "G2 $side $r prod $(pv 64 "$prodT" full 33554432 8)"
    cd - > /dev/null
  done
done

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
# round so no side always runs first. Two layout biases are removed, both measured
# with byte-identical binaries (A/A) on logen:
#   * cwd / environment size shifts the initial stack alignment: run from `base/`
#     vs `aa/` they differed by +0.30% [+0.10, +0.42] on deep (sort<256> keeps its
#     B x B tables on the stack) -> every run starts in ONE staging dir, with a
#     fixed environment and the same program name;
#   * each binary FILE keeps its page-cache pages, so its code keeps one physical
#     placement: two copies differed by +0.13% [+0.06, +0.14] on long -> every run
#     executes a FRESH copy of its side's binary.
# With both, the A/A control (a side that is a second copy of the baseline) passes
# every shape at 20 rounds; keep one in each G2 run as the noise-floor check.
# Before each round the script waits until load1 < G2_LOAD_MAX (default 2).
# Output: "G2 <side> <round> <shape> <ms>" (each value the bench's best-of-reps)
# plus "LOAD" lines.
set -euo pipefail
rounds=${1:?rounds}; shift
dirs=("$@")
prodT=${G2_PROD_T:-32}
loadMax=${G2_LOAD_MAX:-2}

n=${#dirs[@]}
(( n <= 10 )) || { echo "at most 10 sides" >&2; exit 64; }
stage=$(mktemp -d /tmp/g2stage.XXXXXX)
trap 'rm -rf "$stage"' EXIT
for ((i=0; i<n; ++i)); do
  dir=${dirs[$i]}
  (cd "$dir" && g++ -O3 -march=native -std=c++23 -fopenmp tools/pvsm_bench.cpp \
      -I include -o pvsm_bench -lhwy -lhwy_contrib -latomic -lpthread)
  cp "$dir/pvsm_bench" "$stage/side$i"
  echo "# built: $dir ($(cd "$dir" && git rev-parse --short HEAD 2>/dev/null || echo no-git)) -> side$i"
done

pv() {  # pv <i> <bench args...>
  rm -f "$stage/run" && cp "$stage/side$1" "$stage/run"
  (cd "$stage" && env -i PATH=/usr/bin:/bin OMP_WAIT_POLICY=passive OMP_PROC_BIND=close \
       OMP_PLACES=cores ./run "${@:2}") | grep -oP 'PVSM::sort  :\s+\K[0-9.]+'
}
waitQuiet() { while [ "$(cut -d. -f1 /proc/loadavg)" -ge "$loadMax" ]; do sleep 30; done; }

for ((r=1; r<=rounds; ++r)); do
  waitQuiet
  echo "LOAD $r start $(date +%T) $(cat /proc/loadavg)"
  for ((k=0; k<n; ++k)); do
    i=$(( (k + r) % n ))
    side=$(basename "${dirs[$i]}")
    echo "G2 $side $r xshort $(pv $i 256 1 full 1048576 15)"
    echo "G2 $side $r deep $(pv $i 256 1 full 4194304 12)"
    echo "G2 $side $r mid $(pv $i 16 1 full 1048576 15)"
    echo "G2 $side $r long $(pv $i 4 1 full 16777216 6)"
    echo "G2 $side $r prod $(pv $i 64 "$prodT" full 33554432 8)"
  done
done

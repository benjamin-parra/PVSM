#!/usr/bin/env bash
# bench_sorts_chain.sh — local measurements for Task A, queued behind the running v1
# bench_sorts.py (never killed; we wait for it). The name contains "bench_sorts" on
# purpose: other agents that wait on `pgrep -af bench_sorts` for a quiet machine also
# wait for this chain.
#
#   1. oracle (A1) on the local 2-channel box: T in {1,3,6,12}, n in {2^24,2^26,2^28}
#   2. the shipped auto entry at the same points (validation)
#   3. C++ sort-only reference for the Python bench (1, 6, 12 threads)
#   4. Python bench v2 protocol, main suite, 1/6/12 threads -> bench/python/results_v2;
#      summaries: results/summary_v1.md (finished v1 run), results/summary.md (= v2)
#
#   setsid nohup bash tools/bench_sorts_chain.sh <v1-bench-pid> &
set -u
W=$(cd "$(dirname "$0")/.." && pwd)
M=${PVSM_MAIN:-$HOME/Proyectos/PVSM}/bench/python
R=$W/tools/probe_results
V1PID=${1:-0}
exec >>"$R/local_chain.log" 2>&1
say() { echo "[$(date -Is)] $* | loadavg $(cut -d' ' -f1-3 /proc/loadavg)"; }

say "waiting for v1 bench pid $V1PID"
while [ "$V1PID" != 0 ] && kill -0 "$V1PID" 2>/dev/null; do sleep 60; done
# anchored on the python executable: agent command lines may contain these names too
while pgrep -f "^[^ ]*python[^ ]* [^ ]*bench_sorts\.py" >/dev/null; do sleep 60; done
t0=$(date +%s)   # GPU benches of another agent: wait for them to go idle (max 1 h)
while pgrep -f "^[^ ]*python[^ ]* [^ ]*bench_gpu" >/dev/null && [ $(( $(date +%s) - t0 )) -lt 3600 ]; do sleep 30; done

export OMP_PROC_BIND=close OMP_PLACES=cores OMP_WAIT_POLICY=passive
ulimit -s unlimited
if [ ! -s "$R/oracle_local.csv" ]; then
  say "oracle"
  /tmp/pvsm_oracle local 2 1,3,6,12 24,26,28 > "$R/oracle_local.csv" 2> "$R/oracle_local.log"
fi
say "oracle auto"
/tmp/pvsm_oracle local 2 1,2,3,4,6,12 24,26,28 int32,int64 0 > "$R/oracle_local_auto.csv" 2> "$R/oracle_local_auto.log"
say "sortonly_ref"
/tmp/pvsm_sortonly_ref local 1,6,12 > "$R/sortonly_local.csv" 2> "$R/sortonly_local.log"
unset OMP_PROC_BIND OMP_PLACES OMP_WAIT_POLICY

say "python bench v2"
for f in bench_sorts.py summarize.py; do
  [ -e "$M/$f.v1" ] || cp "$M/$f" "$M/$f.v1"
  cp "$W/bench/python/$f" "$M/$f"
done
mkdir -p "$M/results_v2"
cd "$M" && PVSM_BINDING=$W/bindings/python .venv/bin/python -u bench_sorts.py --suite main \
  --threads 1,6,12 --outdir results_v2 \
  --libs numpy,numpy.inplace,numpy-pypi,numpy-pypi.inplace,numba,pvsm.sorted,pvsm.sort,polars,pyarrow.sort_indices,pyarrow.sort,torch \
  >> results_v2/run.log 2>&1
.venv/bin/python summarize.py --csv results/raw.csv --out results/summary_v1.md   # the finished v1 run
.venv/bin/python summarize.py --csv results_v2/raw.csv --out results_v2/summary.md --cxx-ref "$R/sortonly_local.csv"
cp results_v2/summary.md results/summary.md
say "done"

#!/usr/bin/env bash
# run_oracle_remote.sh — build + run a sweep tool (default tools/oracle.cpp) on logen/patagon.
#   tools/run_oracle_remote.sh logen|patagon [tool=oracle] [args...]
# logen runs detached (nohup) in ~/pvsm_<tool>; patagon submits a Slurm job (-c 64, cpu,
# container pvsmbench). Fetch results with:  tools/run_oracle_remote.sh fetch <host> [tool] [suffix]
# args may chain further runs: "logen 8 1 24 int32 1,2 && ./oracle logen 8 8 28 int32 64"
set -u
cd "$(dirname "$0")/.."
host=$1; tool=${2:-oracle}; shift 2 2>/dev/null || shift $#
dir=pvsm_$tool${SUFFIX:-}   # SUFFIX=_x keeps a second run from clobbering the first
if [ "$host" = fetch ]; then
  h=$tool; t=${1:-oracle}
  sfx=${2:-}
  scp -q "$h:pvsm_$t$sfx/$t.csv" "tools/probe_results/${t}_$h$sfx.csv"
  scp -q "$h:pvsm_$t$sfx/$t.log" "tools/probe_results/${t}_$h$sfx.log" 2>/dev/null
  exit 0
fi
case $host in logen) def="logen 8 1,8,16,32" ;; patagon) def="patagon 12 1,16,32,64" ;; esac
args=${*:-$def}
tar czf /tmp/pvsm_$tool.tgz include tools/$tool.cpp
FLAGS="-std=c++23 -O3 -march=native -fopenmp -w -fpermissive -Iinclude ${EXTRA_FLAGS:-}"   # EXTRA_FLAGS=-DPVSM_MEM_CHANNELS=8
ENVS="OMP_PROC_BIND=close OMP_PLACES=cores OMP_WAIT_POLICY=passive"
case $host in
logen)
  scp -q /tmp/pvsm_$tool.tgz logen:/tmp/ && ssh logen "set -e; rm -rf ~/$dir; mkdir -p ~/$dir; cd ~/$dir; tar xzf /tmp/pvsm_$tool.tgz
    g++ $FLAGS -I ~/SampleMerge/external/include tools/$tool.cpp -o $tool -lhwy -lhwy_contrib ~/SampleMerge/external/lib/libcpuinfo.a -latomic -lpthread
    nohup bash -c 'ulimit -s unlimited; export $ENVS; ./$tool $args' > $tool.csv 2> $tool.log < /dev/null & echo started" ;;
patagon)
  scp -q /tmp/pvsm_$tool.tgz patagon:/tmp/ && ssh patagon "set -e; rm -rf ~/$dir; mkdir -p ~/$dir; cd ~/$dir; tar xzf /tmp/pvsm_$tool.tgz
    cat > job.sbatch <<EOS
#!/usr/bin/env bash
#SBATCH -p cpu
#SBATCH -J pvsm-$tool
#SBATCH -c 64
#SBATCH --mem=40G
#SBATCH -t 03:00:00
#SBATCH -o $tool.csv
#SBATCH -e $tool.log
cd \\\$SLURM_SUBMIT_DIR
srun --container-name=pvsmbench --container-mounts=\\\$HOME:\\\$HOME --container-workdir=\\\$PWD bash -c 'g++ $FLAGS tools/$tool.cpp -o $tool -lhwy -lhwy_contrib -lcpuinfo -latomic -lpthread 1>&2 && ulimit -s unlimited; export $ENVS && ./$tool $args'
EOS
    sbatch job.sbatch" ;;
esac

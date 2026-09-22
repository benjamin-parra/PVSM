#!/usr/bin/env bash
# run_probe_remote.sh — build + run tune_probe on logen/patagon, output to tools/probe_results/<host>.{csv,log}
set -u
cd "$(dirname "$0")/.."
mkdir -p tools/probe_results
host=$1; shift
tar czf /tmp/pvsm_probe.tgz include tools/tune_probe.cpp
case $host in
logen)
  scp -q /tmp/pvsm_probe.tgz logen:/tmp/ && ssh logen 'set -e; rm -rf ~/pvsm_probe; mkdir -p ~/pvsm_probe; cd ~/pvsm_probe; tar xzf /tmp/pvsm_probe.tgz
    g++ -std=c++23 -O3 -march=native -fopenmp -w -fpermissive -Iinclude -I ~/SampleMerge/external/include tools/tune_probe.cpp -o tune_probe -lhwy -lhwy_contrib ~/SampleMerge/external/lib/libcpuinfo.a -latomic -lpthread
    export OMP_PROC_BIND=close OMP_PLACES=cores OMP_WAIT_POLICY=passive PROBE_HOST=logen
    for T in 32 16; do for n in 134217728 33554432; do ./tune_probe $T $n; done; done' ;;
patagon)
  scp -q /tmp/pvsm_probe.tgz patagon:/tmp/ && ssh patagon 'set -e; rm -rf ~/pvsm_probe; mkdir -p ~/pvsm_probe; cd ~/pvsm_probe; tar xzf /tmp/pvsm_probe.tgz
    cat > job.sbatch <<EOF
#!/usr/bin/env bash
#SBATCH -p cpu
#SBATCH -J pvsm-probe
#SBATCH -c 64
#SBATCH --mem=24G
#SBATCH -t 00:40:00
#SBATCH -o probe.out
#SBATCH -e probe.err
cd \$SLURM_SUBMIT_DIR
CONT="--container-name=pvsmbench --container-mounts=\$HOME:\$HOME --container-workdir=\$PWD"
srun \$CONT bash -c "g++ -std=c++23 -O3 -march=native -fopenmp -w -fpermissive -Iinclude tools/tune_probe.cpp -o tune_probe -lhwy -lhwy_contrib -lcpuinfo -latomic -lpthread && export OMP_PROC_BIND=close OMP_PLACES=cores OMP_WAIT_POLICY=passive PROBE_HOST=patagon && for T in 64 32; do for n in 134217728 33554432; do ./tune_probe \\\$T \\\$n; done; done"
EOF
    sbatch job.sbatch' ;;
esac

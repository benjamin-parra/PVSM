#!/usr/bin/env bash
# asm_gate.sh — codegen fingerprint gate (G1) for the vmm cleanup pass.
#
# Compiles tools/gate_probe.cpp with production flags and snapshots the
# resulting object's disassembly. Two snapshots are compared in three layers,
# from strictest to most tolerant:
#
#   1. per-symbol .text sizes           equal => at most instruction reorder
#   2. normalized disasm sha            equal => byte-identical modulo addresses
#   3. per-function mnemonic multiset   equal => scheduling/reorder only (safe)
#
# Verdicts: IDENTICAL > REORDER-ONLY (both safe to commit without a bench) >
# CHANGED (per-function deltas printed; needs the empirical gate or rejection).
#
# Usage:
#   tools/asm_gate.sh snap <label>      compile + snapshot into .gate/<label>/
#   tools/asm_gate.sh diff <A> <B>      compare snapshots, verdict on stdout
#
# Env: CXX (default g++), CPUINFO_INC (default ~/SampleMerge/external/include).
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
gate="$root/.gate"
CXX=${CXX:-g++}
CPUINFO_INC=${CPUINFO_INC:-$HOME/SampleMerge/external/include}
FLAGS="-O3 -march=native -std=c++23 -fopenmp -c"

snap() {
  local out="$gate/$1"
  mkdir -p "$out"
  $CXX $FLAGS -I "$root/include" -I "$CPUINFO_INC" \
      "$root/tools/gate_probe.cpp" -o "$out/probe.o"
  objdump -d --no-show-raw-insn "$out/probe.o" > "$out/raw.txt"
  nm -S --size-sort --defined-only "$out/probe.o" | awk '{$1=""; print}' > "$out/sizes.txt"
  size -A "$out/probe.o" | awk '$1 ~ /^\.text/ {print $1, $2}' >> "$out/sizes.txt"
  python3 "$root/tools/perfunc.py" normalize "$out/raw.txt" > "$out/disasm.txt"
  sha256sum "$out/disasm.txt" | cut -c1-16 > "$out/disasm.sha"
  python3 "$root/tools/perfunc.py" dump "$out/raw.txt" > "$out/mnemonics.txt"
  echo "snap '$1': $(awk '/^\t/{n++} END{print n}' "$out/disasm.txt") insns, .text $(awk '$1==".text"{print $2}' "$out/sizes.txt"), sha $(cat "$out/disasm.sha")"
}

diffsnap() {
  local A="$gate/$1" B="$gate/$2"
  local sizes=diff sha=diff
  cmp -s "$A/sizes.txt" "$B/sizes.txt" && sizes=same
  cmp -s "$A/disasm.sha" "$B/disasm.sha" && sha=same

  if [ "$sizes" = same ] && [ "$sha" = same ]; then
    echo "VERDICT: IDENTICAL ($1 == $2) — safe, no bench needed"
    return 0
  fi
  if python3 "$root/tools/perfunc.py" diff "$A/mnemonics.txt" "$B/mnemonics.txt" > "$gate/last_diff.txt"; then
    echo "VERDICT: REORDER-ONLY ($1 ~ $2: sizes $sizes, sha $sha, mnemonics same) — safe"
    return 0
  fi
  echo "VERDICT: CHANGED ($1 != $2) — per-function deltas:"
  cat "$gate/last_diff.txt"
  return 2
}

case "${1:-}" in
  snap) snap "${2:?label}" ;;
  diff) diffsnap "${2:?label A}" "${3:?label B}" ;;
  *) echo "usage: $0 snap <label> | diff <A> <B>"; exit 64 ;;
esac

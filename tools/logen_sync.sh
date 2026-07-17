#!/usr/bin/env bash
# logen_sync.sh — push the current WORKING TREE (not HEAD) to logen.
# Run from Windows Git Bash; target workspace is smserver:~/vmm-cleanup.
# CRLF is stripped in transit so shell/python tools run unmodified on Linux.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"
tar cf - include tools tests CMakeLists.txt bench/pvsm_bench.cpp \
  | ssh smserver 'mkdir -p ~/vmm-cleanup && tar xf - -C ~/vmm-cleanup \
      && cd ~/vmm-cleanup \
      && find tools include tests -type f \( -name "*.sh" -o -name "*.py" -o -name "*.hpp" -o -name "*.cpp" -o -name "*.txt" \) -exec sed -i "s/\r$//" {} + \
      && chmod +x tools/*.sh'
echo "synced -> smserver:~/vmm-cleanup"

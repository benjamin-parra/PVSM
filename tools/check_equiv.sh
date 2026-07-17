#!/usr/bin/env bash
# check_equiv.sh — regression gate for restructuring/amalgamation.
#
# Asserts that the SAME header, resolved through two different include roots,
# preprocesses to the IDENTICAL token stream. Identical tokens => identical
# translation unit => identical codegen => identical performance. This is a
# deterministic substitute for a noisy perf A/B when moving/splitting/amalgamating
# code: if it says IDENTICAL, the layout change cannot have changed the binary.
#
#   tools/check_equiv.sh <header> <inc-root-A> <inc-root-B>
#   e.g.  tools/check_equiv.sh PVSM.hpp include single_include
#
# Exit 0 + "IDENTICAL" on match, exit 1 + "DIFFER" otherwise.
set -u
hdr=${1:?header name, e.g. PVSM.hpp}
A=${2:?include root A, e.g. include}
B=${3:?include root B, e.g. single_include}
root="$(cd "$(dirname "$0")/.." && pwd)"

tok_sha() {  # $1 = include root (relative to repo root)
  printf '#include "%s"\n' "$hdr" > /tmp/_ce.cpp
  g++ -E -P -march=native -std=c++23 -I "$root/$1" /tmp/_ce.cpp 2>/dev/null \
    | tr -s '[:space:]' '\n' | grep -v '^$' | sha256sum | cut -c1-32
}

a=$(tok_sha "$A"); b=$(tok_sha "$B")
echo "$hdr :  $A=$a   $B=$b"
if [ "$a" = "$b" ]; then echo "IDENTICAL (zero layout/perf risk)"; exit 0
else echo "DIFFER — the two forms are NOT equivalent"; exit 1; fi

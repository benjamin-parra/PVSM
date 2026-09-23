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
# Exit 0 + "IDENTICAL" on match, exit 1 + "DIFFER" otherwise, exit 2 if either
# side fails to preprocess.
set -u
hdr=${1:?header name, e.g. PVSM.hpp}
A=${2:?include root A, e.g. include}
B=${3:?include root B, e.g. single_include}
root="$(cd "$(dirname "$0")/.." && pwd)"

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
printf '#include "%s"\n' "$hdr" > "$tmp/ce.cpp"

tok_sha() {  # $1 = include root (relative to repo root)
  # A failed preprocess must not hash to the same empty stream on both sides.
  if ! g++ -E -P -march=native -std=c++23 -I "$root/$1" "$tmp/ce.cpp" > "$tmp/pp.txt" 2> "$tmp/err.txt"; then
    echo "preprocessing $hdr through $1 FAILED:" >&2; head -5 "$tmp/err.txt" >&2; exit 2
  fi
  tr -s '[:space:]' '\n' < "$tmp/pp.txt" | grep -v '^$' | sha256sum | cut -c1-32
}

a=$(tok_sha "$A") || exit 2; b=$(tok_sha "$B") || exit 2
echo "$hdr :  $A=$a   $B=$b"
if [ "$a" = "$b" ]; then echo "IDENTICAL (zero layout/perf risk)"; exit 0
else echo "DIFFER — the two forms are NOT equivalent"; exit 1; fi

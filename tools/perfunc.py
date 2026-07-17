#!/usr/bin/env python3
"""perfunc — per-function mnemonic multisets from objdump disassembly.

Three modes, all reading RAW `objdump -d --no-show-raw-insn` output:

  normalize <raw.txt>        address-free disasm to stdout (function headers +
                             instructions, branch-target offsets stripped) —
                             sha-able across recompiles
  dump      <raw.txt>        per-function "mnemonic count" lines to stdout
  diff      <A.mnem> <B.mnem>  per-function mnemonic deltas; exit 1 if any

nop-family padding is ignored in dump/diff (alignment shifts it around freely).
"""
import re
import sys
from collections import Counter

FUNC = re.compile(r"^[0-9a-f]+ <(.+)>:\s*$")
INSN = re.compile(r"^\s+[0-9a-f]+:\s+(.*)$")
TARGET = re.compile(r"\b[0-9a-f]+ <([^>]+?)(?:\+0x[0-9a-f]+)?>")
NOPS = {"nop", "nopw", "nopl", "xchg"}  # xchg %ax,%ax == 2-byte nop


def lines(path):
    with open(path, errors="replace") as f:
        yield from f


def normalize(path):
    for line in lines(path):
        m = FUNC.match(line)
        if m:
            print(f"<{m.group(1)}>:")
            continue
        m = INSN.match(line)
        if m:
            body = TARGET.sub(lambda t: f"<{t.group(1)}>", m.group(1))
            print("\t" + body.rstrip())


def parse_funcs(path):
    funcs, cur = {}, None
    for line in lines(path):
        m = FUNC.match(line)
        if m:
            cur = funcs.setdefault(m.group(1), Counter())
            continue
        m = INSN.match(line)
        if m and cur is not None:
            mnem = m.group(1).split()[0]
            if mnem not in NOPS:
                cur[mnem] += 1
    return funcs


def dump(path):
    for name, counts in sorted(parse_funcs(path).items()):
        body = " ".join(f"{m}:{n}" for m, n in sorted(counts.items()))
        print(f"{name}\t{body}")


def load_dump(path):
    funcs = {}
    for line in lines(path):
        name, _, body = line.rstrip("\n").partition("\t")
        counts = Counter()
        for tok in body.split():
            m, _, n = tok.rpartition(":")
            counts[m] = int(n)
        funcs[name] = counts
    return funcs


def diff(path_a, path_b):
    a, b = load_dump(path_a), load_dump(path_b)
    changed = False
    for name in sorted(set(a) | set(b)):
        ca, cb = a.get(name), b.get(name)
        if ca == cb:
            continue
        changed = True
        if ca is None:
            print(f"+ {name}  (only in B: {sum(cb.values())} insns)")
        elif cb is None:
            print(f"- {name}  (only in A: {sum(ca.values())} insns)")
        else:
            delta = Counter(cb)
            delta.subtract(ca)
            terms = " ".join(
                f"{m}{n:+d}" for m, n in sorted(delta.items()) if n != 0
            )
            print(f"~ {name}  {sum(cb.values()) - sum(ca.values()):+d} insns  [{terms}]")
    return 1 if changed else 0


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else ""
    if mode == "normalize" and len(sys.argv) == 3:
        normalize(sys.argv[2])
    elif mode == "dump" and len(sys.argv) == 3:
        dump(sys.argv[2])
    elif mode == "diff" and len(sys.argv) == 4:
        sys.exit(diff(sys.argv[2], sys.argv[3]))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()

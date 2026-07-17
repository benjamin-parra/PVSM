#!/usr/bin/env python3
"""Amalgamate a header-only entry point into one self-contained header.

Inlines project includes (#include "...") once each, recursively, leaf-first
(driven by the entry header's include order). System includes (#include <...>)
are kept IN PLACE but de-duplicated (first occurrence stays, later ones drop) and
per-file `#pragma once` lines are dropped (a single guard is emitted at the top).

This mirrors exactly what the preprocessor does to the split headers (each header
is #pragma once, so a repeated include expands to nothing), so the generated
single-file is PREPROCESSOR-EQUIVALENT to the split — identical translation unit,
identical codegen. Verify with tools/check_equiv.sh.

Usage:
    python tools/amalgamate.py include/VMM.hpp  single_include/VMM.hpp
    python tools/amalgamate.py include/PVSM.hpp single_include/PVSM.hpp
"""
import os
import re
import sys

PROJ_INC = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"[ \t]*$')
SYS_INC  = re.compile(r'^[ \t]*#[ \t]*include[ \t]*<[^>]+>[ \t]*$')
PRAGMA1  = re.compile(r'^[ \t]*#[ \t]*pragma[ \t]+once[ \t]*$')


def amalgamate(entry_path: str) -> str:
    root = os.path.dirname(os.path.abspath(entry_path))
    inlined: set[str] = set()      # project headers already emitted (pragma-once)
    sys_seen: set[str] = set()     # system includes already emitted (in-place dedupe)
    out: list[str] = []

    def emit(path: str) -> None:
        key = os.path.normpath(os.path.abspath(path))
        if key in inlined:
            return
        inlined.add(key)
        here = os.path.dirname(key)
        with open(path, encoding='utf-8') as fh:
            for line in fh:
                line = line.rstrip('\n')
                m = PROJ_INC.match(line)
                if m:
                    target = m.group(1)
                    cand = os.path.normpath(os.path.join(here, target))
                    if not os.path.exists(cand):
                        cand = os.path.normpath(os.path.join(root, target))
                    emit(cand)
                    continue
                if SYS_INC.match(line):
                    norm = ' '.join(line.split())
                    if norm in sys_seen:
                        continue
                    sys_seen.add(norm)
                    out.append(line)
                    continue
                if PRAGMA1.match(line):
                    continue
                out.append(line)

    emit(entry_path)
    name = os.path.basename(entry_path)
    banner = [
        f'// {name} — GENERATED single-file amalgamation. DO NOT EDIT BY HAND.',
        f'// Regenerate: python tools/amalgamate.py include/{name} single_include/{name}',
        '// Preprocessor-equivalent to the split headers (verified by tools/check_equiv.sh).',
        '#pragma once',
        '',
    ]
    return '\n'.join(banner + out) + '\n'


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write('usage: amalgamate.py <entry-header> <out-file>\n')
        return 2
    text = amalgamate(sys.argv[1])
    os.makedirs(os.path.dirname(os.path.abspath(sys.argv[2])), exist_ok=True)
    with open(sys.argv[2], 'w', encoding='utf-8') as fh:
        fh.write(text)
    sys.stderr.write(f'wrote {sys.argv[2]} ({text.count(chr(10))} lines)\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

"""Find code addresses built in code with `lis rD,hi` + `addi rX,rD,lo` (callbacks
handed to thread/timer/sort APIs) that the codegen did not register. The addi may
be up to 24 words after its lis, and a start may follow a call (bl to a no-return
function such as the throw at 0x822DE658), not only a terminator.

usage: scan_code_ptrs.py <image.bin> <codegen.partition.json> <manifest.toml> [--emit]
"""
import json
import re
import struct
import sys

BASE = 0x82000000
TEXT_LO, TEXT_HI = 0x82170000, 0x82170000 + 0x10CD46C
CODE_LO, CODE_HI = 0x82170000, 0x8324D6C0

img = open(sys.argv[1], "rb").read()
known = set(int(k, 16) for k in json.load(open(sys.argv[2]))["assignments"])
manifest = open(sys.argv[3], encoding="utf-8").read()
known |= set(int(m, 16) for m in re.findall(r'functions\."0x([0-9A-Fa-f]+)"', manifest))
emit = "--emit" in sys.argv
word = lambda a: struct.unpack_from(">I", img, a - BASE)[0]


def is_terminator(w):
    op = w >> 26
    if op == 18 and not w & 1:
        return True
    return op == 19 and not w & 1 and ((w >> 1) & 0x3FF) in (16, 528) and ((w >> 21) & 0x14) == 0x14


def func_size(start, limit=0x2000):
    max_target = start
    a = start
    while a < start + limit:
        w = word(a)
        op = w >> 26
        if w == 0 and a > start:
            return a - start
        term = False
        if op == 18:
            tgt = w & 0x3FFFFFC
            if tgt & 0x2000000:
                tgt -= 0x4000000
            tgt += 0 if w & 2 else a
            if not w & 1:
                if start < tgt < start + limit and tgt > a and tgt - a < 0x400:
                    max_target = max(max_target, tgt)
                else:
                    term = True
        elif op == 16:
            tgt = w & 0xFFFC
            if tgt & 0x8000:
                tgt -= 0x10000
            tgt += 0 if w & 2 else a
            if not w & 1 and tgt > a:
                max_target = max(max_target, tgt)
        elif op == 19 and is_terminator(w):
            term = True
        if term and a >= max_target:
            return a + 4 - start
        a += 4
    return None


refs = {}
for a in range(TEXT_LO, TEXT_HI, 4):
    w = word(a)
    if w >> 26 != 15 or (w >> 16) & 0x1F != 0:  # lis rD,imm == addis rD,0,imm
        continue
    rd = (w >> 21) & 0x1F
    hi = (w & 0xFFFF) << 16
    for b in range(a + 4, min(a + 4 * 24, TEXT_HI), 4):
        v = word(b)
        if v >> 26 == 14 and (v >> 16) & 0x1F == rd:  # addi rX,rD,lo
            lo = v & 0xFFFF
            if lo & 0x8000:
                lo -= 0x10000
            t = (hi + lo) & 0xFFFFFFFF
            if CODE_LO <= t < CODE_HI and not t & 3 and t not in known:
                refs.setdefault(t, []).append(b)
            break
        if (v >> 21) & 0x1F == rd and v >> 26 not in (14,):  # rD overwritten
            break

import bisect
known_sorted = sorted(known)


def branch_target(a, w):
    op = w >> 26
    if op == 18:
        tgt = w & 0x3FFFFFC
        if tgt & 0x2000000:
            tgt -= 0x4000000
        return tgt + (0 if w & 2 else a)
    if op == 16:
        tgt = w & 0xFFFC
        if tgt & 0x8000:
            tgt -= 0x10000
        return tgt + (0 if w & 2 else a)
    return None


def same_function(src, t):
    """True when t is a label inside the function that builds it: no known
    function starts between src and t, and (for a target after src) some
    branch of that function reaches t or beyond. A target past the end of the
    builder's control flow is a separate function placed right after it (e.g.
    a callback the function registers)."""
    lo, hi = (src, t) if src < t else (t, src)
    i = bisect.bisect_right(known_sorted, lo)
    if i < len(known_sorted) and known_sorted[i] <= hi:
        return False  # a function boundary lies between them
    if t < src:
        return True
    j = bisect.bisect_right(known_sorted, src) - 1
    start = known_sorted[j] if j >= 0 else src
    for a in range(start, t, 4):
        w = word(a)
        if w >> 26 in (16, 18) and not w & 1:  # b / bc (not calls)
            bt = branch_target(a, w)
            if bt is not None and bt >= t and bt - t < 0x4000:
                return True
    return False


cands = []
for t, srcs in sorted(refs.items()):
    srcs = [s for s in srcs if not same_function(s, t)]
    if not srcs:
        continue
    prev = word(t - 4)
    if word(t) == 0 or word(t) == 0x7D084378 or word(t - 8) == 0x7D084378:
        continue
    # Inline jump tables (lis r12 / addi r12 / lwzx / mtctr / bctr, table
    # right after the bctr): the "target" is a list of code addresses.
    if CODE_LO <= word(t) < CODE_HI:
        continue
    if not (prev == 0 or is_terminator(prev) or (prev >> 26 == 18 and prev & 1)):
        continue
    size = func_size(t)
    if size is None:
        continue
    cands.append((t, size, srcs))

print(f"# {len(refs)} unregistered code addresses built with lis+addi; "
      f"{len(cands)} look like function starts", file=sys.stderr)
for t, size, srcs in cands:
    s = ", ".join(f"0x{x:08X}" for x in srcs[:3]) + (" ..." if len(srcs) > 3 else "")
    if emit:
        print(f"# Address built in code at {s}; size from linear sweep.")
        print(f'[entrypoint.functions."0x{t:08X}"]\nname = "sub_{t:08X}"\nsize = 0x{size:X}\n')
    else:
        print(f"0x{t:08X} size 0x{size:X} refs {len(srcs)} at {s}")

"""Find code addresses referenced from data (vtables, callback tables) that the
codegen did not register as functions.

usage: scan_ptrs.py <image.bin> <codegen.partition.json> <manifest.toml> [--emit]
Prints candidates; with --emit, prints manifest entries for them.
"""
import bisect
import json
import re
import struct
import sys

BASE = 0x82000000
CODE_LO, CODE_HI = 0x82170000, 0x8324D6C0

img = open(sys.argv[1], "rb").read()
known = sorted(int(k, 16) for k in json.load(open(sys.argv[2]))["assignments"])
manifest = open(sys.argv[3], encoding="utf-8").read()
declared = set(int(m, 16) for m in re.findall(r'functions\."0x([0-9A-Fa-f]+)"', manifest))
known_set = set(known) | declared
emit = "--emit" in sys.argv


def word(a):
    return struct.unpack_from(">I", img, a - BASE)[0]


def is_terminator(w):
    op = w >> 26
    if op == 18 and not w & 1:  # b (not bl)
        return True
    if op == 19 and not w & 1 and ((w >> 1) & 0x3FF) in (16, 528) and ((w >> 21) & 0x14) == 0x14:
        return True  # blr / bctr unconditional
    return False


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
        elif op == 19:
            if is_terminator(w):
                term = True
        if term and a >= max_target:
            return a + 4 - start
        a += 4
    return None


# Sections that hold real pointers. .text is excluded (instruction words alias
# 0x82xxxxxx, e.g. lwz) and so is .reloc (relocation records, not pointers).
PDATA_LO, PDATA_HI = 0x82107E00, 0x82107E00 + 0x5C120
TRUSTED = [(0x82000600, 0x82000600 + 0x1077E0, "rdata"), (PDATA_LO, PDATA_HI, "pdata"),
           (0x82164000, 0x82164000 + 0x2920, "binkcons"),  # BINK (0x8323D600) is code: skip
           (0x83254600, 0x83254600 + 0x375FF4, "data"), (0x835CAC00, 0x835CAC00 + 0x3D74, "binkdata")]

# .pdata: 8-byte records {BeginAddress, PrologLen:8 | FuncLen(words):22 | flags:2}
pdata_len = {}
for a in range(PDATA_LO, PDATA_HI, 8):
    begin, packed = struct.unpack_from(">II", img, a - BASE)
    if begin:
        pdata_len[begin] = ((packed >> 8) & 0x3FFFFF) * 4


def section_of(a):
    for lo, hi, name in TRUSTED:
        if lo <= a < hi:
            return name
    return None


refs = {}
for off in range(0, len(img) - 3, 4):
    src = BASE + off
    if section_of(src) is None:
        continue
    v = struct.unpack_from(">I", img, off)[0]
    if CODE_LO <= v < CODE_HI and not v & 3 and v not in known_set:
        refs.setdefault(v, []).append(src)


def excluded(a):
    # Checked by hand and rejected: kernel import thunks (ordinal records +
    # mtctr/bctr, handled as imports by codegen) and 0x83000BB8 (its two
    # "references" sit inside a struct of small integers).
    return 0x8323C000 <= a < 0x8323D600 or a == 0x83000BB8


cands = []
for t, srcs in sorted(refs.items()):
    if excluded(t):
        continue
    prev = word(t - 4)
    first = word(t)
    if first == 0:
        continue
    in_pdata = t in pdata_len
    # A function can also follow one that ends in a call that never returns
    # (e.g. a throw helper): prev is then a `bl`. Accept that only when some
    # reference sits in a vtable-like run, i.e. next to a known function start.
    prev_is_bl = (prev >> 26) == 18 and (prev & 1) == 1
    in_vtable = any(word(x - 4) in known_set or word(x + 4) in known_set for x in srcs)
    if not in_pdata and not (prev == 0 or is_terminator(prev) or (prev_is_bl and in_vtable)):
        continue
    # SEH scope tables (end of .rdata) point at __except/resume blocks inside
    # their parent function, not at functions. Those blocks also sit right
    # after the compiler's `mr r8,r8` try-region markers.
    if all(0x82107000 <= x < 0x82107E00 for x in srcs):
        continue
    if not in_pdata and word(t - 8) == 0x7D084378 or word(t) == 0x7D084378:
        continue
    size = pdata_len[t] if in_pdata else func_size(t)
    if size is None:
        continue
    # clamp so the new function never runs into the next known start
    i = bisect.bisect_right(known, t)
    if i < len(known) and t + size > known[i]:
        size = known[i] - t
    cands.append((t, size, srcs))

print(f"# {len(refs)} unregistered code addresses referenced from data; "
      f"{len(cands)} look like function starts", file=sys.stderr)
for t, size, srcs in cands:
    if emit:
        s = ", ".join(f"0x{x:08X}" for x in srcs[:3]) + (" ..." if len(srcs) > 3 else "")
        print(f"# Referenced from data at {s}; size from linear sweep.")
        print(f'[entrypoint.functions."0x{t:08X}"]\nname = "sub_{t:08X}"\nsize = 0x{size:X}\n')
    else:
        secs = sorted(set(section_of(x) for x in srcs))
        print(f"0x{t:08X} size 0x{size:X} refs {len(srcs)} first 0x{srcs[0]:08X} {','.join(secs)}"
              f"{' PDATA' if t in pdata_len else ''}")

"""Find switches in the generated code whose case count is smaller than what the
guest code allows, and emit [[switch_tables]] entries read from the image.

usage: check_switches.py <image.bin> <generated_dir> [--emit]
"""
import glob
import re
import struct
import sys

BASE = 0x82000000
img = open(sys.argv[1], "rb").read()
emit = "--emit" in sys.argv
w = lambda a: struct.unpack_from(">I", img, a - BASE)[0]

re_lis = re.compile(r"// lis r12,(-?\d+)")
re_addi = re.compile(r"// addi r12,r12,(-?\d+)")
re_rlw = re.compile(r"// rlwinm r0,r(\d+),2,0,29")
re_cmp = re.compile(r"// cmplwi cr\d+,r(\d+),(\d+)")
re_loc = re.compile(r"^loc_([0-9A-F]{8}):")
re_switch = re.compile(r"switch \(ctx\.r(\d+)\.u32\) \{")
re_case = re.compile(r"^\s*case (\d+):")
re_func = re.compile(r"^DEFINE_REX_FUNC\(sub_([0-9A-F]{8})\)")

found = []
for path in sorted(glob.glob(sys.argv[2] + "/fable_3_recomp.*.cpp")):
    lines = open(path, encoding="utf-8", errors="replace").read().split("\n")
    for i, line in enumerate(lines):
        m = re_switch.search(line)
        if not m:
            continue
        reg = int(m.group(1))
        # walk back over the dispatch sequence
        hi = lo = None
        bound = None
        idx_reg = None
        ncomments = 0
        for j in range(i - 1, max(i - 60, 0), -1):
            s = lines[j]
            if s.lstrip().startswith("//"):
                ncomments += 1
                if (mm := re_addi.search(s)) and lo is None:
                    lo = int(mm.group(1))
                elif (mm := re_lis.search(s)) and hi is None:
                    hi = int(mm.group(1))
                elif (mm := re_rlw.search(s)) and idx_reg is None:
                    idx_reg = int(mm.group(1))
                elif (mm := re_cmp.search(s)) and bound is None and idx_reg is not None \
                        and int(mm.group(1)) == idx_reg:
                    bound = int(mm.group(2))
            if ncomments > 14:
                break
        if hi is None or lo is None:
            continue
        table = ((hi << 16) + lo) & 0xFFFFFFFF
        cases = 0
        for k in range(i + 1, min(i + 20000, len(lines))):
            if re_case.match(lines[k]):
                cases += 1
            if "__builtin_trap(); // Switch case out of range" in lines[k] or lines[k].startswith("DEFINE_REX_FUNC"):
                break
        # count table entries that look like code addresses near the table
        n = 0
        while n < 512:
            v = w(table + 4 * n)
            if not (0x82170000 <= v < 0x8324D6C0) or abs(v - table) > 0x10000:
                break
            n += 1
        # the bctr follows the switch's 'mtctr r0' -> recover its address from labels
        bctr = None
        for j in range(i - 1, max(i - 60, 0), -1):
            if (mm := re_loc.match(lines[j])):
                # count instruction comments between the label and the switch
                k_instr = sum(1 for s in lines[j + 1:i] if s.lstrip().startswith("//"))
                bctr = int(mm.group(1), 16) + 4 * (k_instr - 1)
                break
            if (mm := re_func.match(lines[j])):
                k_instr = sum(1 for s in lines[j + 1:i] if s.lstrip().startswith("//"))
                bctr = int(mm.group(1), 16) + 4 * (k_instr - 1)
                break
        expected = bound + 1 if bound is not None else n
        if cases < expected or cases < n:
            found.append((bctr, reg, table, cases, bound, n, path.split("\\")[-1].split("/")[-1]))

print(f"# {len(found)} switches with fewer cases than the guest allows", file=sys.stderr)
for bctr, reg, table, cases, bound, n, f in found:
    want = (bound + 1) if bound is not None else n
    want = min(want, n) if n else want
    if emit and bctr and w(bctr) == 0x4E800420:  # sanity: really a bctr
        labels = ", ".join(f"0x{w(table + 4 * k):08X}" for k in range(max(want, cases)))
        print(f"# table 0x{table:08X}: codegen had {cases} cases; bound {bound}, {n} code pointers in table")
        print(f"[[switch_tables]]\naddress = 0x{bctr:08X}\nregister = {reg}\nlabels = [{labels}]\n")
    elif not emit:
        ok = "bctr ok" if bctr and w(bctr) == 0x4E800420 else f"bctr? {bctr and hex(bctr)}"
        print(f"{f}: table 0x{table:08X} r{reg} cases {cases} bound {bound} tablelen {n} {ok}")

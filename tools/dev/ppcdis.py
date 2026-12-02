"""usage: dis.py <image.bin> <addr> [before_words] [after_words]
Disassemble the guest image (base 0x82000000) around addr."""
import sys
from capstone import Cs, CS_ARCH_PPC, CS_MODE_32, CS_MODE_BIG_ENDIAN

BASE = 0x82000000
img = open(sys.argv[1], "rb").read()
addr = int(sys.argv[2], 16)
before = int(sys.argv[3]) if len(sys.argv) > 3 else 8
after = int(sys.argv[4]) if len(sys.argv) > 4 else 16
md = Cs(CS_ARCH_PPC, CS_MODE_32 | CS_MODE_BIG_ENDIAN)
start = addr - before * 4
for a in range(start, addr + after * 4, 4):
    w = img[a - BASE:a - BASE + 4]
    ins = list(md.disasm(w, a))
    txt = f"{ins[0].mnemonic} {ins[0].op_str}" if ins else ".long"
    mark = "=>" if a == addr else "  "
    print(f"{mark} {a:08X}: {w.hex()}  {txt}")

"""Linear-sweep a PE's code and list instructions that store immediates looking like
'report-id 0x02 + command' (word 0x??02 / dword 0x????02 low byte 02) or push such.
Static only. Usage: python -I re/tools/immscan.py FILE [LO HI]"""
import re, sys, os
sys.path.insert(0, os.path.dirname(__file__))
from xref import Img  # noqa: E402
img = Img(sys.argv[1])
lo = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0
hi = int(sys.argv[3], 16) if len(sys.argv) > 3 else 1 << 64
pat = re.compile(r"^(?:word|dword) ptr \[[^\]]+\], (0x[0-9a-f]+)$")
for s in img.text:
    for ins in img.cs.disasm(s.get_data(), img.base + s.VirtualAddress):
        if not (lo <= ins.address < hi) or ins.mnemonic != "mov":
            continue
        m = pat.match(ins.op_str)
        if not m:
            continue
        v = int(m.group(1), 16)
        if v & 0xFF == 0x02 and 0x0200 <= v <= 0xFFFFFFFF and ((v >> 8) & 0xFF) in range(0x11, 0x100):
            print(f"{ins.address:#x}  {ins.op_str}   cmd={(v>>8)&0xFF:#04x}")

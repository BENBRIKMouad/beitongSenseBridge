"""Show the instructions just before each call to an IAT import (static).
Usage: python -I re/tools/callctx.py FILE DLL!NAME [LO_HEX HI_HEX] [BEFORE]"""
import sys, os
sys.path.insert(0, os.path.dirname(__file__))
from xref import Img, annotate  # noqa: E402
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
img = Img(sys.argv[1]); dll, name = sys.argv[2].split("!")
iat = img.iat_va(dll, name)
lo = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0
hi = int(sys.argv[4], 16) if len(sys.argv) > 4 else 1 << 64
before = int(sys.argv[5]) if len(sys.argv) > 5 else 4
regs = {}
for s in img.text:
    sva = img.base + s.VirtualAddress
    insns = list(img.cs.disasm(s.get_data(), sva))
    for i, ins in enumerate(insns):
        if not (lo <= ins.address < hi):
            continue
        hit = f"{iat:#x}" in ins.op_str
        if img.x64 and "rip" in ins.op_str:
            import re
            m = re.search(r"rip ([+-]) (0x[0-9a-f]+)", ins.op_str)
            if m:
                d = int(m.group(2), 16) * (1 if m.group(1) == "+" else -1)
                hit = hit or ins.address + ins.size + d == iat
        if hit:
            print("----")
            for c in insns[max(0, i - before): i + 1]:
                print(annotate(img, c))

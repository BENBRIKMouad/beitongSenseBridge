"""List instructions that touch a displacement (e.g. 0xa8) and whether a call to an
IAT slot follows within N instructions. Static, read-only.
Usage: python -I re/tools/near.py FILE DISP_HEX IAT_DLL!NAME [WINDOW]"""
import sys
sys.path.insert(0, __import__("os").path.dirname(__file__))
from xref import Img  # noqa: E402
img = Img(sys.argv[1]); disp = int(sys.argv[2], 16)
dll, name = sys.argv[3].split("!"); iat = img.iat_va(dll, name)
win = int(sys.argv[4]) if len(sys.argv) > 4 else 8
pat = f"+ {disp:#x}]"
for s in img.text:
    sva = img.base + s.VirtualAddress
    raw = s.get_data()
    insns = list(img.cs.disasm(raw, sva))
    for i, ins in enumerate(insns):
        if pat in ins.op_str:
            ctx = insns[i:i + win]
            hit = any(f"{iat:#x}" in c.op_str for c in ctx)
            print(("HIT " if hit else "    ") + f"{ins.address:#x} {ins.mnemonic} {ins.op_str}")

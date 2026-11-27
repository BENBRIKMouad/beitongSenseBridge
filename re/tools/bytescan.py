"""Linear-sweep code for sequences that build a byte buffer starting with 0x02 then a
command byte (mov byte ptr [X], 2 ... mov byte ptr [X + 1], imm) within a small window.
Static only. Usage: python -I re/tools/bytescan.py FILE"""
import re, sys, os
sys.path.insert(0, os.path.dirname(__file__))
from xref import Img  # noqa: E402
img = Img(sys.argv[1])
r0 = re.compile(r"^byte ptr \[([a-z0-9]+)( [-+] (0x[0-9a-f]+))?\], 2$")
r1 = re.compile(r"^byte ptr \[([a-z0-9]+)( [-+] (0x[0-9a-f]+))?\], (0x[0-9a-f]+|\d+)$")
def off(m):
    if not m.group(2): return 0
    v = int(m.group(3), 16); return v if "+" in m.group(2) else -v
for s in img.text:
    ins = list(img.cs.disasm(s.get_data(), img.base + s.VirtualAddress))
    for i, a in enumerate(ins):
        if a.mnemonic != "mov": continue
        m = r0.match(a.op_str)
        if not m: continue
        base, o = m.group(1), off(m)
        for b in ins[i+1:i+8]:
            if b.mnemonic != "mov": continue
            n = r1.match(b.op_str)
            if n and n.group(1) == base and off(n) == o + 1:
                print(f"{a.address:#x}  [{base}{o:+#x}]=02 [+1]={n.group(4)}")
                break

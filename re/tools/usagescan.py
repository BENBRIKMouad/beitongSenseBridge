"""Find immediates that look like packed (usage_page | usage << 16) with a vendor usage
page (0xFF00-0xFFFF or 0x00FF) and a small usage, or word stores of vendor pages.
Static only. Usage: python -I re/tools/usagescan.py FILE"""
import re, sys, os
sys.path.insert(0, os.path.dirname(__file__))
from xref import Img, annotate  # noqa: E402
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
img = Img(sys.argv[1])
imm = re.compile(r", (0x[0-9a-f]+)$")
for s in img.text:
    for a in img.cs.disasm(s.get_data(), img.base + s.VirtualAddress):
        if a.mnemonic not in ("mov", "push", "cmp"):
            continue
        m = imm.search(a.op_str) if a.mnemonic != "push" else re.match(r"(0x[0-9a-f]+)$", a.op_str)
        if not m:
            continue
        v = int(m.group(1), 16)
        lo, hi = v & 0xFFFF, (v >> 16) & 0xFFFF
        if v >> 32:
            continue
        if (lo == 0x00FF or lo >= 0xFF00) and 1 <= hi <= 0x20:
            print("packed ", annotate(img, a))
        elif "word ptr" in a.op_str and not a.op_str.startswith("dword") and (v == 0xFF or v >= 0xFF00) and v <= 0xFFFF:
            print("word   ", annotate(img, a))

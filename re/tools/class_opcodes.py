"""For each MSVC x64 class whose RTTI name matches a pattern, find its vtables and list the
vendor command bytes that its virtual methods can reach, following direct calls a few levels
deep. Static only: pefile + capstone, never loads or runs the target.

Command bytes are found with xref.command_stores, as in opcode_coverage.py.

Usage: re/.venv/Scripts/python -I re/tools/class_opcodes.py FILE CLASS_REGEX [DEPTH]
"""

import os
import re
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(__file__))
from xref import Img, command_stores  # noqa: E402


class Scanner:
    def __init__(self, path):
        self.img = Img(path)
        if not self.img.x64:
            sys.exit("x64 only")
        self.data = self.img.data
        self.base = self.img.base
        self.cache = {}

    def rva2off(self, rva):
        return self.img.pe.get_offset_from_rva(rva)

    def classes(self, pattern):
        """Yield (name, [vtable VAs]) for type descriptors whose name matches."""
        pat = re.compile(pattern)
        for m in re.finditer(rb"\.\?AV([A-Za-z0-9_@]+)@@\x00", self.data):
            name = m.group(1).decode()
            if not pat.search(name):
                continue
            td_rva = self.img.pe.get_rva_from_offset(m.start() - 0x10)
            vts = []
            # COL: signature 1, offset, cdOffset, pTypeDescriptor (RVA), pClassDescriptor, pSelf
            for c in re.finditer(re.escape(struct.pack("<I", td_rva)), self.data):
                col_off = c.start() - 0x0C
                if col_off < 0 or struct.unpack_from("<I", self.data, col_off)[0] != 1:
                    continue
                col_rva = self.img.pe.get_rva_from_offset(col_off)
                if struct.unpack_from("<I", self.data, col_off + 0x14)[0] != col_rva:
                    continue
                offset = struct.unpack_from("<I", self.data, col_off + 4)[0]
                col_va = struct.pack("<Q", self.base + col_rva)
                for v in re.finditer(re.escape(col_va), self.data):
                    vts.append((offset, self.base + self.img.pe.get_rva_from_offset(v.start() + 8)))
            yield name, vts

    def vtable_methods(self, vt_va, limit=200):
        out = []
        off = self.img.va2off(vt_va)
        text = [(self.base + s.VirtualAddress, self.base + s.VirtualAddress + s.Misc_VirtualSize) for s in self.img.text]
        for i in range(limit):
            p = struct.unpack_from("<Q", self.data, off + 8 * i)[0]
            if not any(lo <= p < hi for lo, hi in text):
                break
            out.append(p)
        return out

    def function(self, va, max_bytes=0x3000):
        """Linear decode from va until a ret followed by int3 padding; returns (cmds, callees)."""
        if va in self.cache:
            return self.cache[va]
        off = self.img.va2off(va)
        code = self.data[off:off + max_bytes]
        callees, body = set(), []
        for ins in self.img.cs.disasm(code, va):
            body.append(ins)
            if ins.mnemonic == "call" and ins.op_str.startswith("0x"):
                callees.add(int(ins.op_str, 16))
            elif ins.mnemonic == "jmp" and ins.op_str.startswith("0x") and not (va <= int(ins.op_str, 16) < va + max_bytes):
                callees.add(int(ins.op_str, 16))  # tail call
            if ins.mnemonic == "ret":
                nxt = self.img.va2off(ins.address + ins.size)
                if self.data[nxt:nxt + 1] == b"\xcc":
                    break
        cmds = set(command_stores(body))
        self.cache[va] = (cmds, callees)
        return cmds, callees

    def reach(self, va, depth):
        seen, frontier, found = {va}, [va], defaultdict(set)
        for _ in range(depth + 1):
            nxt = []
            for f in frontier:
                try:
                    cmds, callees = self.function(f)
                except Exception:
                    continue
                for c, at in cmds:
                    found[c].add(at)
                for c in callees:
                    if c not in seen:
                        seen.add(c)
                        nxt.append(c)
            frontier = nxt
        return found


def main():
    path, pattern = sys.argv[1], sys.argv[2]
    depth = int(sys.argv[3]) if len(sys.argv) > 3 else 2
    sc = Scanner(path)
    for name, vts in sc.classes(pattern):
        print(f"== {name}")
        for offset, vt in sorted(set(vts)):
            methods = sc.vtable_methods(vt)
            print(f"   vtable {vt:#x} (this+{offset:#x}), {len(methods)} slots")
            for i, m in enumerate(methods):
                found = sc.reach(m, depth)
                if found:
                    cmds = ", ".join(f"0x{c:02X}@{min(a):#x}" for c, a in sorted(found.items()))
                    print(f"     slot {i:2d} {m:#x}: {cmds}")


if __name__ == "__main__":
    main()

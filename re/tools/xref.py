"""Static xref finder and small-window disassembler for PE files (T1.2).

Read-only: parses bytes with pefile and decodes with capstone. Never loads or
runs the target.

Commands (run with:  re/.venv/Scripts/python -I re/tools/xref.py ...):
  refs  FILE OFFSET            code references to the data at file OFFSET (hex)
                               x86: imm32 == VA;  x64: rip-relative disp32
  iat   FILE DLL!NAME          code references (call/jmp/mov) to an IAT slot
  dis   FILE VA [COUNT]        disassemble COUNT instructions from VA (hex)
  fn    FILE VA [BACK] [COUNT] disassemble from a guessed function start: walk back
                               up to BACK bytes to the nearest CC/C3 padding
  str   FILE VA                print the ASCII / UTF-16 string at VA
"""

import re
import struct
import sys

import capstone
import pefile


class Img:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        self.pe = pefile.PE(data=self.data, fast_load=False)
        self.base = self.pe.OPTIONAL_HEADER.ImageBase
        self.x64 = self.pe.FILE_HEADER.Machine == 0x8664
        mode = capstone.CS_MODE_64 if self.x64 else capstone.CS_MODE_32
        self.cs = capstone.Cs(capstone.CS_ARCH_X86, mode)
        self.cs.skipdata = True
        self.text = [s for s in self.pe.sections if s.Characteristics & 0x20000000]

    def off2va(self, off):
        return self.base + self.pe.get_rva_from_offset(off)

    def va2off(self, va):
        return self.pe.get_offset_from_rva(va - self.base)

    def iat_va(self, dll, name):
        for ent in self.pe.DIRECTORY_ENTRY_IMPORT:
            if ent.dll.decode().lower() != dll.lower():
                continue
            for imp in ent.imports:
                if imp.name and imp.name.decode() == name:
                    return imp.address
        return None

    def refs_to(self, va):
        out = []
        for s in self.text:
            raw = s.get_data()
            sva = self.base + s.VirtualAddress
            if self.x64:
                # any 4-byte window that, read as disp32 relative to (pos+4+k), hits va.
                # rip-relative operands end the instruction at disp+4 (+imm size k in 0..4).
                for k in (0, 1, 4):
                    for i in range(0, len(raw) - 4):
                        disp = struct.unpack_from("<i", raw, i)[0]
                        if sva + i + 4 + k + disp == va:
                            out.append((sva + i, k))
            else:
                needle = struct.pack("<I", va)
                i = raw.find(needle)
                while i != -1:
                    out.append((sva + i, 0))
                    i = raw.find(needle, i + 1)
        return out

    def dis(self, va, count=40):
        off = self.va2off(va)
        code = self.data[off : off + count * 16]
        res = []
        for ins in self.cs.disasm(code, va):
            res.append(ins)
            if len(res) >= count:
                break
        return res

    def fn_start(self, va, back=0x800):
        off = self.va2off(va)
        lo = max(0, off - back)
        for p in range(off - 1, lo, -1):
            if self.data[p] in (0xCC, 0xC3) and self.data[p + 1] not in (0xCC,):
                if self.data[p - 1] in (0xCC, 0xC3) or self.data[p] == 0xCC:
                    return self.off2va(p + 1)
        return self.off2va(lo)

    def string_at(self, va):
        off = self.va2off(va)
        b = self.data[off : off + 400]
        if len(b) > 1 and b[1] == 0 and b[0] != 0:
            end = 0
            while end + 1 < len(b) and (b[end] or b[end + 1]):
                end += 2
            return "u'" + b[:end].decode("utf-16-le", "replace") + "'"
        end = b.find(b"\0")
        return "a'" + b[: end if end >= 0 else 80].decode("latin-1") + "'"


_WORD_STORE = re.compile(r"^(?:word|dword|qword) ptr \[[^\]]+\], (0x[0-9a-f]+)$")
# byte ptr [base +/- disp], value: group 1 base, 2 sign, 3 displacement, 4 value
_BYTE_STORE = re.compile(r"^byte ptr \[(\w+)(?: ([+-]) (0x[0-9a-f]+|\d+))?\], (0x[0-9a-f]+|\d+)$")


def command_stores(instructions):
    """Yield (command, address) for each vendor packet built as report id 0x02 + command:
    a word/dword store whose low byte is 0x02, or a byte store of the command one byte after
    a byte store of 0x02 to the same base. A command needs a non-zero op nibble (low 4 bits)
    and a value of at least 0x11."""
    recent = []  # (base, disp) of the last few byte stores of 0x02
    for ins in instructions:
        if ins.mnemonic != "mov":
            continue
        m = _WORD_STORE.match(ins.op_str)
        if m:
            v = int(m.group(1), 16)
            cmd = (v >> 8) & 0xFF
            if v & 0xFF == 0x02 and v <= 0xFFFFFFFF and cmd >= 0x11 and cmd & 0xF:
                yield cmd, ins.address
            continue
        b = _BYTE_STORE.match(ins.op_str)
        if not b:
            continue
        base, val = b.group(1), int(b.group(4), 0)
        disp = int(b.group(3) or "0", 0) * (-1 if b.group(2) == "-" else 1)
        if (base, disp - 1) in recent and val >= 0x11 and val & 0xF:
            yield val, ins.address
        if val == 0x02:
            recent = (recent + [(base, disp)])[-4:]


def annotate(img, ins):
    s = f"{ins.address:#010x}  {ins.mnemonic:7} {ins.op_str}"
    # resolve immediates / rip-relative that point into the image
    for tok in ins.op_str.replace("[", " ").replace("]", " ").replace(",", " ").split():
        if tok.startswith("0x"):
            try:
                v = int(tok, 16)
            except ValueError:
                continue
            if img.x64 and "rip" in ins.op_str:
                continue
            try:
                if img.base <= v < img.base + img.pe.OPTIONAL_HEADER.SizeOfImage:
                    st = img.string_at(v)
                    if len(st) > 4:
                        s += f"    ; {st[:90]}"
            except Exception:  # noqa: BLE001
                pass
    if img.x64 and "rip +" in ins.op_str or (img.x64 and "rip -" in ins.op_str):
        try:
            disp = ins.disp if hasattr(ins, "disp") else 0
        except Exception:  # noqa: BLE001
            disp = 0
        import re

        m = re.search(r"rip ([+-]) (0x[0-9a-f]+)", ins.op_str)
        if m:
            d = int(m.group(2), 16) * (1 if m.group(1) == "+" else -1)
            tgt = ins.address + ins.size + d
            s += f"    ; ->{tgt:#x}"
            try:
                st = img.string_at(tgt)
                if len(st) > 4:
                    s += f" {st[:90]}"
            except Exception:  # noqa: BLE001
                pass
    return s


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    cmd, path = sys.argv[1], sys.argv[2]
    img = Img(path)
    if cmd == "refs":
        va = img.off2va(int(sys.argv[3], 16))
        print(f"target va {va:#x}")
        for r, k in img.refs_to(va):
            print(f"ref at {r:#x} (k={k})")
    elif cmd == "iat":
        dll, name = sys.argv[3].split("!")
        va = img.iat_va(dll, name)
        print(f"iat {name} at {va:#x}")
        for r, k in img.refs_to(va):
            print(f"ref at {r:#x}")
    elif cmd == "dis":
        va = int(sys.argv[3], 16)
        n = int(sys.argv[4]) if len(sys.argv) > 4 else 40
        for ins in img.dis(va, n):
            print(annotate(img, ins))
    elif cmd == "fn":
        va = int(sys.argv[3], 16)
        back = int(sys.argv[4], 16) if len(sys.argv) > 4 else 0x800
        n = int(sys.argv[5]) if len(sys.argv) > 5 else 200
        st = img.fn_start(va, back)
        print(f"; guessed start {st:#x} for {va:#x}")
        for ins in img.dis(st, n):
            print(annotate(img, ins))
    elif cmd == "str":
        print(img.string_at(int(sys.argv[3], 16)))


if __name__ == "__main__":
    main()

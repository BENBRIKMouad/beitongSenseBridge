"""Find direct E8 call sites to a target VA in a PE (static, read-only).
Usage: python -I re/tools/calls.py FILE TARGET_VA_HEX"""
import struct, sys
import pefile
pe = pefile.PE(sys.argv[1], fast_load=True)
tgt = int(sys.argv[2], 16)
base = pe.OPTIONAL_HEADER.ImageBase
for s in pe.sections:
    if not s.Characteristics & 0x20000000:
        continue
    raw = s.get_data(); sva = base + s.VirtualAddress
    for i in range(len(raw) - 5):
        if raw[i] in (0xE8, 0xE9):
            d = struct.unpack_from("<i", raw, i + 1)[0]
            if sva + i + 5 + d == tgt:
                print(f"{'call' if raw[i]==0xE8 else 'jmp '} at {sva+i:#x}")

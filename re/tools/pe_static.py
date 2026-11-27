"""Static, read-only dump of PE files (T1.2).

Never loads or executes the target: it reads bytes with pefile (a pure parser) and
regexes. For each input it writes, into the output directory:
  <name>.info.txt     machine, timestamp, sections, version resource
  <name>.imports.txt  DLL!symbol per line (ordinal shown when imported by ordinal)
  <name>.exports.txt  ordinal RVA name
  <name>.strings.txt  file_offset  enc  text   (ASCII and UTF-16LE, min length 4)

Usage:  python -I re/tools/pe_static.py OUTDIR FILE [FILE ...]
Run with the venv in re/.venv (pip install pefile).
"""

import os
import re
import sys

import pefile

ASCII_RE = re.compile(rb"[\x20-\x7e\t]{4,}")
# UTF-16LE: printable ASCII or CJK/other BMP chars, at least 3 code units.
U16_RE = re.compile(rb"(?:[\x20-\x7e\t]\x00|[\x00-\xff][\x4e-\x9f]|[\x00-\xff][\x30-\x31]|[\x00-\xff]\xff){3,}")


def safe_name(path):
    rel = path.replace("\\", "/")
    parts = rel.split("/")
    return "_".join(parts[-2:]) if len(parts) >= 2 else parts[-1]


def dump(path, outdir):
    with open(path, "rb") as f:
        data = f.read()
    base = os.path.join(outdir, safe_name(path))
    pe = pefile.PE(data=data, fast_load=False)

    with open(base + ".info.txt", "w", encoding="utf-8") as o:
        o.write(f"file: {path}\nsize: {len(data)}\n")
        o.write(f"machine: {hex(pe.FILE_HEADER.Machine)}\n")
        o.write(f"timestamp: {pe.FILE_HEADER.TimeDateStamp}\n")
        o.write(f"characteristics: {hex(pe.FILE_HEADER.Characteristics)}\n")
        for s in pe.sections:
            o.write(
                f"section {s.Name.rstrip(b'\\0').decode(errors='replace'):8} "
                f"va={hex(s.VirtualAddress)} vsz={hex(s.Misc_VirtualSize)} "
                f"raw={hex(s.PointerToRawData)} rawsz={hex(s.SizeOfRawData)} "
                f"entropy={s.get_entropy():.2f}\n"
            )
        for fi in getattr(pe, "FileInfo", []) or []:
            for entry in fi:
                for st in getattr(entry, "StringTable", []) or []:
                    for k, v in st.entries.items():
                        o.write(f"version {k.decode(errors='replace')}: {v.decode(errors='replace')}\n")
        if hasattr(pe, "VS_FIXEDFILEINFO") and pe.VS_FIXEDFILEINFO:
            ff = pe.VS_FIXEDFILEINFO[0]
            o.write(
                "fixed fileversion: "
                f"{ff.FileVersionMS >> 16}.{ff.FileVersionMS & 0xFFFF}."
                f"{ff.FileVersionLS >> 16}.{ff.FileVersionLS & 0xFFFF}\n"
            )
        sec = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_SECURITY"]]
        o.write(f"authenticode: off={hex(sec.VirtualAddress)} size={sec.Size}\n")

    with open(base + ".imports.txt", "w", encoding="utf-8") as o:
        for attr in ("DIRECTORY_ENTRY_IMPORT", "DIRECTORY_ENTRY_DELAY_IMPORT"):
            for ent in getattr(pe, attr, []) or []:
                dll = ent.dll.decode(errors="replace")
                tag = "" if attr == "DIRECTORY_ENTRY_IMPORT" else " [delay]"
                for imp in ent.imports:
                    name = imp.name.decode(errors="replace") if imp.name else f"#ord{imp.ordinal}"
                    o.write(f"{dll}!{name}{tag}\n")

    with open(base + ".exports.txt", "w", encoding="utf-8") as o:
        exp = getattr(pe, "DIRECTORY_ENTRY_EXPORT", None)
        if exp:
            o.write(f"dllname: {pe.get_string_at_rva(exp.struct.Name)!r}\n")
            for s in exp.symbols:
                name = s.name.decode(errors="replace") if s.name else ""
                fwd = f" -> {s.forwarder.decode(errors='replace')}" if s.forwarder else ""
                o.write(f"{s.ordinal}\t{hex(s.address)}\t{name}{fwd}\n")

    with open(base + ".strings.txt", "w", encoding="utf-8") as o:
        hits = []
        for m in ASCII_RE.finditer(data):
            hits.append((m.start(), "a", m.group().decode("ascii")))
        for m in U16_RE.finditer(data):
            raw = m.group()
            if m.start() % 2:
                # keep only aligned runs; misaligned ones are mostly noise
                continue
            try:
                txt = raw.decode("utf-16-le")
            except UnicodeDecodeError:
                continue
            if len(txt) >= 3 and not txt.isascii() or len(txt) >= 4:
                hits.append((m.start(), "u", txt))
        hits.sort()
        for off, enc, txt in hits:
            o.write(f"{off:08x}\t{enc}\t{txt}\n")
    pe.close()
    print(f"ok {path}")


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    outdir = sys.argv[1]
    os.makedirs(outdir, exist_ok=True)
    for p in sys.argv[2:]:
        try:
            dump(p, outdir)
        except Exception as e:  # noqa: BLE001  keep going over the batch
            print(f"FAIL {p}: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

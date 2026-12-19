"""List every vendor command byte Betop's software can send to a KP70-family pad, and fail if
docs/protocol/betop-kp70.md has no row for it in a section-2 command table.

Static only: reads the extracted JS as text and the native binaries as bytes (pefile +
capstone). Never loads or runs them.

Sources:
  JS      chartoHex(0xOP | (0xSUB << 4) [| (type << 6)]) builders and uartPack([...]) in kp70*.js
  native  packets the C++ apps build on the stack: report id 0x02 + command
          (xref.command_stores)

Usage:  re/.venv/Scripts/python -I re/tools/opcode_coverage.py [--json]
Exit 0 when every byte is documented, 1 when some are not, 2 when an input is missing.
"""

import json
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, os.path.dirname(__file__))
from xref import Img, command_stores  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
JS_DIR = ROOT / "re" / "betop-asar-js"
APP = ROOT / "betopgame" / "uQPyfSxx"
SPEC = ROOT / "docs" / "protocol" / "betop-kp70.md"

JS_FILES = ["kp70.js", "kp70a1.js", "kp70b.js", "kp70c.js", "kp70c1.js", "kp70c2.js", "kp70c3.js", "kp70c4.js"]
NATIVE = [
    "bin/newAIPan/newAIPan.exe",
    "bin/newAIPan/BetopGameSDK.dll",
    "bin/aipan70/aipan70.exe",
    "bin/aipan70/BetopGameSDK.dll",
    "bin/BetopJoyCommon.dll",
    "bin/BetopJoyCommonCloud.dll",
    "bin/extfw/BetopFirmwareExt.exe",
    "resources/app/20261125.node",
    # Downloaded by Betop's app for AI Adaptive (T1.4.5); sends 0x56 and 0x76 itself.
    "bin/GameCenterDetApp23/btGameCenterDet.exe",
]

BUILDER = re.compile(
    r"chartoHex\(\s*0x([0-9a-f])\s*\|\s*\(\s*(0x[0-9a-f]|\w+)\s*<<\s*4\s*\)"
    r"(?:\s*\|\s*\(\s*(0x[0-9a-f]|\w+)\s*<<\s*6\s*\))?",
    re.I,
)
UART = re.compile(r"uartPack\(\[\s*0x([0-9a-f])\s*\|\s*\(\s*0x([0-9a-f])\s*<<\s*4\s*\)", re.I)


def js_bytes():
    found = defaultdict(set)
    for name in JS_FILES:
        path = JS_DIR / name
        if not path.exists():
            sys.exit(f"missing {path}")
        for n, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if line.lstrip().startswith("//"):
                continue
            for m in BUILDER.finditer(line):
                op = int(m.group(1), 16)
                sub, typ = m.group(2), m.group(3)
                subs = [int(sub, 16)] if sub.startswith("0x") else [1, 2, 3]
                types = [0] if typ is None else ([int(typ, 16)] if typ.startswith("0x") else [0, 1, 2, 3])
                for s in subs:
                    for t in types:
                        found[op | (s << 4) | (t << 6)].add(f"{name}:{n}")
            for m in UART.finditer(line):
                found[int(m.group(1), 16) | (int(m.group(2), 16) << 4)].add(f"{name}:{n} (uartPack)")
    return found


def native_bytes():
    found = defaultdict(set)
    for rel in NATIVE:
        path = APP / rel
        if not path.exists():
            sys.exit(f"missing {path}")
        img = Img(str(path))
        for sec in img.text:
            for cmd, at in command_stores(img.cs.disasm(sec.get_data(), img.base + sec.VirtualAddress)):
                found[cmd].add(f"{rel}@{at:#x}")
    return found


def documented(spec_text):
    """Wire bytes with a row of their own in a table of section 2 (Commands): the first cell
    of the row names them. A passing mention elsewhere does not count."""
    start = spec_text.index("\n## 2. Commands")
    end = spec_text.index("\n## ", start + 1)
    found = set()
    for line in spec_text[start:end].splitlines():
        if line.startswith("| `0x"):
            first = line.split("|")[1]
            found |= {int(h, 16) for h in re.findall(r"`0x([0-9A-Fa-f]{2})`", first)}
    return found


def main():
    if not SPEC.exists():
        sys.exit(2)
    js, nat = js_bytes(), native_bytes()
    docs = documented(SPEC.read_text(encoding="utf-8"))
    rows = []
    for b in sorted(set(js) | set(nat)):
        rows.append({
            "wire": f"0x{b:02X}",
            "op": b & 0xF,
            "sub": (b >> 4) & 3 if b & 0xF == 2 else b >> 4,
            "type": b >> 6 if b & 0xF == 2 else 0,
            "documented": b in docs,
            "js": sorted(js.get(b, ())),
            "native": sorted(nat.get(b, ())),
        })
    if "--json" in sys.argv:
        print(json.dumps(rows, indent=1))
    else:
        for r in rows:
            mark = "ok  " if r["documented"] else "MISS"
            where = (r["js"][:2] + r["native"][:3])
            more = len(r["js"]) + len(r["native"]) - len(where)
            print(f"{mark} {r['wire']}  op {r['op']} sub {r['sub']} type {r['type']}  "
                  f"js {len(r['js'])} native {len(r['native'])}  {', '.join(where)}{f' +{more}' if more > 0 else ''}")
    missing = [r["wire"] for r in rows if not r["documented"]]
    print(f"\n{len(rows)} command bytes, {len(missing)} undocumented: {' '.join(missing) or '-'}")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())

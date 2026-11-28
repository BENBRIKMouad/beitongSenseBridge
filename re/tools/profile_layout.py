"""Compute the byte/bit layout of a Betop profile struct declared in a per-model JS file.

Betop declares each config struct as a JS object literal of bit widths, for example
`let appset_baseData_o = { activateFlag: 32, config_base_index0: { light_type: 8, ... }, ... }`,
with `new Array(N).fill(X)` for repeats. profile_helper.js (convProfilePos/convSingleProfile)
packs fields in declaration order, LSB first, little endian, with no padding. This tool
reproduces that layout. Static only: the JS is read as text, never run.

Usage:
  re/.venv/Scripts/python -I re/tools/profile_layout.py JS_FILE VAR [--filter REGEX] [--block N]
      [--json]
VAR is the struct name, for example appset_baseData_o. --block is the write block size in
bytes (48 = CONFIG_PROFILE_BLOB_SIZE on the PC channel); each row gets its block number.
"""

import json
import re
import sys


def strip_comments(src):
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c in "\"'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith("//", i):
            while i < n and src[i] != "\n":
                i += 1
        elif src.startswith("/*", i):
            i = src.index("*/", i) + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


TOKEN = re.compile(r"\s*(new\s+Array|0x[0-9a-fA-F]+|\d+|[A-Za-z_$][\w$]*|[{}()\[\],:.])")


class Parser:
    def __init__(self, text, consts=None):
        self.consts = consts or {}
        self.toks = []
        pos = 0
        while pos < len(text):
            m = TOKEN.match(text, pos)
            if not m:
                if text[pos:].strip() == "":
                    break
                raise SyntaxError(f"unexpected {text[pos:pos + 30]!r}")
            self.toks.append(m.group(1))
            pos = m.end()
        self.i = 0

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else None

    def take(self, want=None):
        t = self.toks[self.i]
        if want is not None and t != want:
            raise SyntaxError(f"expected {want!r}, got {t!r} at token {self.i}")
        self.i += 1
        return t

    def value(self):
        t = self.peek()
        if t == "{":
            return self.obj()
        if t == "[":
            self.take("[")
            items = []
            while self.peek() != "]":
                items.append(self.value())
                if self.peek() == ",":
                    self.take(",")
            self.take("]")
            return items
        if t.startswith("new"):
            self.take()
            self.take("(")
            n = self.number(self.take())
            self.take(")")
            self.take(".")
            self.take("fill")
            self.take("(")
            v = self.value()
            self.take(")")
            return [json.loads(json.dumps(v)) for _ in range(n)]
        if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", t) or t in self.consts:
            self.take()
            return self.number(t)
        raise SyntaxError(f"unsupported value {t!r}")

    def number(self, t):
        if t in self.consts:
            return self.consts[t]
        return int(t, 0)

    def obj(self):
        self.take("{")
        out = {}
        while self.peek() != "}":
            key = self.take()
            self.take(":")
            out[key] = self.value()
            if self.peek() == ",":
                self.take(",")
        self.take("}")
        return out


def extract(src, var):
    m = re.search(r"\b(?:let|var|const)\s+" + re.escape(var) + r"\s*=\s*\{", src)
    if not m:
        sys.exit(f"{var} not found")
    start = m.end() - 1
    depth = 0
    for j in range(start, len(src)):
        depth += {"{": 1, "}": -1}.get(src[j], 0)
        if depth == 0:
            return src[start:j + 1]
    sys.exit(f"{var}: unbalanced braces")


def layout(node, path="", pos=0, rows=None):
    """Return (rows, end_bit). JS `for...in` visits integer-like keys first, ascending; the
    structs here use no such keys, which is checked."""
    rows = [] if rows is None else rows
    items = enumerate(node) if isinstance(node, list) else node.items()
    if isinstance(node, dict) and any(re.fullmatch(r"\d+", k) for k in node):
        sys.exit(f"{path}: integer-like key changes JS iteration order")
    for k, v in items:
        p = f"{path}[{k}]" if isinstance(node, list) else (f"{path}.{k}" if path else k)
        if isinstance(v, (dict, list)):
            _, pos = layout(v, p, pos, rows)
        else:
            rows.append({"field": p, "byte": pos // 8, "bit": pos % 8, "bits": v})
            pos += v
    return rows, pos


def main():
    args = sys.argv[1:]
    as_json = "--json" in args
    flt = args[args.index("--filter") + 1] if "--filter" in args else None
    block = int(args[args.index("--block") + 1]) if "--block" in args else 48
    js, var = args[0], args[1]
    src = strip_comments(open(js, encoding="utf-8", errors="replace").read())
    consts = {m.group(1): int(m.group(2), 0) for m in re.finditer(
        r"^\s*(?:var|let|const)\s+([A-Z_][A-Z0-9_]*)\s*=\s*(0x[0-9a-fA-F]+|\d+)\s*;", src, re.M)}
    tree = Parser(extract(src, var), consts).value()
    rows, end = layout(tree)
    for r in rows:
        r["block"] = r["byte"] // block
    shown = [r for r in rows if not flt or re.search(flt, r["field"])]
    if as_json:
        print(json.dumps({"var": var, "bits": end, "bytes": (end + 7) // 8, "rows": shown}, indent=1))
        return
    print(f"{var}: {end} bits = {(end + 7) // 8} bytes, {len(rows)} fields, block size {block}")
    for r in shown:
        print(f"  byte {r['byte']:4d} bit {r['bit']}  {r['bits']:2d} bits  block {r['block']:2d}  {r['field']}")


if __name__ == "__main__":
    main()

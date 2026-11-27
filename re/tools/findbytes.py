"""Find ASCII and UTF-16LE occurrences of a literal in a file (static).
Usage: python -I re/tools/findbytes.py FILE TEXT [TEXT...]"""
import sys
data = open(sys.argv[1], "rb").read()
for t in sys.argv[2:]:
    for enc, b in (("a", t.encode()), ("u", t.encode("utf-16-le"))):
        i = data.find(b)
        while i != -1:
            print(f"{t}\t{enc}\t{i:#x}")
            i = data.find(b, i + 1)

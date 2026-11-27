import json, struct, sys, os, re
src, out, pat = sys.argv[1], sys.argv[2], re.compile(sys.argv[3], re.I)
f = open(src, 'rb')
hdr = f.read(16)
_, hsize, _, jlen = struct.unpack('<IIII', hdr)
j = json.loads(f.read(jlen))
base = 8 + hsize
def walk(node, path):
    for name, n in node.get('files', {}).items():
        p = path + '/' + name
        if 'files' in n: yield from walk(n, p)
        else: yield p, n
for p, n in walk(j, ''):
    if 'offset' not in n: continue
    if pat.search(p):
        print(n['size'], p)
        if out != '-':
            f.seek(base + int(n['offset'])); data = f.read(n['size'])
            dst = os.path.join(out, p.lstrip('/').replace('/', os.sep))
            os.makedirs(os.path.dirname(dst), exist_ok=True); open(dst, 'wb').write(data)

import os
import sys, pickle, re as _re
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.py')).read().split("if __name__ == '__main__':")[0])
d = pickle.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.pkl'), 'rb'))
vts = d['vts']; starts = {a: n for a, n in vts}
SDK = 0x129C18
def vt_refs(fn, depth=0, seen=None, out=None):
    seen = seen if seen is not None else set(); out = out if out is not None else []
    if fn in seen or depth > 3: return out
    seen.add(fn)
    for i in md.disasm(bytes(img[fn:fn + 0x500]), base + fn):
        for m in _re.finditer(r'0x([0-9a-f]{8})', i.op_str):
            v = int(m.group(1), 16) - base
            if v in starts and i.mnemonic == 'mov' and 'dword ptr [' in i.op_str: out.append((depth, hex(v), starts[v]))
        if i.mnemonic == 'call':
            try:
                t = int(i.op_str, 16) - base
                if t0 <= t < t1: vt_refs(t, depth + 1, seen, out)
            except ValueError: pass
        if i.mnemonic == 'ret': break
    return out
for k in (8, 10, 12):
    fn = u32(SDK + 4 * k) - base
    print(f"SDK[{k}] 0x{fn:06X} writes vtables:", sorted(set(vt_refs(fn)))[:8])
# Strings near: NpConvexMesh error text usage, for confirmation
for v in ('createConvexMesh', 'createTriangleMesh', 'createHeightField'):
    print(v, v.encode() in bytes(img))

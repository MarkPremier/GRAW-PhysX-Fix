import os
import sys, pickle
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.py')).read().split("if __name__ == '__main__':")[0])
d = pickle.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.pkl'), 'rb'))
vts = d['vts']
# SDK vtable: the one whose slot 4 function (createScene) references the NpScene vtable 0x12B190 within 2 calls
SCENE_VT = base + 0x12B190
def refs_imm(fn, val, depth=0, seen=None):
    seen = seen if seen is not None else set()
    if fn in seen or depth > 2: return False
    seen.add(fn)
    for i in md.disasm(bytes(img[fn:fn + 0x400]), base + fn):
        if f"0x{val:x}" in i.op_str: return True
        if i.mnemonic == 'call':
            try:
                t = int(i.op_str, 16) - base
                if t0 <= t < t1 and refs_imm(t, val, depth + 1, seen): return True
            except ValueError: pass
        if i.mnemonic == 'ret': break
    return False
sdk = [(a, n) for a, n in vts if n >= 20 and refs_imm(u32(a + 16) - base, SCENE_VT)]
print("SDK vtable candidates:", [(hex(a), n) for a, n in sdk])
for a, n in sdk:
    for k in range(n):
        fn = u32(a + 4 * k) - base
        first = [f"{i.mnemonic} {i.op_str}" for i in md.disasm(bytes(img[fn:fn + 0x30]), base + fn)][:4]
        print(f"  [{k:2}] 0x{fn:06X} ret={retn(fn)}: " + " ; ".join(first))

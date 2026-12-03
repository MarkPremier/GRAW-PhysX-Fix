import os
import sys
# v69: find the internal triangle-mesh class behind NxTriangleMesh 0x12B800: a vtable whose
# entries +0x24..+0x30 (getCount/getFormat/getBase/getStride if the public order holds) are all
# two-argument functions (ret 8) and +0x20 (getSubmeshCount) takes none; print them.
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233d.py')).read().split("A, S = 0x1277D0")[0])
def retn(fn):
    for i in md.disasm(bytes(img[fn:fn + 0x400]), base + fn):
        if i.mnemonic == 'ret': return i.op_str or '0'
        if i.mnemonic == 'int3': return None
    return None
def code(f): return 0x1000 <= f < 0x110000
for vt in range(0x120000, 0x130000, 4):
    if code(u32(vt - 4) - base): continue
    fs = []
    for s in range(20):
        f = u32(vt + 4 * s) - base
        if not code(f): break
        fs.append(f)
    if len(fs) < 13: continue
    r = [retn(fs[s]) for s in (8, 9, 10, 11, 12)]
    if r == ['0', '8', '8', '8', '8']:
        print('--- internal? 0x%06X (%d slots)' % (vt, len(fs)))
        for k in range(len(fs)): show('  0x%06X' % vt, vt, k, 14)

import os
import sys
# v69: vtables with >= 4 consecutive one-line forwards "mov ecx,[ecx+X]; mov eax,[ecx]; jmp [eax+Y]"
# (Y rising by 4): the public mesh wrappers (NxConvexMesh 0x128B18 and, hopefully, NxTriangleMesh).
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233d.py')).read().split("A, S = 0x1277D0")[0])
def fwd(fn):
    b = bytes(img[fn:fn + 8])
    if b[0:2] == b'\x8b\x49' and b[3:5] == b'\x8b\x01' and b[5:7] == b'\xff\x60':
        return (b[2], b[7])
    return None
for vt in range(0x120000, 0x130000, 4):
    if 0x1000 <= u32(vt - 4) - base < 0x110000: continue   # not a table start
    run, best, s = 0, 0, 0
    fs = []
    while s < 40:
        f = u32(vt + 4 * s) - base
        if not (0x1000 <= f < 0x110000): break
        fs.append(fwd(f)); s += 1
    for i in range(1, len(fs)):
        if fs[i] and fs[i - 1] and fs[i][0] == fs[i - 1][0] and fs[i][1] == fs[i - 1][1] + 4:
            run += 1; best = max(best, run)
        else: run = 0
    if best >= 3:
        print('vtable 0x%06X  %d slots: ' % (vt, len(fs)) + ' '.join('%d:%s' % (i, ('+%X/%X' % x) if x else '.') for i, x in enumerate(fs)))

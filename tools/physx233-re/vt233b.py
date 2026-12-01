import os
# Precise 2.3.3 vtable boundaries: starts = addresses written by constructors
# (any dword in .text equal to an address inside a pointer run), then align.
import sys
sys.argv = [sys.argv[0]]
exec(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.py')).read().split("if __name__ == '__main__':")[0])
import re as _re
inrun = {}
for r, n in cands:
    for k in range(n): inrun[r + 4 * k] = (r, n)
starts = set()
tb = img[t0:t1]
for m in _re.finditer(rb'(?s).{4}', b''):
    pass
for off in range(0, len(tb) - 4):
    v = struct.unpack_from('<I', tb, off)[0] - base
    if v in inrun:
        # only immediates of "mov [reg(+d)], imm32" (C7 xx ...) -- check opcode a few bytes back
        for back in (2, 3, 6):
            if off - back >= 0 and tb[off - back] == 0xC7:
                starts.add(v); break
vts = []
for r, n in cands:
    s = sorted(x for x in starts if r <= x < r + 4 * n)
    if not s or s[0] != r: s = [r] + s
    s.append(r + 4 * n)
    for a, b in zip(s, s[1:]):
        if b - a >= 4 * 6: vts.append((a, (b - a) // 4))
print(f"{len(starts)} constructor-referenced starts, {len(vts)} vtables")
def find_vt(rva_fn, slot):
    for a, n in vts:
        if slot < n and u32(a + 4 * slot) - base == rva_fn: return a, n
    return None
print("scene (createFluid 0x8D700 @69):", find_vt(0x8D700, 69), " simulate 0x89530 / fetch 0x896B0 slots:",
      [k for a, n in vts if find_vt(0x8D700, 69) and a == find_vt(0x8D700, 69)[0] for k in range(n) if u32(a + 4 * k) - base in (0x89530, 0x896B0)])
rets = {a: [retn(u32(a + 4 * k) - base) for k in range(n)] for a, n in vts}
want = ['NxScene', 'NxActor', 'NxShape', 'NxBoxShape', 'NxSphereShape', 'NxCapsuleShape', 'NxConvexShape', 'NxPhysicsSDK', 'NxConvexMesh']
results = {}
for cls in want:
    best = []
    for ver, root in H.items():
        hs = sigs(root, cls)
        for a, n in vts:
            if n < len(hs) * 0.7 or n > len(hs) * 1.4: continue
            sc, mp = align(hs, rets[a])
            best.append((sc / len(hs), ver, a, n, mp))
    best.sort(key=lambda x: -x[0])
    results[cls] = best
    print(f"== {cls}: " + "; ".join(f"0x{a:X}({n}) {ver} {sc:.2f}" for sc, ver, a, n, mp in best[:4]))
import pickle
pickle.dump({'vts': vts, 'rets': rets, 'results': {k: [(sc, ver, a, n, mp) for sc, ver, a, n, mp in v[:6]] for k, v in results.items()}},
            open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'vt233.pkl'), 'wb'))

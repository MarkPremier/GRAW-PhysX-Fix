import os
# Map PhysX 2.3.3 vtables (no RTTI) by aligning each function's stack-argument size
# ("ret N") against the method lists of the 2.2.0 and 2.6.4 headers.
import re, sys, struct, pefile, capstone
CORE = r"C:/Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.3.3/PhysXCore.dll"
H = {
    '2.2.0': os.environ.get('PHYSX220_INC', 'sdk220/Physics/include'),
    '2.6.4': os.environ.get('PHYSX264_INC', 'sdk264/Physics/include'),
}
pe = pefile.PE(CORE); base = pe.OPTIONAL_HEADER.ImageBase
img = pe.get_memory_mapped_image()
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
text = [s for s in pe.sections if s.Name.startswith(b'.text')][0]
t0, t1 = text.VirtualAddress, text.VirtualAddress + text.Misc_VirtualSize
def u32(r): return struct.unpack_from('<I', img, r)[0]

retcache = {}
def retn(rva, depth=0):
    """stack bytes popped by the function at rva (None = unknown)"""
    if rva in retcache: return retcache[rva]
    res = None
    code = img[rva:rva + 0x600]
    for i in md.disasm(bytes(code), base + rva):
        if i.mnemonic == 'jmp' and i.address == base + rva and depth < 3:
            try:
                tgt = int(i.op_str, 16) - base
                res = retn(tgt, depth + 1)
            except ValueError: res = None
            break
        if i.mnemonic == 'ret':
            res = int(i.op_str, 16) if i.op_str else 0
            break
        if i.mnemonic == 'int3': break
    retcache[rva] = res
    return res

# candidate vtables: runs of >= 6 dwords pointing into .text (in non-code sections)
cands = []
for sec in pe.sections:
    if sec.Name.startswith(b'.text'): continue
    a, b = sec.VirtualAddress, sec.VirtualAddress + sec.Misc_VirtualSize
    r = a
    while r < b - 4:
        n = 0
        while r + 4 * n < b and t0 <= u32(r + 4 * n) - base < t1: n += 1
        if n >= 6:
            cands.append((r, n)); r += 4 * n
        else: r += 4

# ---- header signatures: stack bytes per method (thiscall; hidden return ptr for class values)
BYVAL = {'NxMat34': 48, 'NxMat33': 36, 'NxVec3': 12, 'NxQuat': 16, 'NxBounds3': 24, 'NxGroupsMask': 16, 'NxF64': 8, 'double': 8}
RETCLASS = ('NxMat34', 'NxMat33', 'NxVec3', 'NxQuat', 'NxBounds3', 'NxGroupsMask', 'NxSphere', 'NxBox', 'NxCapsule')
def argbytes(sig):
    m = re.search(r'virtual\s+(.*?)\b(~?\w+)\s*\((.*)\)', sig)
    ret, name, params = m.group(1).strip(), m.group(2), m.group(3)
    n = 0
    if any(re.search(r'\b' + c + r'\b', ret) for c in RETCLASS) and '*' not in ret and '&' not in ret: n += 4
    params = re.sub(r'=\s*[^,]+', '', params).strip()
    if params and params != 'void':
        depth = 0; cur = ''; parts = []
        for ch in params:
            if ch == '<': depth += 1
            if ch == '>': depth -= 1
            if ch == ',' and depth == 0: parts.append(cur); cur = ''
            else: cur += ch
        parts.append(cur)
        for p in parts:
            p = p.strip()
            if '*' in p or '&' in p: n += 4; continue
            t = p.split()[0] if p.split() else ''
            if p.startswith('const '): t = p.split()[1]
            n += BYVAL.get(t, 4)
    if name.startswith('~'): n = 4   # scalar deleting destructor: flags arg
    return name, n

def body(root, fn, cls):
    src = open(f"{root}/{fn}", encoding='latin1').read()
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S); src = re.sub(r'//[^\n]*', '', src)
    m = re.search(r'class\s+(?:NX\w+\s+)?' + cls + r'\s*(:[^{;]*)?\{', src)
    if not m: return None, None
    basec = None
    if m.group(1):
        b = re.search(r'public\s+(\w+)', m.group(1)); basec = b.group(1) if b else None
    j = m.end() - 1; depth = 0
    for k in range(j, len(src)):
        if src[k] == '{': depth += 1
        elif src[k] == '}':
            depth -= 1
            if depth == 0: break
    return src[j:k], basec
FILES = {'NxScene': 'NxScene.h', 'NxActor': 'NxActor.h', 'NxShape': 'NxShape.h', 'NxBoxShape': 'NxBoxShape.h',
         'NxSphereShape': 'NxSphereShape.h', 'NxCapsuleShape': 'NxCapsuleShape.h', 'NxConvexShape': 'NxConvexShape.h',
         'NxConvexMesh': 'NxConvexMesh.h', 'NxPhysicsSDK': 'NxPhysicsSDK.h', 'NxPlaneShape': 'NxPlaneShape.h'}
def sigs(root, cls):
    b, basec = body(root, FILES[cls], cls)
    if b is None: return None
    own = [argbytes(re.sub(r'\s+', ' ', m.group(0))) for m in re.finditer(r'virtual\s+[^;{}]*?(~?\w+)\s*\([^;{}]*\)[^;{}]*', b)]
    if basec and basec in FILES: return sigs(root, basec) + own
    return own

def align(hdr, bin_):
    """global alignment of header (name, bytes) vs binary ret list; returns score, mapping name->slot"""
    n, m = len(hdr), len(bin_)
    INF = -10**9
    S = [[INF] * (m + 1) for _ in range(n + 1)]; P = [[None] * (m + 1) for _ in range(n + 1)]
    S[0][0] = 0
    for i in range(n + 1):
        for j in range(m + 1):
            if S[i][j] == INF: continue
            if i < n and j < m:
                b = bin_[j]; sc = 2 if b == hdr[i][1] else (-3 if b is not None else 0)
                if S[i][j] + sc > S[i + 1][j + 1]: S[i + 1][j + 1] = S[i][j] + sc; P[i + 1][j + 1] = (i, j, 'M')
            if i < n and S[i][j] - 2 > S[i + 1][j]: S[i + 1][j] = S[i][j] - 2; P[i + 1][j] = (i, j, 'H')   # header method absent in 2.3.3
            if j < m and S[i][j] - 2 > S[i][j + 1]: S[i][j + 1] = S[i][j] - 2; P[i][j + 1] = (i, j, 'B')   # extra 2.3.3 method
    i, j = n, m; mp = {}
    while P[i][j]:
        pi, pj, k = P[i][j]
        if k == 'M': mp.setdefault(hdr[pi][0], []).append(pj)
        i, j = pi, pj
    return S[n][m], mp

if __name__ == '__main__':
    print(f"{len(cands)} candidate vtables")
    want = sys.argv[1:] or ['NxScene', 'NxActor', 'NxShape', 'NxBoxShape', 'NxSphereShape', 'NxCapsuleShape', 'NxConvexShape', 'NxPhysicsSDK']
    rets = {r: [retn(u32(r + 4 * k) - base) for k in range(n)] for r, n in cands}
    for cls in want:
        best = []
        for ver, root in H.items():
            hs = sigs(root, cls)
            for r, n in cands:
                if n < len(hs) * 0.6 or n > len(hs) * 1.6: continue
                sc, mp = align(hs, rets[r])
                best.append((sc / len(hs), ver, r, n, mp))
        best.sort(key=lambda x: -x[0])
        print(f"== {cls}: top candidates")
        for sc, ver, r, n, mp in best[:4]:
            print(f"   vtable RVA 0x{r:X} ({n} slots) vs {ver}: score {sc:.2f}")

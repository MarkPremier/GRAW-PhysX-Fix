"""v86: exports what fillharness.exe needs from a recording and the PhysXBake-N.bin dumps
next to it: per bake N and chunk scene, the blast position, the bake (Z-up pieces only)
and the scene's level triangles (scene-local) as recorded at that blast.

    python fill_export.py PhysXRecord-....bin BAKE:EMITTER [BAKE:EMITTER ...]

BAKE:EMITTER pairs the bake number with the emitter index (0-based, in the order the
recording lists them; the shim log's "PPU bake N" / "burst" lines say which). Writes
bN_<scene>.bin in the current folder. For the 2026-12-04 15:09 recording:
1:0 2:1 3:2 4:3 5:4 6:5 7:7.
"""
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ppu-recorder"))
from analyze import read_records, R_EMITTER, R_ACTOR_INFO, R_TRIMESH  # noqa
from meshes import xform  # noqa

rec = sys.argv[1]
G = os.path.dirname(os.path.abspath(rec))
meshes, statics, emitters = {}, [], []
for typ, t, p in read_records(rec):
    if typ == R_TRIMESH:
        mp, nv, nt, tf = struct.unpack_from("<IIII", p, 0)
        vs = np.frombuffer(p, np.float32, nv * 3, 16).reshape(-1, 3)
        ts = np.frombuffer(p, np.uint32, nt * 3, 16 + nv * 12).reshape(-1, 3)
        meshes[(mp, nv, nt)] = (vs, ts)
    elif typ == R_ACTOR_INFO:
        sc, a, dyn = struct.unpack_from("<III", p, 0)
        m = struct.unpack_from("<12f", p, 12)
        ns, = struct.unpack_from("<I", p, 60)
        o = 64
        sh = []
        for i in range(ns):
            rva, kind = struct.unpack_from("<II", p, o)
            lp = struct.unpack_from("<12f", p, o + 8)
            d = struct.unpack_from("<3I", p, o + 56)
            nv, = struct.unpack_from("<I", p, o + 68)
            if kind == 6:
                sh.append((lp, d))
            o += 72 + nv * 12
        if sh and not dyn:
            statics.append((t, sc, m, sh))
    elif typ == R_EMITTER:
        emitters.append((t, struct.unpack_from("<3f", p[8:], 0x24)))


def bake(k):
    b = open(os.path.join(G, "PhysXBake-%d.bin" % k), "rb").read()
    n, = struct.unpack_from("<I", b, 16)
    return np.frombuffer(b, np.float32, n * 9, 20).reshape(n, 3, 3).astype(np.float64)


def scenes_at(te):
    """each chunk scene's static triangle meshes as recorded around the blast at te (scene-local)"""
    out = {}
    for t, sc, m, sh in statics:
        if not (te - 0.5 <= t <= te + 1.5):
            continue
        for lp, d in sh:
            if tuple(d) not in meshes:
                continue
            vs, ts = meshes[tuple(d)]
            wv = np.array([xform(m, lp, v) for v in vs], np.float64)
            out.setdefault(sc, []).append(wv[ts])
    return {sc: np.concatenate(v) for sc, v in out.items()}


for arg in sys.argv[2:]:
    k, ei = map(int, arg.split(":"))
    te, e = emitters[ei]
    B = bake(k)
    B = B[B[:, :, 2].mean(1) < e[2] + 100].astype(np.float32)
    for sc, T in scenes_at(te).items():
        name = "b%d_%x.bin" % (k, sc)
        with open(name, "wb") as f:
            f.write(struct.pack("<3f", *e))
            f.write(struct.pack("<I", len(B)))
            f.write(B.tobytes())
            f.write(struct.pack("<I", len(T)))
            f.write(T.astype(np.float32).tobytes())
        print(name, len(B), "bake triangles,", len(T), "level triangles")

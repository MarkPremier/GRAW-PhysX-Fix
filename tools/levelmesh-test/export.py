#!/usr/bin/env python3
"""Writes one chunk scene's level triangles (scene-local) and test ray hits from a
recorder-v2 recording, for lmtest.exe (which runs LevelMesh.h on them).

    python export.py PhysXRecord-....bin SCENE OFFX OFFY OUT.bin

SCENE is the scene pointer in hex (see meshes.py), OFFX/OFFY its true offset (world =
local + offset; register.py). The ray hits are where downward rays from 6 m above
each emitter's floor first meet the triangles, on the shim's cell layout around each
emitter (0.5 m cells to 3 m, 1 m to 7 m, 2 m to 14 m), in world coordinates.

File: u32 nTri, nTri*9 f32 (local); u32 nEmit; per emitter: f32 x y z, f32 zTop,
u32 nSmp, nSmp*3 f32 (world).
"""
import os
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ppu-recorder"))
from register import load, scene_tris, raster  # noqa


def cells():
    out = []
    c = 0.5
    for x in np.arange(-14, 14.01, c):
        for y in np.arange(-14, 14.01, c):
            r = np.hypot(x, y)
            if r <= 3.0:
                out.append((x, y))
            elif r <= 7.0 and abs(x / 1.0 - round(x)) < 1e-6 and abs(y - round(y)) < 1e-6:
                out.append((x, y))
            elif 7.0 < r <= 14.0 and abs(x / 2.0 - round(x / 2.0)) < 1e-6 and abs(y / 2.0 - round(y / 2.0)) < 1e-6:
                out.append((x, y))
    return out


def main():
    rec, scene, offx, offy, outp = sys.argv[1], int(sys.argv[2], 16), float(sys.argv[3]), float(sys.argv[4]), sys.argv[5]
    meshes, statics, emitters, frames = load(rec)
    tris = scene_tris(meshes, statics)[scene]
    with open(outp, "wb") as f:
        f.write(struct.pack("<I", len(tris)))
        f.write(tris.astype(np.float32).tobytes())
        f.write(struct.pack("<I", len(emitters)))
        for t, pos in emitters:
            floor = pos[2]
            ztop = floor + 6.0
            lo = np.array([pos[0] - offx - 15, pos[1] - offy - 15])
            hi = np.array([pos[0] - offx + 15, pos[1] - offy + 15])
            H = raster(tris, lo, hi, ztop)
            smp = []
            for dx, dy in cells():
                lx, ly = pos[0] + dx - offx, pos[1] + dy - offy
                i, j = int((lx - lo[0]) / 0.05), int((ly - lo[1]) / 0.05)
                if 0 <= i < H.shape[0] and 0 <= j < H.shape[1] and not np.isnan(H[i, j]):
                    smp.append((pos[0] + dx, pos[1] + dy, H[i, j]))
            f.write(struct.pack("<4f", pos[0], pos[1], pos[2], ztop))
            f.write(struct.pack("<I", len(smp)))
            f.write(np.array(smp, np.float32).tobytes())
            print("emitter (%.2f %.2f %.2f): %d ray hits" % (pos[0], pos[1], pos[2], len(smp)))
    print("wrote", outp, len(tris), "triangles")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""v69: line up each chunk scene's level triangles with the world.

GRAW keeps its level triangle meshes only in the chunk scenes, shifted by an offset per
scene (world = local + offset). This finds that offset from a recording: it rasterises
each scene's walkable triangles into a height map and slides it under the particles that
came to rest (they lie on the fix's ray-built ground, which is the world), keeping the
offset where the heights agree best. Kerbs and walls pin x and y; flat road does not.

    python register.py PhysXRecord-....bin [--around X Y]

--around: the offset to search around (default: the first emitter's position); the
search covers +-4 m around it.
"""
import struct
import sys
import numpy as np

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
from analyze import read_records, R_EMITTER, R_ACTOR_INFO, R_TRIMESH, R_PARTICLES  # noqa
from meshes import xform  # noqa

CELL = 0.05


def load(path):
    meshes, statics, emitters, frames = {}, [], [], []
    for typ, t, p in read_records(path):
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
                statics.append((sc, m, sh))
        elif typ == R_EMITTER:
            fl, em = struct.unpack_from("<II", p, 0)
            emitters.append((t, struct.unpack_from("<3f", p[8:], 0x24)))
        elif typ == R_PARTICLES:
            sc, fl, n, mask = struct.unpack_from("<IIII", p, 0)
            frames.append((t, n, mask, p))
    return meshes, statics, emitters, frames


def scene_tris(meshes, statics):
    out = {}
    for sc, m, sh in statics:
        for lp, d in sh:
            key = tuple(d)
            if key not in meshes:
                continue
            vs, ts = meshes[key]
            wv = np.array([xform(m, lp, v) for v in vs], np.float64)
            out.setdefault(sc, []).append(wv[ts])
    return {sc: np.concatenate(v) for sc, v in out.items()}


def resting_particles(emitters, frames):
    """Particles slower than 0.1 m/s about 4 s after each emitter started."""
    pts = []
    for te, pos in emitters:
        fr = [f for f in frames if te + 3.9 <= f[0] <= te + 4.1]
        if not fr:
            continue
        t, n, mask, p = fr[0]
        sizes = [(1, 12), (2, 12), (4, 4), (8, 4)]
        rec = sum(s for b, s in sizes if mask & b)
        a = np.frombuffer(p, np.uint8, n * rec, 16).reshape(n, rec)
        xyz = a[:, 0:12].copy().view(np.float32).reshape(n, 3)
        if mask & 2:
            v = a[:, 12:24].copy().view(np.float32).reshape(n, 3)
            xyz = xyz[np.linalg.norm(v, axis=1) < 0.1]
        pts.append(xyz)
    return np.concatenate(pts).astype(np.float64) if pts else np.zeros((0, 3))


def raster(tris, lo, hi, zmax):
    """Highest walkable (normal z > 0.3) triangle height per CELL, below zmax; NaN = none."""
    nx, ny = int((hi[0] - lo[0]) / CELL) + 1, int((hi[1] - lo[1]) / CELL) + 1
    H = np.full((nx, ny), np.nan)
    e1 = tris[:, 1] - tris[:, 0]
    e2 = tris[:, 2] - tris[:, 0]
    n = np.cross(e1, e2)
    nz = n[:, 2] / np.maximum(np.linalg.norm(n, axis=1), 1e-12)
    keep = (np.abs(nz) > 0.3) & (tris[:, :, 2].min(axis=1) < zmax)
    keep &= (tris[:, :, 0].max(axis=1) >= lo[0]) & (tris[:, :, 0].min(axis=1) <= hi[0])
    keep &= (tris[:, :, 1].max(axis=1) >= lo[1]) & (tris[:, :, 1].min(axis=1) <= hi[1])
    for tr in tris[keep]:
        a, b, c = tr
        i0 = max(int((tr[:, 0].min() - lo[0]) / CELL), 0)
        i1 = min(int((tr[:, 0].max() - lo[0]) / CELL) + 1, nx - 1)
        j0 = max(int((tr[:, 1].min() - lo[1]) / CELL), 0)
        j1 = min(int((tr[:, 1].max() - lo[1]) / CELL) + 1, ny - 1)
        if i1 < i0 or j1 < j0:
            continue
        gx, gy = np.meshgrid(lo[0] + (np.arange(i0, i1 + 1) + 0.5) * CELL,
                             lo[1] + (np.arange(j0, j1 + 1) + 0.5) * CELL, indexing="ij")
        d1, d2 = b[:2] - a[:2], c[:2] - a[:2]
        den = d1[0] * d2[1] - d1[1] * d2[0]
        if abs(den) < 1e-12:
            continue
        px, py = gx - a[0], gy - a[1]
        u = (px * d2[1] - py * d2[0]) / den
        w = (d1[0] * py - d1[1] * px) / den
        inside = (u >= -1e-6) & (w >= -1e-6) & (u + w <= 1 + 1e-6)
        z = a[2] + u * (b[2] - a[2]) + w * (c[2] - a[2])
        z = np.where(inside & (z < zmax), z, np.nan)
        sub = H[i0:i1 + 1, j0:j1 + 1]
        H[i0:i1 + 1, j0:j1 + 1] = np.fmax(sub, z)
    return H


def cost(H, lo, pts, off):
    i = ((pts[:, 0] - off[0] - lo[0]) / CELL).astype(int)
    j = ((pts[:, 1] - off[1] - lo[1]) / CELL).astype(int)
    ok = (i >= 0) & (i < H.shape[0]) & (j >= 0) & (j < H.shape[1])
    h = np.full(len(pts), np.nan)
    h[ok] = H[i[ok], j[ok]]
    dz = pts[:, 2] - h
    good = ~np.isnan(dz)
    if good.sum() < 0.5 * len(pts):
        return 9.0, 0.0, 0.0
    dz = dz[good]
    bias = np.median(dz)
    return float(np.mean(np.minimum(np.abs(dz - bias), 0.3))), float(bias), float(good.mean())


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    meshes, statics, emitters, frames = load(sys.argv[1])
    pts = resting_particles(emitters, frames)
    if "--around" in sys.argv:
        k = sys.argv.index("--around")
        around = (float(sys.argv[k + 1]), float(sys.argv[k + 2]))
    else:
        around = emitters[0][1][:2]
    rng = np.random.default_rng(1)
    if len(pts) > 6000:
        pts = pts[rng.choice(len(pts), 6000, replace=False)]
    print("resting particles used: %d, x %.1f..%.1f y %.1f..%.1f z %.2f..%.2f" % (
        len(pts), pts[:, 0].min(), pts[:, 0].max(), pts[:, 1].min(), pts[:, 1].max(), pts[:, 2].min(), pts[:, 2].max()))
    for sc, tris in sorted(scene_tris(meshes, statics).items()):
        # local region the particles can map to, for any offset within +-4 m of 'around'
        lo = np.array([pts[:, 0].min() - around[0] - 5, pts[:, 1].min() - around[1] - 5])
        hi = np.array([pts[:, 0].max() - around[0] + 5, pts[:, 1].max() - around[1] + 5])
        H = raster(tris, lo, hi, pts[:, 2].max() + 0.5)
        best = None
        for dx in np.arange(-4, 4.001, 0.1):
            for dy in np.arange(-4, 4.001, 0.1):
                c = cost(H, lo, pts, (around[0] + dx, around[1] + dy))
                if best is None or c[0] < best[0][0]:
                    best = (c, (around[0] + dx, around[1] + dy))
        c0, o0 = best
        for dx in np.arange(-0.12, 0.1201, 0.01):
            for dy in np.arange(-0.12, 0.1201, 0.01):
                c = cost(H, lo, pts, (o0[0] + dx, o0[1] + dy))
                if c[0] < best[0][0]:
                    best = (c, (o0[0] + dx, o0[1] + dy))
        (err, bias, cover), off = best
        # how sharp the minimum is: cost 0.3 m away in x and y
        sx = min(cost(H, lo, pts, (off[0] + s, off[1]))[0] for s in (-0.3, 0.3))
        sy = min(cost(H, lo, pts, (off[0], off[1] + s))[0] for s in (-0.3, 0.3))
        print("scene %08X: offset (%.2f, %.2f), particles sit %.3f m above the triangles, mean |dz| %.4f m over %.0f%% "
              "(0.3 m off in x: %.4f, in y: %.4f)" % (sc, off[0], off[1], bias, err, 100 * cover, sx, sy))


if __name__ == "__main__":
    main()

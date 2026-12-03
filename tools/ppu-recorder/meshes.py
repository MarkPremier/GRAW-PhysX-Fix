#!/usr/bin/env python3
"""v69: where GRAW keeps its level triangles. Reads a recorder-v2 recording and, for
every static triangle-mesh actor, prints its scene, pose and world bounds; then for
every debris emitter, which scenes have triangles under it, how high they are, and
how that compares with where the recorded particles came to rest.

    python meshes.py PhysXRecord-....bin [--obj OUT.obj]

--obj writes every static triangle mesh in world coordinates (one object per actor,
named by scene) for viewing in Blender or similar.
"""
import math
import struct
import sys

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
from analyze import read_records, R_SCENE, R_EMITTER, R_ACTOR_INFO, R_TRIMESH, R_PARTICLES, R_FLUID  # noqa


def xform(m, lp, v):
    # local shape pose first, then actor pose; NxMat34 = 3x3 row-major then translation
    def ap(M, p):
        return (M[0] * p[0] + M[1] * p[1] + M[2] * p[2] + M[9],
                M[3] * p[0] + M[4] * p[1] + M[5] * p[2] + M[10],
                M[6] * p[0] + M[7] * p[1] + M[8] * p[2] + M[11])
    return ap(m, ap(lp, v))


def ray_down(tris, x, y):
    """Heights (z) of all triangles straight above/below (x, y), with the triangle's normal z."""
    hits = []
    for a, b, c in tris:
        d1 = (b[0] - a[0], b[1] - a[1])
        d2 = (c[0] - a[0], c[1] - a[1])
        den = d1[0] * d2[1] - d1[1] * d2[0]
        if abs(den) < 1e-9:
            continue
        px, py = x - a[0], y - a[1]
        u = (px * d2[1] - py * d2[0]) / den
        w = (d1[0] * py - d1[1] * px) / den
        if u < -1e-6 or w < -1e-6 or u + w > 1 + 1e-6:
            continue
        z = a[2] + u * (b[2] - a[2]) + w * (c[2] - a[2])
        e1 = [b[i] - a[i] for i in range(3)]
        e2 = [c[i] - a[i] for i in range(3)]
        n = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
        ln = math.sqrt(sum(k * k for k in n)) or 1
        hits.append((z, n[2] / ln))
    return sorted(hits)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    obj = sys.argv[sys.argv.index("--obj") + 1] if "--obj" in sys.argv else None
    meshes = {}            # mesh pointer -> (verts, tris)
    statics = []           # (t, scene, actor, pose, [(lp, meshptr)])
    emitters = []          # (t, fluid, pos)
    fluid_scene = {}
    rest = {}              # fluid -> list of (t, positions) late in a burst
    for typ, t, p in read_records(path):
        if typ == R_TRIMESH:
            mp, nv, nt, tf = struct.unpack_from("<IIII", p, 0)
            vs = struct.unpack_from("<%df" % (nv * 3), p, 16)
            ts = struct.unpack_from("<%dI" % (nt * 3), p, 16 + nv * 12)
            meshes[(mp, nv, nt)] = ([vs[i:i + 3] for i in range(0, len(vs), 3)],
                                    [ts[i:i + 3] for i in range(0, len(ts), 3)])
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
                statics.append((t, sc, a, m, sh))
        elif typ == R_FLUID:
            sc, fl = struct.unpack_from("<II", p, 0)
            fluid_scene[fl] = sc
        elif typ == R_EMITTER:
            fl, em = struct.unpack_from("<II", p, 0)
            d = p[8:]
            emitters.append((t, fl, struct.unpack_from("<3f", d, 0x24)))
        elif typ == R_PARTICLES:
            sc, fl, n, mask = struct.unpack_from("<IIII", p, 0)
            rest.setdefault(fl, []).append((t, p))

    # world triangles per static actor
    world = []             # (scene, actor, tris)
    for t, sc, a, m, sh in statics:
        tris = []
        for lp, d in sh:
            key = (d[0], d[1], d[2])
            if key not in meshes:
                continue
            vs, ts = meshes[key]
            wv = [xform(m, lp, v) for v in vs]
            tris += [(wv[i], wv[j], wv[k]) for i, j, k in ts if max(i, j, k) < len(wv)]
        if tris:
            world.append((t, sc, a, m, tris))

    print("== static triangle-mesh actors: %d (with triangles: %d)" % (len(statics), len(world)))
    byscene = {}
    for t, sc, a, m, tris in world:
        byscene.setdefault(sc, []).append((a, m, tris))
    for sc, lst in sorted(byscene.items()):
        print(" scene %08X: %d actors, %d triangles" % (sc, len(lst), sum(len(x[2]) for x in lst)))
        for a, m, tris in lst:
            xs = [v[0] for tr in tris for v in tr]
            ys = [v[1] for tr in tris for v in tr]
            zs = [v[2] for tr in tris for v in tr]
            ident = all(abs(m[i] - (1 if i in (0, 4, 8) else 0)) < 1e-4 for i in range(9))
            print("   actor %08X %5d tris  pos (%7.2f %7.2f %6.2f) rot %s  world (%7.2f %7.2f %6.2f)-(%7.2f %7.2f %6.2f)" % (
                a, len(tris), m[9], m[10], m[11], "identity" if ident else "R=" + " ".join("%.2f" % k for k in m[:9]),
                min(xs), min(ys), min(zs), max(xs), max(ys), max(zs)))

    print("\n== under each emitter (ray straight down at the emitter, and at 2 m / 4 m out along +x, +y)")
    for t, fl, pos in emitters:
        print(" emitter at %.2f s fluid %08X (scene %08X) pos (%.2f %.2f %.2f)" % (t, fl, fluid_scene.get(fl, 0), *pos))
        for sc, lst in sorted(byscene.items()):
            tris = [tr for _, _, ts in lst for tr in ts]
            out = []
            for dx, dy in ((0, 0), (2, 0), (-2, 0), (0, 2), (0, -2), (4, 0), (0, 4)):
                h = [z for z, nz in ray_down(tris, pos[0] + dx, pos[1] + dy) if z < pos[2] + 2]
                out.append("(%+d,%+d) %s" % (dx, dy, ("%.3f" % max(h)) if h else "-"))
            if any(not s.endswith("-") for s in out):
                print("   scene %08X: %s" % (sc, "  ".join(out)))

    # particle rest heights near each emitter, ~3 s after it starts
    print("\n== particle heights 3 s after each emitter (lowest 10%%, median), near the point")
    for t, fl, pos in emitters:
        frames = [x for x in rest.get(fl, []) if t + 2.9 <= x[0] <= t + 3.1]
        if not frames:
            continue
        ft, p = frames[0]
        sc, fl2, n, mask = struct.unpack_from("<IIII", p, 0)
        # recorder particle layout: position first, 12 bytes, stride from mask (see analyze.py)
        stride = (len(p) - 16) // n if n else 0
        pts = [struct.unpack_from("<3f", p, 16 + i * stride) for i in range(n)]
        for dx, dy in ((0, 0), (2, 0), (-2, 0), (0, 2), (0, -2), (4, 0), (0, 4)):
            zs = sorted(q[2] for q in pts if abs(q[0] - pos[0] - dx) < 0.4 and abs(q[1] - pos[1] - dy) < 0.4)
            if zs:
                print("   %.2f s (%+d,%+d): n=%d z10 %.3f z50 %.3f" % (t, dx, dy, len(zs), zs[len(zs) // 10], zs[len(zs) // 2]))

    if obj:
        with open(obj, "w") as f:
            base = 1
            for t, sc, a, m, tris in world:
                f.write("o scene_%08X_actor_%08X\n" % (sc, a))
                for tr in tris:
                    for v in tr:
                        f.write("v %.4f %.4f %.4f\n" % v)
                for i in range(len(tris)):
                    f.write("f %d %d %d\n" % (base + 3 * i, base + 3 * i + 1, base + 3 * i + 2))
                base += 3 * len(tris)
        print("\nwrote", obj)


if __name__ == "__main__":
    main()

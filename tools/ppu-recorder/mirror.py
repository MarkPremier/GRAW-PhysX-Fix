#!/usr/bin/env python3
"""What GRAW itself puts into the debris fluid's own scene (the effect's
<sample mirror_radius=600 ...> pieces), and how the game steps its scenes.

    python mirror.py PhysXRecord-....bin [--desc]

Prints, per fluid scene: when the fluid and its emitters were made and released, every
actor the game added to that scene (time, static/dynamic, shapes, world bounds), and
whether the set changes while the debris lives. Then each scene's simulate() step sizes.
--desc also dumps each createScene desc (0x60 bytes) as u32 / float.
"""
import collections
import struct
import sys

import numpy as np

from analyze import (read_records, R_SCENE, R_SIMULATE, R_FLUID, R_FLUID_REL, R_EMITTER,
                     R_EMITTER_REL, R_ACTOR_INFO)

KIND = {0: "?", 1: "sphere", 2: "box", 3: "capsule", 4: "convex", 5: "plane", 6: "trimesh"}


def shape_bounds(m, lp, kind, d, v):
    R = np.array(m[:9]).reshape(3, 3); T = np.array(m[9:12])
    L = np.array(lp[:9]).reshape(3, 3); Lt = np.array(lp[9:12])
    if v is not None and len(v):
        w = (v @ L.T + Lt) @ R.T + T
        return w.min(0), w.max(0), w
    c = R @ Lt + T
    M = R @ L
    if kind == 2:
        e = np.abs(M) @ np.array(d)
    elif kind == 1:
        e = np.array([d[0]] * 3)
    elif kind == 3:
        e = np.abs(M[:, 1]) * d[1] * 0.5 + d[0]
    else:
        e = np.zeros(3)
    return c - e, c + e, None


def main():
    path = sys.argv[1]
    dump = "--desc" in sys.argv
    scenes, fluids, fl_rel, emitters, em_rel = [], {}, {}, [], []
    sims = collections.defaultdict(list)
    actors = collections.defaultdict(list)   # scene -> [(t, actor, dyn, shapes)]
    for typ, t, p in read_records(path):
        if typ == R_SCENE:
            sdk, sc = struct.unpack_from("<II", p, 0)
            scenes.append((t, sc, p[8:8 + 0x60]))
        elif typ == R_SIMULATE:
            sc, = struct.unpack_from("<I", p, 0); dt, = struct.unpack_from("<f", p, 4)
            sims[sc].append((t, dt))
        elif typ == R_FLUID:
            sc, fl = struct.unpack_from("<II", p, 0)
            fluids.setdefault(sc, []).append((t, fl))
        elif typ == R_FLUID_REL:
            sc, fl = struct.unpack_from("<II", p, 0)
            fl_rel.setdefault(sc, []).append((t, fl))
        elif typ == R_EMITTER:
            fl, em = struct.unpack_from("<II", p, 0)
            emitters.append((t, fl, struct.unpack_from("<3f", p[8:], 0x24)))
        elif typ == R_EMITTER_REL:
            em_rel.append((t, p[:8]))
        elif typ == R_ACTOR_INFO:
            sc, ac, dyn = struct.unpack_from("<III", p, 0)
            m = struct.unpack_from("<12f", p, 12)
            ns, = struct.unpack_from("<I", p, 60)
            o = 64; shs = []
            for i in range(ns):
                rva, kind = struct.unpack_from("<II", p, o)
                lp = struct.unpack_from("<12f", p, o + 8)
                d = struct.unpack_from("<3f", p, o + 56)
                nv, = struct.unpack_from("<I", p, o + 68)
                v = np.frombuffer(p, np.float32, nv * 3, o + 72).reshape(-1, 3) if nv else None
                o += 72 + nv * 12
                shs.append((kind, lp, d, v))
            actors[sc].append((t, ac, dyn, m, shs))

    if dump:
        for t, sc, d in scenes:
            u = struct.unpack("<24I", d); f = struct.unpack("<24f", d)
            print("createScene %.3f s -> %08X" % (t, sc))
            for i in range(24):
                print("   +0x%02X  %08X  %g" % (i * 4, u[i], f[i]))

    print("== the debris fluid's own scenes ==")
    for sc, fl in fluids.items():
        for tf, fid in fl:
            rel = [t for t, x in fl_rel.get(sc, []) if x == fid and t >= tf]
            tr = rel[0] if rel else None
            ems = [(t, pos) for t, f, pos in emitters if f == fid and t >= tf and (tr is None or t <= tr)]
            print("\nscene %08X: fluid %08X made %.2f s, released %s; emitters: %s" % (
                sc, fid, tf, "%.2f s" % tr if tr else "never",
                ", ".join("%.2f s at (%.2f %.2f %.2f)" % (t, *p) for t, p in ems)))
            acts = [a for a in actors[sc] if a[0] >= tf - 0.5 and (tr is None or a[0] <= tr + 0.5)]
            if not acts:
                print("   no actors recorded in it"); continue
            times = collections.Counter(round(a[0], 2) for a in acts)
            print("   %d actor descriptions, at times: %s" % (len(acts), ", ".join("%.2f s (%d)" % kv for kv in sorted(times.items()))))
            for t, ac, dyn, m, shs in acts:
                for kind, lp, d, v in shs:
                    lo, hi, w = shape_bounds(m, lp, kind, d, v)
                    e0 = min(ems, key=lambda e: abs(e[0] - t))[1] if ems else (0, 0, 0)
                    c = 0.5 * (lo + hi)
                    extra = ""
                    if w is not None:
                        extra = " %d pts" % len(w)
                    print("   %.2f s %s %s%s  x %.2f..%.2f y %.2f..%.2f z %.2f..%.2f  size %.2f x %.2f x %.2f  %.1f m from blast  actor %08X pose t (%.2f %.2f %.2f)" % (
                        t, "dyn" if dyn else "static", KIND.get(kind, kind), extra, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2],
                        *(hi - lo), np.hypot(c[0] - e0[0], c[1] - e0[1]), ac, m[9], m[10], m[11]))

    print("\n== simulate() steps per scene ==")
    for sc, s in sims.items():
        dts = np.array([d for t, d in s]); ts = np.array([t for t, d in s])
        span = ts[-1] - ts[0] if len(ts) > 1 else 0
        print("scene %08X: %d steps over %.1f s (%.1f/s); dt min %.5f median %.5f max %.5f; distinct: %s" % (
            sc, len(s), span, len(s) / span if span else 0, dts.min(), np.median(dts), dts.max(),
            ", ".join("%.5f x%d" % kv for kv in collections.Counter(np.round(dts, 5)).most_common(5))))


if __name__ == "__main__":
    main()

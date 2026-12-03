#!/usr/bin/env python3
"""Lists the non-trimesh actors (static and dynamic) of each scene in a recorder-v2
recording, to see how things like cars are represented in GRAW's PhysX scenes.

    python census.py PhysXRecord-....bin [SCENEHEX OFFX OFFY ...]

With scene offsets (world = local + offset, from PhysXShim.log "level mesh: scene[..]
fitted"), it also prints the actors near each emitter in world coordinates.
"""
import collections
import struct
import sys

import numpy as np

from analyze import read_records, R_EMITTER, R_ACTOR_INFO

KIND = {0: "?", 1: "sphere", 2: "box", 3: "capsule", 4: "convex", 5: "plane", 6: "trimesh"}


def main():
    path = sys.argv[1]
    offs = {}
    a = sys.argv[2:]
    for i in range(0, len(a) - 2, 3):
        offs[int(a[i], 16)] = (float(a[i + 1]), float(a[i + 2]))
    actors = {}
    emitters = []
    for typ, t, p in read_records(path):
        if typ == R_ACTOR_INFO:
            sc, ac, dyn = struct.unpack_from("<III", p, 0)
            m = struct.unpack_from("<12f", p, 12)
            ns, = struct.unpack_from("<I", p, 60)
            o = 64
            sh = []
            for i in range(ns):
                rva, kind = struct.unpack_from("<II", p, o)
                lp = struct.unpack_from("<12f", p, o + 8)
                d = struct.unpack_from("<3f", p, o + 56)
                nv, = struct.unpack_from("<I", p, o + 68)
                sh.append((kind, d, nv, lp[9:12]))
                o += 72 + nv * 12
            actors[(sc, ac)] = (t, dyn, m[9:12], sh)
        elif typ == R_EMITTER:
            emitters.append((t, struct.unpack_from("<3f", p[8:], 0x24)))
    per = collections.defaultdict(collections.Counter)
    for (sc, ac), (t, dyn, pos, sh) in actors.items():
        for kind, d, nv, lp in sh:
            per[sc][("dyn " if dyn else "static ") + KIND.get(kind, str(kind))] += 1
    for sc in sorted(per):
        print("scene %08X: %s" % (sc, ", ".join("%d %s" % (n, k) for k, n in sorted(per[sc].items()))))
    print()
    print("static non-trimesh shapes, by size:")
    sizes = collections.Counter()
    for (sc, ac), (t, dyn, pos, sh) in actors.items():
        if dyn:
            continue
        for kind, d, nv, lp in sh:
            if kind == 6:
                continue
            key = (KIND.get(kind, kind),) + tuple(round(x, 2) for x in d[:3]) + (nv,)
            sizes[key] += 1
    for k, n in sizes.most_common(40):
        print("  %4d x %s" % (n, k))
    if not offs:
        return
    for te, e in emitters:
        print("\nemitter at %.1f s (%.2f %.2f %.2f): static non-trimesh actors within 14 m" % (te, *e))
        rows = []
        for (sc, ac), (t, dyn, pos, sh) in actors.items():
            if sc not in offs:
                continue
            wx, wy = pos[0] + offs[sc][0], pos[1] + offs[sc][1]
            r = np.hypot(wx - e[0], wy - e[1])
            if r > 14 or dyn or all(s[0] == 6 for s in sh):
                continue
            rows.append((r, sc, dyn, wx, wy, pos[2], [(KIND.get(s[0], s[0]), tuple(round(x, 2) for x in s[1]), s[2]) for s in sh]))
        for r, sc, dyn, wx, wy, z, sh in sorted(rows)[:30]:
            print("  %5.1f m  scene %08X %s (%.1f %.1f %.1f) %s" % (r, sc, "dyn" if dyn else "static", wx, wy, z, sh))


if __name__ == "__main__":
    main()

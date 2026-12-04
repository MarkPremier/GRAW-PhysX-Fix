"""Change how far away GRAW shows the rubble brushes (bricks, half bricks, pipes, stones,
concrete bits) lying around the levels: the `physx_$name` and `b_debris_$name` unit macros in
data/units (both bundles) take their spawn distances from data/units/mass.xml by xpointer:

    mass_object_brush_small   spawn in 17 m, out 18 m (the game's own; pops in close)
    mass_object_brush_large   spawn in 49 m, out 50 m (pool, like cacti)

Grass, flyers and litter keep mass_object_brush_small. The edit is in place and the same
length (small <-> large), so the bundles' offsets do not change. The game must be closed.

usage: python rubble_range.py [large|small|status] [GRAW folder]
"""
import mmap
import os
import re
import sys

PAT = rb"xpointer\(/mass/mass_object_brush_(small|large)/\*\)"
KEYS = (b"physx_$name", b"b_debris_$name")


def sites(m):
    for x in re.finditer(PAT, m):
        before = m[x.start() - 300:x.start()]
        k = next((k for k in KEYS if k in before), None)
        if k:
            yield x.start(1), x.group(1), k


def main():
    want = sys.argv[1] if len(sys.argv) > 1 else "status"
    game = sys.argv[2] if len(sys.argv) > 2 else r"C:\Program Files (x86)\Ubisoft\Ghost Recon Advanced Warfighter"
    if want not in ("large", "small", "status"):
        sys.exit(__doc__)
    total = 0
    for name in ("patch.bundle", "quick.bundle"):
        p = os.path.join(game, "Bundles", name)
        with open(p, "r+b" if want != "status" else "rb") as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_WRITE if want != "status" else mmap.ACCESS_READ)
            for off, cur, k in list(sites(m)):
                total += 1
                print("%s 0x%x %-16s %s%s" % (name, off, k.decode(), cur.decode(),
                                              "" if want == "status" or cur.decode() == want else " -> " + want))
                if want != "status" and cur.decode() != want:
                    m[off:off + 5] = want.encode()
            m.flush()
            m.close()
    print("%d rubble include sites" % total)


if __name__ == "__main__":
    main()
